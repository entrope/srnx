/** test_sbf2srnx.c - Conversion of SBF files, and auxiliary chunks.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * Writes a small SBF file, converts it with sbf2srnx, and checks the
 * header, observations and navigation messages.
 */

#include "nav_vectors.h"
#include "rinex/digest.h"
#include "rinex/rinex_load.h"
#include "rinex/rnx_priv.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <tap.h>

#ifndef SBF2SRNX_PATH
# define SBF2SRNX_PATH "./sbf2srnx"
#endif
#ifndef RNX2SRNX_PATH
# define RNX2SRNX_PATH "./rnx2srnx"
#endif

#define TOW0 345690000u

/* ---- SBF writer ---- */

static unsigned char block[1024];
static int block_len;

static void add(uint64_t val, int size)
{
    for (; size > 0; --size, val >>= 8)
        block[block_len++] = (unsigned char)val;
}

static void add_text(const char *text, int size)
{
    memset(block + block_len, 0, (size_t)size);
    memcpy(block + block_len, text, strlen(text));
    block_len += size;
}

static void add_f4(float val)
{
    uint32_t bits;
    memcpy(&bits, &val, sizeof bits);
    add(bits, 4);
}

static void add_f8(double val)
{
    uint64_t bits;
    memcpy(&bits, &val, sizeof bits);
    add(bits, 8);
}

static void start_block(int id, int revision, unsigned int tow)
{
    block_len = 0;
    add_text("$@", 2);
    add(0, 2);
    add((uint64_t)(id | revision << 13), 2);
    add(0, 2);
    add(tow, 4);
    add(VECTOR_WEEK, 2);
}

static void end_block(FILE *file)
{
    unsigned int crc = 0;
    int ii, jj;

    while (block_len & 3)
        add(0, 1);
    block[6] = (unsigned char)block_len;
    block[7] = (unsigned char)(block_len >> 8);
    for (ii = 4; ii < block_len; ++ii)
    {
        crc ^= (unsigned int)block[ii] << 8;
        for (jj = 0; jj < 8; ++jj)
            crc = (crc << 1 ^ (crc & 0x8000 ? 0x1021 : 0)) & 0xffff;
    }
    block[2] = (unsigned char)crc;
    block[3] = (unsigned char)(crc >> 8);
    fwrite(block, 1, (size_t)block_len, file);
}

static void write_setup(FILE *file)
{
    start_block(5902, 3, TOW0);
    add(0, 2);
    add_text("TEST", 60);
    add_text("12345M001", 20);
    add_text("Observer", 20);
    add_text("Agency", 40);
    add_text("3001234", 20);
    add_text("SSRC7", 20);
    add_text("5.5.0", 20);
    add_text("ANT-1", 20);
    add_text("TRM57971.00     NONE", 20);
    add_f4(0.125f);
    add_f4(0);
    add_f4(0);
    add_text("", 20);
    add_text("1.0", 40);
    add_text("PolaRx5", 40);
    end_block(file);

    start_block(4007, 2, TOW0);
    add(1, 1);
    add(0, 1);
    add_f8(0);
    add_f8(0);
    add_f8(100);
    end_block(file);
}

/** Writes a Type1 sub-block with a pseudorange in mm. */
static void type1(int svid, int type, int info, int64_t range, int doppler,
    int carrier, int cn0, int lock, int n2)
{
    add(1, 1);
    add((uint64_t)type, 1);
    add((uint64_t)svid, 1);
    add((uint64_t)(range >> 32), 1);
    add((uint32_t)range, 4);
    add((uint32_t)doppler, 4);
    add((uint64_t)(carrier & 0xffff), 2);
    add((uint64_t)(carrier >> 16), 1);
    add((uint64_t)cn0, 1);
    add((uint64_t)lock, 2);
    add((uint64_t)info, 1);
    add((uint64_t)n2, 1);
}

static void type2(int type, int info, int range, int doppler, int carrier,
    int cn0, int lock)
{
    add((uint64_t)type, 1);
    add((uint64_t)lock, 1);
    add((uint64_t)cn0, 1);
    add((uint64_t)((range >> 16 & 7) | (doppler >> 16 & 31) << 3), 1);
    add((uint64_t)(carrier >> 16), 1);
    add((uint64_t)info, 1);
    add((uint64_t)(range & 0xffff), 2);
    add((uint64_t)(carrier & 0xffff), 2);
    add((uint64_t)(doppler & 0xffff), 2);
}

