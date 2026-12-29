/** test_srnx_nav.c - Encoding and decoding of SRNX NAVM payloads.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * Checks each message format with a real message, including that the
 * transform makes the predictable bits zero, then round-trips random
 * messages with gaps, equal times and receiver flag exceptions, and
 * checks that the decoder rejects damaged payloads.
 */

#include "nav_vectors.h"

#include <stdlib.h>
#include <string.h>
#include <tap.h>
#include <zstd.h>

static uint32_t rand_state = 12345;

static uint32_t next_rand(void)
{
    rand_state ^= rand_state << 13;
    rand_state ^= rand_state >> 17;
    rand_state ^= rand_state << 5;
    return rand_state;
}

/** Converts a test vector.  LNAV words have the polarity in which the
 * last bit of the word before is zero; the others are 32 bits each. */
static void load_vector(struct srnx_nav_msg *msg, const struct nav_vector *vec)
{
    uint32_t flip = 0;
    int ii, pos, bits = srnx_nav_bits(vec->format);

    memset(msg, 0, sizeof *msg);
    msg->time = (VECTOR_WEEK * 604800LL + vec->tow) * 10;
    strcpy(msg->sv, vec->sv);
    strcpy(msg->sig, vec->sig);
    msg->rx_ok = 1;
    for (pos = 0; pos < bits; ++pos)
    {
        uint32_t bit;
        if (vec->format == SRNX_NAV_LNAV)
        {
            ii = pos / 30;
            bit = (vec->word[ii] ^ flip) >> (29 - pos % 30) & 1;
            if (pos % 30 == 29)
                flip = bit ? 0x3fffffff : 0;
        }
        else
        {
            /* A B-CNAV1 message is some of the block's symbols. */
            ii = pos;
            if (vec->format == SRNX_NAV_BCNAV1)
                ii += pos < 6 ? 0 : pos < 14 ? 15 : pos < 614 ? 58 : 658;
            bit = vec->word[ii / 32] >> (31 - ii % 32) & 1;
        }
        msg->bits[pos >> 3] |= (unsigned char)(bit << (7 - (pos & 7)));
    }
}

static int bits_zero(const unsigned char *data, int start, int n)
{
    int ii;

    for (ii = start; ii < start + n; ++ii)
        if (data[ii >> 3] & 0x80 >> (ii & 7))
            return 0;
    return 1;
}