#define NA_CARRIER (-128 * 65536)

/** Writes one epoch.  The third has a loss of lock on G05 L1. */
static void write_epoch(FILE *file, int idx)
{
    start_block(4027, 1, TOW0 + 30000 * (unsigned int)idx);
    add(4, 1);
    add(20, 1);
    add(12, 1);
    add(0, 1);
    add(0, 1);
    add(0, 1);
    /* GPS: L1 C/A, then L2 P(Y), and L1C without a phase. */
    type1(5, 0, 0, 20000000000 + idx * 1000, -5 - idx, 1234, 140,
        idx == 2 ? 10 : 1000 + 30 * idx, 2);
    type2(2, 0, -1500, -20001, -70000, 120, 254);
    type2(5, 0, 250, 0, NA_CARRIER, 255, 255);
    /* GLONASS slot 3, channel -4, with a half-cycle ambiguity. */
    type1(40, 8, (-4 + 8) << 3 | 4, 21000000000, INT32_MIN, 0, 100, 65535, 0);
    /* BeiDou C41 on B1I, and a signal number above 31 (B2b, 34). */
    type1(223, 28, 0, 22000000000, 0, 1, 130, 500, 1);
    type2(31, (34 - 32) << 3, 0, 0, 0, 130, 254);
    /* The other antenna is ignored. */
    type1(7, 0 | 1 << 5, 0, 23000000000, 0, 1, 130, 500, 0);
    end_block(file);
}

/** Starts a MeasEpoch block with \a n1 satellites. */
static void start_epoch(int idx, int n1, int flags)
{
    start_block(4027, 1, TOW0 + 30000 * (unsigned int)idx);
    add((uint64_t)n1, 1);
    add(20, 1);
    add(12, 1);
    add((uint64_t)flags, 1);
    add(0, 2);
}

/** Writes epochs in which signals move between types of sub-block, the
 * E6 component changes, and GLONASS L3 comes before the FDMA signals. */
static void write_signals(const char name[])
{
    /* L1 C/A lock times: G05 is Type1 when even, and Type2 when odd.
     * Lock is lost only before epoch 3. */
    static const int lock[5] = { 1000, 254, 1060, 10, 40 };
    /* G06 is clipped at epoch 1, then has less than at epoch 0. */
    static const int lock6[5] = { 1000, 254, 500, 530, 560 };
    FILE *file = fopen(name, "wb");
    int idx;

    if (!file)
        BAIL_OUT("unable to create %s", name);
    write_setup(file);
    for (idx = 0; idx < 5; ++idx)
    {
        /* CommonFlags has other bits set too. */
        start_epoch(idx, 6, idx == 1 || idx == 2 ? 0x41 : 0x01);
        if (idx & 1)
        {
            type1(5, 2, 0, 20000000000, 0, 1, 140, 2000 + 30 * idx, 1);
            type2(0, 0, 0, 0, 1, 140, lock[idx]);
        }
        else
            type1(5, 0, 0, 20000000000, 0, 1, 140, lock[idx], 0);
        if (idx == 1)
        {
            type1(6, 2, 0, 20000000000, 0, 1, 140, 2000 + 30 * idx, 1);
            type2(0, 0, 0, 0, 1, 140, lock6[idx]);
        }
        else
            type1(6, 0, 0, 20000000000, 0, 1, 140, lock6[idx], 0);
        /* E01 has E6 in Type2, and E02 has it in Type1. */
        type1(71, 17, 0, 23000000000, 0, 1, 140, 1000 + 30 * idx, 1);
        type2(19, 0, 0, 0, 1, 140, 254);
        type1(72, 19, 0, 24000000000, 0, 1, 140, 1000 + 30 * idx, 0);
        /* R03 has L1 first at epoch 0, and then L3. */
        if (!idx)
            type1(40, 8, (-4 + 8) << 3, 21000000000, 0, 1, 140, 1000, 0);
        else
        {
            type1(40, 12, 0, 21000000000, 0, 1, 140, 1000 + 30 * idx, 1);
            type2(8, 0, 0, 1, 1, 140, 254);
        }
        /* The channel of R04 is never known. */
        type1(41, 12, 0, 22000000000, 0, 1, 140, 1000 + 30 * idx, 1);
        type2(8, 0, 0, 1, 1, 140, 254);
        end_block(file);
    }
    fclose(file);
}