static void test_vector(const struct nav_vector *vec)
{
    struct srnx_nav nav = { 0 }, out;
    struct srnx_nav_msg msg;
    unsigned char raw[SRNX_NAV_MAX_BYTES];
    const char *err;
    char *payload;
    size_t len, raw_len = 0, ii;
    int bits = srnx_nav_bits(vec->format), bad = 0, jj;

    load_vector(&msg, vec);
    ok(srnx_nav_check(vec->format, msg.bits), "format %d: check passes",
        vec->format);
    for (jj = 0; jj < bits; ++jj)
    {
        /* The I/NAV SSP is outside of the CRC. */
        if (vec->format == SRNX_NAV_INAV && jj >= 220)
            break;
        /* Nor are the first bits of BeiDou messages in any check. */
        if (vec->format == SRNX_NAV_BDS_D1 && jj < 15)
            continue;
        if (vec->format == SRNX_NAV_BCNAV1 && jj < 14)
            continue;
        msg.bits[jj >> 3] ^= 0x80 >> (jj & 7);
        bad += srnx_nav_check(vec->format, msg.bits);
        msg.bits[jj >> 3] ^= 0x80 >> (jj & 7);
    }
    ok(bad == 0, "format %d: check finds every single-bit error", vec->format);

    nav.format = vec->format;
    nav.n_msgs = 1;
    nav.msg = &msg;
    err = srnx_nav_encode(&nav, 0, &payload, &len);
    ok(!err, "format %d: encodes: %s", vec->format, err ? err : "ok");

    /* Find the frame by its magic number, and check predicted bits. */
    for (ii = 0; ii + 4 < len; ++ii)
        if (!memcmp(payload + ii, "\x28\xb5\x2f\xfd", 4))
            break;
    raw_len = ZSTD_decompress(raw, sizeof raw, payload + ii, len - ii);
    ok(!ZSTD_isError(raw_len) && raw_len == (size_t)(bits + 7) / 8,
        "format %d: %zu bytes of message data", vec->format, raw_len);
    switch (vec->format)
    {
    case SRNX_NAV_LNAV:
        ok(bits_zero(raw, 30, 17) && bits_zero(raw, 52, 8)
            && bits_zero(raw, 24, 6) && bits_zero(raw, 294, 6),
            "LNAV: TOW, solved and parity bits are zero");
        break;
    case SRNX_NAV_CNAV_L2C:
    case SRNX_NAV_CNAV_L5:
        ok(bits_zero(raw, 20, 17) && bits_zero(raw, 276, 24),
            "CNAV: TOW and CRC bits are zero");
        break;
    case SRNX_NAV_FNAV:
        ok(raw[0] >> 2 == 1 && bits_zero(raw, 167, 20)
            && bits_zero(raw, 214, 24), "F/NAV: TOW and CRC bits are zero");
        break;
    case SRNX_NAV_INAV:
        /* Word type 0; its TOW ends just before the CRC in part 1. */
        ok(!(raw[0] & 63) && bits_zero(raw, 110, 4) && bits_zero(raw, 116, 40),
            "I/NAV: TOW and CRC bits are zero");
        break;
    case SRNX_NAV_GLO:
        ok(raw[0] == 1 << 3 && bits_zero(raw, 9, 12) && bits_zero(raw, 77, 8),
            "GLONASS: time and check bits are zero");
        break;
    case SRNX_NAV_BDS_D1:
        for (jj = 1, bad = !bits_zero(raw, 26, 4); jj < 10; ++jj)
            bad += !bits_zero(raw, 30 * jj + 22, 8);
        ok(!bad && bits_zero(raw, 18, 8) && bits_zero(raw, 30, 12),
            "D1: SOW and parity bits are zero");
        break;
    case SRNX_NAV_BCNAV1:
        /* The first part is 614 bits, in 77 bytes. */
        ok(bits_zero(raw, 6, 8) && bits_zero(raw, 27, 8)
            && bits_zero(raw, 590, 26) && bits_zero(raw, 77 * 8 + 240, 24),
            "B-CNAV1: SOH, HOW and CRC bits are zero");
        break;
    case SRNX_NAV_BCNAV2:
        ok(bits_zero(raw, 12, 18) && bits_zero(raw, 264, 24),
            "B-CNAV2: SOW and CRC bits are zero");
        break;
    default:
        ok(bits_zero(raw, 0, vec->format == SRNX_NAV_SBAS_L1 ? 8 : 4)
            && bits_zero(raw, 226, 24), "SBAS: preamble and CRC are zero");
        break;
    }

    err = srnx_nav_decode(&out, payload, len);
    ok(!err && out.n_msgs == 1 && (int)out.format == vec->format
        && out.msg[0].time == msg.time && !strcmp(out.msg[0].sv, msg.sv)
        && !strcmp(out.msg[0].sig, msg.sig) && out.msg[0].rx_ok
        && out.msg[0].check_ok
        && !memcmp(out.msg[0].bits, msg.bits, sizeof msg.bits),
        "format %d: round trip", vec->format);
    srnx_nav_free(&out);
    free(payload);
}

/** Checks that GLONASS times are predicted for any number of leap seconds,
 * and across the end of a GLONASS day. */
static void test_glonass_time(void)
{
    struct srnx_nav_msg msg = { .sv = "R05", .sig = "1C" };
    struct srnx_nav nav = { .format = SRNX_NAV_GLO, .n_msgs = 1, .msg = &msg };
    const uint32_t start[3] = { 0, 86370, 30 };
    int leap, bad = 0;
    size_t ii, len;

    for (leap = 9; leap < 28; ++leap)
    {
        for (ii = 0; ii < 3; ++ii)
        {
            /* Start of the frame, in seconds of a GLONASS day. */
            uint32_t tk = start[ii] / 3600 << 7 | start[ii] / 60 % 60 << 1
                | start[ii] / 30 % 2;
            char *payload;

            memset(msg.bits, 0, sizeof msg.bits);
            msg.bits[0] = 1 << 3;
            msg.bits[1] = (unsigned char)(tk >> 5);
            msg.bits[2] = (unsigned char)(tk << 3);
            msg.time = (15000 * 86400LL + start[ii] - 10800 + 2 + leap) * 10;
            if (srnx_nav_encode(&nav, 0, &payload, &len))
                BAIL_OUT("unable to encode a GLONASS string");
            /* The end of the payload is a raw block with the message. */
            bad += payload[len - 11] != 1 << 3
                || !bits_zero((unsigned char *)payload + len - 11, 9, 12);
            free(payload);
        }
    }
    ok(!bad, "GLONASS: time does not depend on leap seconds");
}