static void write_nav(FILE *file, const struct nav_vector *vec, int failed,
    int source, int svid, int freq)
{
    int ii;

    start_block(vec->block, 0, vec->tow * 1000);
    add((uint64_t)svid, 1);
    add(!failed, 1);
    add(0, 1);
    add((uint64_t)source, 1);
    add((uint64_t)freq, 1);
    add(1, 1);
    for (ii = 0; ii < vec->n_words; ++ii)
        add(vec->word[ii] ^ (failed && ii == vec->n_words / 3 ? 0x100 : 0), 4);
    end_block(file);
}

/** Writes three epochs, or leaves out the second one if \a scrambled is
 * negative, or marks the epochs in the bit mask \a scrambled as such. */
static void write_scrambled(const char name[], int scrambled)
{
    FILE *file = fopen(name, "wb");
    int idx;

    if (!file)
        BAIL_OUT("unable to create %s", name);
    write_setup(file);
    for (idx = 0; idx < 3; ++idx)
    {
        if (scrambled < 0 && idx == 1)
            continue;
        start_epoch(idx, 1, scrambled > 0 && scrambled >> idx & 1 ? 0x81 : 0x01);
        type1(5, 0, 0, 20000000000, 0, 1, 140, 1000 + 30 * idx, 0);
        end_block(file);
    }
    fclose(file);
}

/** Writes an epoch and one message, which might fail its parity. */
static void write_one_nav(const char name[], int idx, int failed)
{
    FILE *file = fopen(name, "wb");

    if (!file)
        BAIL_OUT("unable to create %s", name);
    write_setup(file);
    write_epoch(file, idx);
    write_nav(file, &nav_vectors[0], failed, nav_vectors[0].source,
        nav_vectors[0].svid, 0);
    fclose(file);
}

static void write_sbf(const char name[], int damage)
{
    FILE *file = fopen(name, "wb");
    size_t ii;

    if (!file)
        BAIL_OUT("unable to create %s", name);
    write_setup(file);
    write_epoch(file, 0);
    for (ii = 0; ii < N_VECTORS; ++ii)
    {
        write_nav(file, &nav_vectors[ii], 0, nav_vectors[ii].source,
            nav_vectors[ii].svid, 0);
        /* The same time, but not correct. */
        write_nav(file, &nav_vectors[ii], 1, nav_vectors[ii].source,
            nav_vectors[ii].svid, 0);
    }
    /* A page with halves from both signals counts as E1-B. */
    write_nav(file, &nav_vectors[4], 0, 21 | 32, nav_vectors[4].svid, 0);
    /* Two GLONASS satellites without slots; string 4 names only one. */
    write_nav(file, &nav_vectors[7], 0, 8, 62, GLO_STRING4_FREQ);
    write_nav(file, &nav_vectors[7], 0, 8, 62, GLO_STRING4_FREQ + 1);
    write_nav(file, &glo_string4, 0, 8, 62, GLO_STRING4_FREQ);
    /* A geostationary BeiDou satellite does not send D1. */
    write_nav(file, &nav_vectors[8], 0, 28, 141, 0);
    if (damage)
    {
        fputs("$@junk", file);
        write_epoch(file, 1);
        fseek(file, -20, SEEK_CUR);
        fputc(0x55, file);
        fseek(file, 0, SEEK_END);
    }
    else
        write_epoch(file, 1);
    write_epoch(file, 2);
    fclose(file);
}

/* ---- Checks ---- */