#define N_MSGS 600

/** Fills \a nav with messages for three streams.  Some have random bits,
 * some have flags that disagree with their checks, some follow gaps, and
 * some have the same time as the one before.
 */
static void random_messages(struct srnx_nav *nav, const struct nav_vector *vec)
{
    static const char name[3][2][4] = {
        { "G01", "1C" }, { "G01", "5I" }, { "G32", "1C" }
    };
    int64_t time[3] = { 13000000000, 13000000007, 13000000000 };
    int step = srnx_nav_duration(vec->format), ii, jj;

    nav->n_msgs = N_MSGS;
    for (ii = 0; ii < N_MSGS; ++ii)
    {
        struct srnx_nav_msg *msg = &nav->msg[ii];
        int stream = ii % 3;

        load_vector(msg, vec);
        if (next_rand() % 4 == 0)
        {
            for (jj = 0; jj < srnx_nav_bits(vec->format) >> 3; ++jj)
                msg->bits[jj] = (unsigned char)next_rand();
        }
        msg->rx_ok = next_rand() % 5 ? 1 : 0;
        strcpy(msg->sv, name[stream][0]);
        strcpy(msg->sig, name[stream][1]);
        msg->time = time[stream];
        switch (next_rand() % 20)
        {
        case 0: break;                      /* same time */
        case 1: time[stream] += 13; break;  /* off the grid */
        case 2: time[stream] += 100 * step; break;
        default: time[stream] += step; break;
        }
    }
}

static void test_random(const struct nav_vector *vec, uint32_t qualifiers)
{
    static struct srnx_nav_msg msgs[N_MSGS];
    struct srnx_nav nav = { 0 }, out;
    const char *err;
    char *payload;
    size_t len, ii, jj, count = 0;
    int same = 1, flags = 1;

    nav.format = vec->format;
    nav.qualifiers = qualifiers;
    nav.msg = msgs;
    random_messages(&nav, vec);
    err = srnx_nav_encode(&nav, 3, &payload, &len);
    if (!err)
        err = srnx_nav_decode(&out, payload, len);
    ok(!err && out.n_msgs == N_MSGS && out.qualifiers == qualifiers,
        "format %d: random messages: %s", vec->format, err ? err : "ok");

    /* The input has streams in turn, which come out one after another. */
    for (ii = 0; !err && ii < 3; ++ii)
    {
        for (jj = ii; jj < N_MSGS; jj += 3, ++count)
        {
            const struct srnx_nav_msg *aa = &msgs[jj], *bb = &out.msg[count];
            int check = srnx_nav_check(vec->format, aa->bits);

            same &= aa->time == bb->time && !strcmp(aa->sv, bb->sv)
                && !strcmp(aa->sig, bb->sig)
                && !memcmp(aa->bits, bb->bits, sizeof aa->bits);
            flags &= bb->check_ok == check && bb->rx_ok
                == (qualifiers & SRNX_NAV_FLAGS_UNKNOWN ? check : aa->rx_ok);
        }
    }
    ok(same, "format %d: same messages and times", vec->format);
    ok(flags, "format %d: same flags", vec->format);

    if (!err)
        srnx_nav_free(&out);
    free(payload);
}

/** Checks that no damaged payload is accepted with the wrong number of
 * messages, or makes the decoder misbehave. */