static int run(const char *fmt, const char *aa, const char *bb)
{
    char cmd[2048];
    int status;

    snprintf(cmd, sizeof cmd, fmt, aa, bb);
    status = system(cmd);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static char *slurp(const char name[], size_t *p_len)
{
    FILE *file = fopen(name, "rb");
    char *data = calloc(1, 1 << 20);

    if (!file || !data)
        BAIL_OUT("unable to read %s", name);
    *p_len = fread(data, 1, (1 << 20) - RINEX_EXTRA - 1, file);
    fclose(file);
    return data;
}

static int64_t value(struct rinex_data *data, const char *sv, const char *code,
    int epoch, char *lli)
{
    struct rinex_system_data *sys = &data->sys[sv[0] & 31];
    int ii, jj;

    for (ii = sys->sv.start; ii < sys->sv.end; ++ii)
    {
        if (!data->sv[ii] || strcmp(data->sv[ii]->id, sv))
            continue;
        for (jj = 0; jj < sys->n_obs; ++jj)
        {
            if (strcmp(sys->obs[jj], code) || data->sv[ii]->start[jj] < 0)
                continue;
            if (lli)
                *lli = data->lli[data->sv[ii]->start[jj] + epoch];
            return data->obs[data->sv[ii]->start[jj] + epoch];
        }
    }
    return INT64_MIN;
}

static int64_t cycles(double range, double freq, double offset)
{
    return llround((range * freq / 299792458.0 + offset) * 1000);
}

static void test_observations(const char name[])
{
    struct rinex_data data;
    char lli = '?';
    int err;

    err = srnx_load(name, &data);
    ok(!err, "loads the output: %s", err ? data.error : "ok");
    if (err)
        return;
    cmp_ok(data.epoch_used, "==", 3, "three epochs");
    cmp_ok(data.epoch[2].yyyy_mm_dd, "==", 20250410, "date");
    ok(data.epoch[2].hh_mm == 2 && data.epoch[2].sec_e7 == 300000000
        ? 1 : (diag("%d %d", data.epoch[2].hh_mm, data.epoch[2].sec_e7), 0),
        "time");

    ok(value(&data, "G05", "C1C", 1, NULL) == 20000001000, "C1C");
    ok(value(&data, "G05", "L1C", 1, NULL)
        == cycles(20000001, 1575.42e6, 1.234), "L1C");
    ok(value(&data, "G05", "D1C", 0, NULL) == -1, "D1C");
    ok(value(&data, "G05", "S1C", 0, NULL) == 45000, "S1C");
    ok(value(&data, "G05", "C2W", 0, NULL) == 19999998500, "C2W");
    ok(value(&data, "G05", "L2W", 0, NULL)
        == cycles(19999998.5, 1227.6e6, -70), "L2W");
    ok(value(&data, "G05", "D2W", 0, NULL)
        == llround((-0.0005 * 1227.6 / 1575.42 - 2.0001) * 1000), "D2W");
    ok(value(&data, "G05", "S2W", 0, NULL) == 30000,
        "S2W has no 10 dB offset");
    ok(value(&data, "G05", "C1L", 0, NULL) == 20000000250
        && value(&data, "G05", "L1L", 0, NULL) == INT64_MIN
        && value(&data, "G05", "S1L", 0, NULL) == INT64_MIN,
        "missing phase and signal strength");
    value(&data, "G05", "L1C", 1, &lli);
    ok(lli == ' ', "no loss of lock at epoch 1");
    value(&data, "G05", "L1C", 2, &lli);
    ok(lli == '1', "loss of lock at epoch 2");
    ok(value(&data, "R03", "L1C", 0, &lli)
        == cycles(21000000, 1602e6 - 4 * 562500.0, 0) && lli == '2',
        "GLONASS phase and half-cycle flag");
    ok(value(&data, "R03", "D1C", 0, NULL) == INT64_MIN, "missing Doppler");
    ok(value(&data, "C41", "C2I", 0, NULL) == 22000000000
        && value(&data, "C41", "C7D", 0, NULL) == 22000000000,
        "BeiDou C41, and a signal number above 31");
    ok(value(&data, "G07", "C1C", 0, NULL) == INT64_MIN,
        "other antenna is ignored");

    ok(strstr(data.file_header, "3001234             SEPT POLARX5        5.5.0")
        && strstr(data.file_header, "ANT-1               TRM57971.00     NONE")
        && strstr(data.file_header, "  6378237.0000        0.0000        0.0000")
        && strstr(data.file_header, "        0.1250        0.0000        0.0000")
        && strstr(data.file_header, "  1 R03 -4 "), "header");
    free_rinex_data(&data);
}

/** Checks the loss-of-lock indicators of a satellite's L1C. */
static void check_lli(struct rinex_data *data, const char *sv,
    const char *expect)
{
    char lli[6] = "";
    int ii;

    for (ii = 0; ii < 5; ++ii)
        value(data, sv, "L1C", ii, &lli[ii]);
    is(lli, expect, "%s loss of lock", sv);
}

static void test_signals(const char name[])
{
    static const char *const sv[2] = { "E01", "E02" };
    static const char types[4] = { 'C', 'L', 'D', 'S' };
    struct rinex_data data;
    int err, ii, jj, kk, good = 1;

    err = srnx_load(name, &data);
    ok(!err, "loads the output: %s", err ? data.error : "ok");
    if (err)
        return;

    check_lli(&data, "G05", "   1 ");
    check_lli(&data, "G06", "  1  ");

    for (ii = 0; ii < 2; ++ii)
    {
        for (jj = 0; jj < 4; ++jj)
        {
            char e6b[4] = { types[jj], '6', 'B', 0 };
            char e6c[4] = { types[jj], '6', 'C', 0 };
            for (kk = 0; kk < 5; ++kk)
            {
                int is_b = kk == 1 || kk == 2;
                good &= (value(&data, sv[ii], e6b, kk, NULL) != INT64_MIN)
                    == is_b;
                good &= (value(&data, sv[ii], e6c, kk, NULL) != INT64_MIN)
                    == !is_b;
            }
        }
    }
    ok(good, "E6 is 6B or 6C as CommonFlags says");

    ok(strstr(data.file_header, "  1 R03 -4  ") != NULL,
        "L3 does not change the GLONASS channel");
    ok(value(&data, "R03", "L1C", 1, NULL)
        == cycles(21000000, 1602e6 - 4 * 562500.0, 0.001),
        "L1 after L3 uses the earlier channel");
    ok(value(&data, "R03", "L3Q", 1, NULL)
        == cycles(21000000, 1202.025e6, 0.001), "L3 phase");
    ok(value(&data, "R04", "C1C", 1, NULL) == 22000000000
        && value(&data, "R04", "L1C", 1, NULL) == INT64_MIN
        && value(&data, "R04", "D1C", 1, NULL) == INT64_MIN,
        "no L1 phase or Doppler if the channel is unknown");
    free_rinex_data(&data);
}

static void test_nav(const char name[])
{
    struct srnx_reader *srnx = NULL;
    struct srnx_nav nav;
    int64_t offset;
    size_t total = 0, failed = 0, flagged = 0, e1b = 0, r27 = 0, ii;
    int idx, res, format, formats = 0, times_ok = 1;

    ok(!srnx_open(&srnx, name, 0) && !srnx_unaccounted(srnx),
        "has nothing unaccounted for");
    for (idx = 0; !(res = srnx_read_nav(srnx, idx, &nav)); ++idx)
    {
        if (srnx_find_nav(srnx, idx, &format, &offset)
            || format != (int)nav.format || offset <= 0)
            formats = -100;
        ++formats;
        for (ii = 0; ii < nav.n_msgs; ++ii)
        {
            size_t jj;
            if (!strcmp(nav.msg[ii].sv, "R27"))
            {
                ++r27;
                continue;
            }
            for (jj = 0; nav_vectors[jj].format != format; ++jj)
                ;
            times_ok &= nav.msg[ii].time
                == (VECTOR_WEEK * 604800LL + nav_vectors[jj].tow) * 10
                && !strcmp(nav.msg[ii].sv, nav_vectors[jj].sv);
            ++total;
            failed += !nav.msg[ii].check_ok;
            flagged += !nav.msg[ii].rx_ok;
            e1b += !strcmp(nav.msg[ii].sig, "1B");
        }
        ok((nav.qualifiers == SRNX_NAV_RECONSTRUCTED)
            == (format == SRNX_NAV_LNAV), "qualifiers for format %d", format);
        srnx_nav_free(&nav);
    }
    cmp_ok(res, "==", SRNX_NO_CHUNK, "no more chunks");
    ok(!srnx_error(srnx), "without an error message");
    cmp_ok(formats, "==", (int)N_VECTORS, "all formats");
    ok(times_ok, "satellites and times");
    ok(total == 2 * N_VECTORS + 1 && failed == N_VECTORS
        && flagged == N_VECTORS && e1b == 1,
        "%zu messages, %zu failed, %zu flagged, %zu from E1-B",
        total, failed, flagged, e1b);
    cmp_ok(r27, "==", 2, "messages from a satellite named by string 4");
    srnx_close(srnx);
}

/** Checks that nonsense in what used to be padding is not an error, but
 * that a directory which leads nowhere is. */
static void test_bad_offsets(const char name[])
{
    struct srnx_reader *srnx = NULL;
    struct srnx_nav nav;
    struct srnx_aux aux;
    size_t len, ii, pos;
    char *data = slurp(name, &len), saved[16];

    /* The offsets follow four one-byte values. */
    for (pos = 9; data[pos] & 0x80; ++pos)
        ;
    ++pos;
    memcpy(saved, data + pos, 21 - pos);

    memset(data + pos, 0xff, 21 - pos);
    rnx_digest(2, data, 21, (unsigned char *)data + 21);
    srnx_reset(&srnx);
    ok(!srnx_open_buffer(srnx, data, len, SRNX_OPEN_UNCHECKED)
        && srnx_get_aux(srnx, 0, &aux) == SRNX_NO_CHUNK
        && srnx_read_nav(srnx, 0, &nav) == SRNX_NO_CHUNK,
        "overlong ADIR offset is ignored");

    memset(data + pos, 0, 21 - pos);
    data[pos] = 30;
    rnx_digest(2, data, 21, (unsigned char *)data + 21);
    srnx_reset(&srnx);
    ok(!srnx_open_buffer(srnx, data, len, SRNX_OPEN_UNCHECKED)
        && srnx_get_aux(srnx, 0, &aux) == SRNX_NO_CHUNK
        && srnx_read_nav(srnx, 0, &nav) == SRNX_NO_CHUNK,
        "ADIR offset to something else is ignored");
    ok(srnx_unaccounted(srnx) != NULL, "but prevents rewriting the file");

    memcpy(data + pos, saved, 21 - pos);
    rnx_digest(2, data, 21, (unsigned char *)data + 21);
    for (ii = 21; ii < len && memcmp(data + ii, "NAVM", 4); ++ii)
        ;
    data[ii] = 'X';
    srnx_reset(&srnx);
    ok(!srnx_open_buffer(srnx, data, len, SRNX_OPEN_UNCHECKED)
        && srnx_read_nav(srnx, 0, &nav) == SRNX_CORRUPT && srnx_error(srnx),
        "missing NAVM chunk is an error");
    srnx_close(srnx);
    free(data);
}

static int same_files(const char *aa, const char *bb)
{
    size_t len_a, len_b;
    char *data_a = slurp(aa, &len_a), *data_b = slurp(bb, &len_b);
    int same = len_a == len_b && !memcmp(data_a, data_b, len_a);

    free(data_a);
    free(data_b);
    return same;
}

/** Copies \a in to \a out with changes that rnx2srnx must handle:
 * 'p' sets the last byte of the SRNX padding, 'a' changes the FOURCC of
 * the first NAVM chunk and its ADIR entry to one that does not exist, and
 * 'o' changes only the chunk, and removes ADIR. */
static void change_file(const char in[], const char out[], char how)
{
    size_t len, pos, start = 0;
    char *data = slurp(in, &len);
    FILE *file;

    if (how == 'p')
        data[20] = 1;
    if (how == 'o')
    {
        for (pos = 9; data[pos] & 0x80; ++pos)
            ;
        memset(data + pos + 1, 0, 20 - pos);
    }
    rnx_digest(2, data, 21, (unsigned char *)data + 21);

    /* Walk the chunks. */
    for (pos = 25; how != 'p' && pos < len - 32; )
    {
        const char *fourcc = data + pos;
        size_t payload_len = 0, end = pos + 4;
        int shift = 0;

        do
            payload_len |= (size_t)(data[end] & 127) << shift;
        while (shift += 7, data[end++] & 0x80);
        end += payload_len;
        if (!start && !memcmp(fourcc, "NAVM", 4))
        {
            start = pos;
            memcpy(data + pos, "XYZW", 4);
        }
        else if (how == 'a' && !memcmp(fourcc, "ADIR", 4))
            memcpy(data + end - payload_len, "XYZW", 4);
        rnx_digest(2, data + pos, end - pos, (unsigned char *)data + end);
        pos = end + 4;
    }
    rnx_digest(5, data, len - 32, (unsigned char *)data + len - 32);
    file = fopen(out, "wb");
    if (!file || fwrite(data, 1, len, file) != len || fclose(file))
        BAIL_OUT("unable to write %s", out);
    free(data);
}

/** Checks that two files have the same auxiliary chunks.
 * With \a whole, that includes their digests. */
static int same_aux(const char *aa, const char *bb, int whole)
{
    struct srnx_reader *srnx[2] = { NULL, NULL };
    struct srnx_aux aux[2];
    int ii, res[2], same = 1;

    if (srnx_open(&srnx[0], aa, 0) || srnx_open(&srnx[1], bb, 0))
        same = 0;
    for (ii = 0; same; ++ii)
    {
        res[0] = srnx_get_aux(srnx[0], ii, &aux[0]);
        res[1] = srnx_get_aux(srnx[1], ii, &aux[1]);
        if (res[0] || res[1])
        {
            same = res[0] == SRNX_NO_CHUNK && res[1] == SRNX_NO_CHUNK;
            break;
        }
        same = !strcmp(aux[0].fourcc, aux[1].fourcc)
            && aux[0].key == aux[1].key
            && aux[0].payload_len == aux[1].payload_len
            && !memcmp(aux[0].payload, aux[1].payload, aux[0].payload_len)
            && (!whole || (aux[0].chunk_len == aux[1].chunk_len
                && !memcmp(aux[0].chunk, aux[1].chunk, aux[0].chunk_len)));
    }
    srnx_close(srnx[0]);
    srnx_close(srnx[1]);
    return same && ii > 0;
}

static int run_error(const char *options, const char *message)
{
    size_t len;
    char *text;
    int found;

    unlink("bad.srnx");
    if (run(RNX2SRNX_PATH " --recompress %s bad.srnx 2>%s", options, "err.txt")
            != 1 || !access("bad.srnx", F_OK))
        return 0;
    text = slurp("err.txt", &len);
    found = strstr(text, message) != NULL;
    free(text);
    return found;
}

static void test_rewrite(void)
{
    /* No observations change, so this should give the same file. */
    ok(!run(RNX2SRNX_PATH " --recompress %s %s", "a.srnx", "e.srnx")
        && same_files("a.srnx", "e.srnx"), "rnx2srnx keeps messages");
    ok(!run(RNX2SRNX_PATH " --recompress - %s <%s", "g.srnx", "a.srnx")
        && same_files("a.srnx", "g.srnx"), "and from stdin");
    ok(!run(RNX2SRNX_PATH " --recompress --chunk-digest=0 %s %s",
        "a.srnx", "h.srnx") && same_aux("a.srnx", "h.srnx", 0),
        "and with a different digest");
    ok(!run(RNX2SRNX_PATH " --recompress --socd %s %s", "a.srnx", "i.srnx")
        && same_aux("a.srnx", "i.srnx", 1), "and when other chunks change");

    change_file("a.srnx", "aux.srnx", 'a');
    ok(!run(RNX2SRNX_PATH " --recompress --socd %s %s", "aux.srnx", "j.srnx")
        && same_aux("aux.srnx", "j.srnx", 1), "copies an unknown chunk");
    ok(run_error("--chunk-digest=0 aux.srnx", "digest of a XYZW chunk"),
        "does not change the digest of an unknown chunk");

    change_file("a.srnx", "pad.srnx", 'p');
    ok(run_error("pad.srnx", "unrecognized data in the SRNX chunk"),
        "does not drop unknown header data");
    change_file("a.srnx", "orphan.srnx", 'o');
    ok(run_error("orphan.srnx", "ADIR does not list"),
        "does not drop an unlisted chunk");
}

/** Checks that scrambled measurements are not converted. */
static void test_scrambled(void)
{
    size_t len;
    char *text;

    write_scrambled("some.sbf", 2);
    write_scrambled("gap.sbf", -1);
    write_scrambled("all.sbf", 7);
    ok(!run(SBF2SRNX_PATH " -o %s some.sbf 2>%s", "l.srnx", "err.txt")
        && !run(SBF2SRNX_PATH " -o %s %s", "m.srnx", "gap.sbf")
        && same_files("l.srnx", "m.srnx"), "skips a scrambled epoch");
    text = slurp("err.txt", &len);
    ok(strstr(text, "skipped 1 epochs with scrambled") != NULL,
        "warns about scrambling");
    free(text);
    ok(run(SBF2SRNX_PATH " -o %s all.sbf 2>%s", "n.srnx", "/dev/null") == 1
        && access("n.srnx", F_OK), "fails if every epoch is scrambled");
}

/** Checks which of two copies of a message --no-failed keeps. */
static void test_failed_copy(void)
{
    write_one_nav("failed0.sbf", 0, 1);
    write_one_nav("good0.sbf", 0, 0);
    write_one_nav("good1.sbf", 1, 0);
    ok(!run(SBF2SRNX_PATH " --navm --no-failed -o %s failed0.sbf %s",
            "o.srnx", "good1.sbf")
        && !run(SBF2SRNX_PATH " --navm --no-failed -o %s good0.sbf good1.sbf"
            " 2>%s", "p.srnx", "/dev/null")
        && same_files("o.srnx", "p.srnx"),
        "--no-failed keeps a later file's good copy of a message");
}

/** Does the file have any auxiliary chunks, or is it unreadable? */
static int has_aux(const char name[])
{
    struct srnx_reader *srnx = NULL;
    struct srnx_aux aux;
    int res = srnx_open(&srnx, name, 0) || srnx_get_aux(srnx, 0, &aux) != SRNX_NO_CHUNK;

    srnx_close(srnx);
    return res;
}

int main(void)
{
    static const char *const outputs[] = { "a.srnx", "b.srnx", "c.srnx",
        "d.srnx", "e.srnx", "f.srnx", "g.srnx", "h.srnx", "i.srnx",
        "j.srnx", "k.srnx", "l.srnx", "m.srnx", "n.srnx",
        "o.srnx", "p.srnx", "a.rnx" };
    size_t ii, len;
    char *text;

    plan(NO_PLAN);
    setenv("SOURCE_DATE_EPOCH", "1700000000", 1);
    for (ii = 0; ii < sizeof outputs / sizeof outputs[0]; ++ii)
        unlink(outputs[ii]);
    write_sbf("good.sbf", 0);
    write_sbf("bad.sbf", 1);

    ok(!run(SBF2SRNX_PATH " --navm --rinex=%s -o %s good.sbf", "a.rnx", "a.srnx"),
        "converts");
    test_observations("a.srnx");
    test_nav("a.srnx");
    test_bad_offsets("a.srnx");
    ok(run(SBF2SRNX_PATH " --navm -o %s good.sbf 2>%s", "a.srnx", "/dev/null") == 1,
        "does not overwrite");

    ok(!run(SBF2SRNX_PATH " --navm -o %s - <%s", "b.srnx", "good.sbf")
        && same_files("a.srnx", "b.srnx"), "same from stdin");
    ok(!run(SBF2SRNX_PATH " --navm -o %s good.sbf good.sbf 2>%s", "c.srnx", "err.txt")
        && same_files("a.srnx", "c.srnx"), "drops what overlaps");

    ok(!run(SBF2SRNX_PATH " --navm -o %s bad.sbf 2>%s", "d.srnx", "err.txt"),
        "converts a damaged file");
    text = slurp("err.txt", &len);
    ok(strstr(text, "damaged SBF block") != NULL, "warns about damage");
    free(text);

    write_signals("signals.sbf");
    ok(!run(SBF2SRNX_PATH " --navm -o %s %s", "k.srnx", "signals.sbf"),
        "converts changes of signals");
    test_signals("k.srnx");
    test_scrambled();
    test_failed_copy();

    test_rewrite();
    ok(!run(SBF2SRNX_PATH " -o %s %s", "f.srnx", "good.sbf")
        && !has_aux("f.srnx"), "writes no messages by default");
    test_observations("f.srnx");
    unlink("f.srnx");
    ok(run(SBF2SRNX_PATH " --no-failed -o %s good.sbf 2>%s", "f.srnx",
        "/dev/null") == 1 && access("f.srnx", F_OK), "--no-failed needs --navm");
    ok(run(SBF2SRNX_PATH " --level=3 -o %s good.sbf 2>%s", "f.srnx",
        "/dev/null") == 1 && access("f.srnx", F_OK), "--level needs --navm");
    ok(!run(SBF2SRNX_PATH " --navm --level=1 -o %s %s", "f.srnx", "good.sbf"),
        "converts with --navm --level");
    test_observations("f.srnx");
    test_nav("f.srnx");
    unlink("f.srnx");

    done_testing();
}