static void test_damage(const struct nav_vector *vec)
{
    static struct srnx_nav_msg msgs[N_MSGS];
    struct srnx_nav nav = { 0 }, out;
    char *payload, *copy;
    size_t len, ii;
    int accepted = 0;

    nav.format = vec->format;
    nav.msg = msgs;
    random_messages(&nav, vec);
    if (srnx_nav_encode(&nav, 3, &payload, &len))
        BAIL_OUT("unable to encode messages");

    /* Use exact allocations so that a sanitizer finds any overrun. */
    for (ii = 0; ii < len; ii += ii < 600 ? 1 : 97)
    {
        copy = malloc(ii ? ii : 1);
        memcpy(copy, payload, ii);
        accepted += !srnx_nav_decode(&out, copy, ii);
        srnx_nav_free(&out);
        free(copy);
    }
    ok(!accepted, "rejects every truncated payload");

    copy = malloc(len + 1);
    memcpy(copy, payload, len);
    copy[len] = 0;
    ok(srnx_nav_decode(&out, copy, len + 1) != NULL,
        "rejects extra data after the frame");
    srnx_nav_free(&out);
    free(copy);

    for (ii = 0; ii < 4000; ++ii)
    {
        copy = malloc(len);
        memcpy(copy, payload, len);
        copy[next_rand() % (ii & 1 ? len : 600)] ^= 1 << next_rand() % 8;
        copy[next_rand() % 600] = (char)next_rand();
        srnx_nav_decode(&out, copy, len);
        srnx_nav_free(&out);
        free(copy);
    }
    pass("decodes damaged payloads safely");
    free(payload);
}

static void test_errors(void)
{
    /* Format 1, no qualifiers, schema 0, base time 0, one stream with one
     * message and no flag exceptions, then uncompressed data that is one
     * byte short. */
    char raw[13 + 38] = "\x01\x00\x00\x00\x00" "G011C" "\x00\x00\x00";
    char big[] = "\x01\x00\x01\x00\x00" "G011C" "\x00\x00"
        "\xff\xff\xff\xff\xff\xff\xff\xff\x7f";
    struct srnx_nav nav = { 0 }, out;
    struct srnx_nav_msg msg = { .time = 10, .sv = "G01", .sig = "1C" };
    const char *err;
    char *payload;
    size_t len;

    ok(!srnx_nav_bits(4) && !srnx_nav_duration(0) && !srnx_nav_check(7, msg.bits),
        "undefined formats have no layout");
    nav.format = SRNX_NAV_LNAV;
    ok(srnx_nav_encode(&nav, 0, &payload, &len) && !payload,
        "encoder rejects no messages");
    nav.n_msgs = 1;
    nav.msg = &msg;
    msg.time = -1;
    ok(srnx_nav_encode(&nav, 0, &payload, &len) && !payload,
        "encoder rejects a negative time");
    msg.time = 10;
    msg.sv[2] = '\0';
    ok(srnx_nav_encode(&nav, 0, &payload, &len) && !payload,
        "encoder rejects a short satellite name");

    err = srnx_nav_decode(&out, raw, sizeof raw);
    ok(err != NULL, "decoder rejects data one byte short");
    {
        char full[sizeof raw + 1] = { 0 };
        memcpy(full, raw, 13);
        err = srnx_nav_decode(&out, full, sizeof full);
        ok(!err && out.n_msgs == 1 && !strcmp(out.msg[0].sv, "G01"),
            "decoder accepts uncompressed data: %s", err ? err : "ok");
        srnx_nav_free(&out);
        full[2] = 2;
        ok(srnx_nav_decode(&out, full, sizeof full) != NULL,
            "decoder rejects an unknown compression schema");
        full[2] = 0;
        full[0] = 4;
        ok(srnx_nav_decode(&out, full, sizeof full) != NULL,
            "decoder rejects an unsupported format");
    }
    ok(srnx_nav_decode(&out, big, sizeof big) != NULL,
        "decoder rejects a huge message count");
}

int main(void)
{
    size_t ii;

    plan(NO_PLAN);
    for (ii = 0; ii < N_VECTORS; ++ii)
    {
        test_vector(&nav_vectors[ii]);
        test_random(&nav_vectors[ii], 0);
        test_random(&nav_vectors[ii], SRNX_NAV_FLAGS_UNKNOWN
            | SRNX_NAV_RECONSTRUCTED);
    }
    test_damage(&nav_vectors[0]);
    test_damage(&nav_vectors[4]);
    test_damage(&nav_vectors[9]);
    test_glonass_time();
    test_errors();
    done_testing();
}
