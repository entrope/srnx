/** srnx_nav.c - Encoding and decoding of SRNX NAVM chunk payloads.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/srnx_nav.h"

#include <stdlib.h>
#include <string.h>
#if defined(HAVE_ZSTD)
# include <zstd.h>
#endif

/* Largest Window_Size that the format allows is 1 << 23 bytes. */
#define NAV_WINDOW_LOG 23

#define NAV_DEFAULT_LEVEL 19

/* Latest time accepted by the decoder, in units of 0.1 s.  This is well
 * beyond any real time, and keeps sums of times from overflowing. */
#define NAV_MAX_TIME ((uint64_t)1 << 48)

/** nav_range is a range of message bits, in a list that ends with n = 0. */
struct nav_range
{
    unsigned short start, n;
};

/** nav_tow says where a page's time of week is, if its type has one. */
struct nav_tow
{
    unsigned char type;
    struct nav_range range[3];
};

/** nav_layout describes a message format. */
struct nav_layout
{
    int format;
    int duration;   /* 0.1 s */
    int n_bits;
    int crc_start;  /* 0 if there is not exactly one CRC */
    struct nav_range part[2][3];
};

static const struct nav_layout nav_layouts[] = {
    { SRNX_NAV_LNAV, 60, 300, 0, { { { 0, 240 }, { 240, 60 } } } },
    { SRNX_NAV_CNAV_L2C, 120, 300, 276, { { { 0, 240 }, { 240, 60 } } } },
    { SRNX_NAV_CNAV_L5, 60, 300, 276, { { { 0, 240 }, { 240, 60 } } } },
    { SRNX_NAV_FNAV, 100, 238, 214, { { { 0, 238 } } } },
    { SRNX_NAV_INAV, 20, 228, 196,
        { { { 0, 132 }, { 196, 24 } }, { { 132, 64 }, { 220, 8 } } } },
    { SRNX_NAV_SBAS_L1, 10, 250, 226, { { { 0, 250 } } } },
    { SRNX_NAV_SBAS_L5, 10, 250, 226, { { { 0, 250 } } } },
    { SRNX_NAV_GLO, 20, 85, 0, { { { 0, 85 } } } },
    { SRNX_NAV_BDS_D1, 60, 300, 0, { { { 0, 300 } } } },
    { SRNX_NAV_BCNAV1, 180, 878, 0, { { { 0, 614 } }, { { 614, 264 } } } },
    { SRNX_NAV_BCNAV2, 30, 288, 264, { { { 0, 288 } } } }
};

/* Where each CRC in a B-CNAV1 message starts, and where its data does. */
#define BCNAV1_DATA2 14
#define BCNAV1_CRC2 590
#define BCNAV1_DATA3 614
#define BCNAV1_CRC3 854

static const struct nav_tow fnav_tow[] = {
    { 1, { { 167, 20 } } }, { 2, { { 194, 20 } } },
    { 3, { { 186, 20 } } }, { 4, { { 189, 20 } } }
};

static const struct nav_tow inav_tow[] = {
    { 0, { { 110, 4 }, { 116, 16 } } },
    { 5, { { 87, 20 } } },
    { 6, { { 107, 7 }, { 116, 13 } } }
};

static const unsigned char sbas_l1_preamble[3] = { 0xC6, 0x53, 0x9A };
static const unsigned char sbas_l5_preamble[6] = { 0xA, 5, 0xC, 6, 9, 3 };

static const struct nav_layout *nav_layout(int format)
{
    size_t ii;

    for (ii = 0; ii < sizeof nav_layouts / sizeof nav_layouts[0]; ++ii)
        if (nav_layouts[ii].format == format)
            return &nav_layouts[ii];
    return NULL;
}

/* Doc comment in srnx_nav.h. */
int srnx_nav_bits(int format)
{
    const struct nav_layout *lay = nav_layout(format);
    return lay ? lay->n_bits : 0;
}

/* Doc comment in srnx_nav.h. */
int srnx_nav_duration(int format)
{
    const struct nav_layout *lay = nav_layout(format);
    return lay ? lay->duration : 0;
}

/* ---- Bit fields, most significant bit first ---- */

/** Returns the \a n bits (at most 32) of \a bits from bit \a start. */
static uint32_t get_bits(const unsigned char *bits, int start, int n)
{
    uint64_t val = 0;
    int ii, end = start + n, last = (end + 7) >> 3;

    for (ii = start >> 3; ii < last; ++ii)
        val = val << 8 | bits[ii];
    val >>= last * 8 - end;
    return (uint32_t)(val & (((uint64_t)1 << n) - 1));
}

/** XORs the \a n bits (at most 32) of \a bits from bit \a start with \a val. */
static void xor_bits(unsigned char *bits, int start, int n, uint32_t val)
{
    int ii, end = start + n, last = (end + 7) >> 3;
    uint64_t mask = ((uint64_t)val & (((uint64_t)1 << n) - 1)) << (last * 8 - end);

    for (ii = last - 1; ii >= start >> 3; --ii)
    {
        bits[ii] ^= (unsigned char)mask;
        mask >>= 8;
    }
}

/** Copies ranges of bits between a message and a packed part.
 * Returns the number of bits copied.  The destination bits must be zero.
 */
static int copy_ranges(unsigned char *dst, const unsigned char *src,
    const struct nav_range *range, int unpack)
{
    int ii, pos = 0;

    for (ii = 0; ii < 3 && range[ii].n; ++ii)
    {
        int left = range[ii].n, at = range[ii].start;

        while (left > 0)
        {
            int n = left < 32 ? left : 32;
            xor_bits(dst, unpack ? at : pos, n,
                get_bits(src, unpack ? pos : at, n));
            left -= n;
            at += n;
            pos += n;
        }
    }
    return pos;
}

/** Returns the number of bytes in part \a idx of a message, or 0. */
static int part_bytes(const struct nav_layout *lay, int idx)
{
    int ii, n = 0;

    for (ii = 0; ii < 3; ++ii)
        n += lay->part[idx][ii].n;
    return (n + 7) >> 3;
}

/* ---- Parity and CRC ---- */

/** Computes CRC-24Q over \a bits from bit \a start until bit \a end. */
static uint32_t crc24q(const unsigned char *bits, int start, int end)
{
    /* CRCs of each four-bit value. */
    static const uint32_t table[16] = {
        0x000000, 0x864cfb, 0x8ad50d, 0x0c99f6,
        0x93e6e1, 0x15aa1a, 0x1933ec, 0x9f7f17,
        0xa18139, 0x27cdc2, 0x2b5434, 0xad18cf,
        0x3267d8, 0xb42b23, 0xb8b2d5, 0x3efe2e
    };
    uint32_t crc = 0;
    int pos = (end - start) & 3;

    /* Leading zeros do not affect a CRC that starts from zero. */
    if (pos)
        crc = table[get_bits(bits, start, pos)];
    for (pos += start; pos < end; pos += 4)
        crc = (crc << 4 & 0xffffff)
            ^ table[crc >> 20 ^ get_bits(bits, pos, 4)];
    return crc;
}

static uint32_t parity32(uint32_t val)
{
    val ^= val >> 16;
    val ^= val >> 8;
    val ^= val >> 4;
    return 0x6996 >> (val & 15) & 1;
}

/** Computes the parity bits D25 through D30 of an LNAV word.
 *
 * \param[in] data Source data bits d1 (most significant) through d24.
 * \param[in] prev D29* and D30* in the two least significant bits.
 */
static uint32_t lnav_parity(uint32_t data, uint32_t prev)
{
    /* The bits of the word that affect each parity bit, with D29* and
     * D30* above d1, from IS-GPS-200 Table 20-XIV. */
    static const uint32_t mask[6] = {
        0x2ec7cd2, 0x1763e69, 0x2bb1f34, 0x15d8f9a, 0x1aec7cd, 0x22dea27
    };
    uint32_t word = prev << 24 | data, res = 0;
    int ii;

    for (ii = 0; ii < 6; ++ii)
        res = res << 1 | parity32(word & mask[ii]);
    return res;
}

/** Computes the check bits of a GLONASS string.
 *
 * Bit 7 of the result is for the overall parity (bit 8 of the string),
 * and bits 6 through 0 are for the Hamming code (bits 7 through 1).
 * The overall parity is computed with those bits as they should be, so
 * that the result depends only on the data bits.
 */
static uint32_t glo_check(const unsigned char *bits)
{
    uint32_t hamming = 0, sum = 0;
    int ii, pos = 3;

    /* Data bits have the positions that are not powers of two, starting
     * from the last one sent. */
    for (ii = 76; ii >= 0; --ii, ++pos)
    {
        if (!(pos & (pos - 1)))
            ++pos;
        if (get_bits(bits, ii, 1))
        {
            hamming ^= (uint32_t)pos;
            sum ^= 1;
        }
    }
    return (sum ^ parity32(hamming)) << 7 | hamming;
}

/** Computes the parity bits of a BCH(15,11) code word, whose generator is
 * x^4 + x + 1, from its 11 data bits. */
static uint32_t bch_parity(uint32_t data)
{
    int ii;

    data <<= 4;
    for (ii = 14; ii >= 4; --ii)
        if (data >> ii & 1)
            data ^= (uint32_t)0x13 << (ii - 4);
    return data;
}

/** XORs the parity bits of a BeiDou D1 message with their predictions. */
static void d1_xor_parity(unsigned char *bits)
{
    int ii;

    /* The first 15 bits of word 1 have no parity. */
    xor_bits(bits, 26, 4, bch_parity(get_bits(bits, 15, 11)));
    for (ii = 30; ii < 300; ii += 30)
        xor_bits(bits, ii + 22, 8, bch_parity(get_bits(bits, ii, 11)) << 4
            | bch_parity(get_bits(bits, ii + 11, 11)));
}

/* ---- Transforms ---- */

/** Applies or, if \a inverse, reverses the LNAV transform.
 * \a time is in seconds.
 */
static void lnav_transform(unsigned char *bits, int64_t time, int inverse)
{
    uint32_t tow = (uint32_t)(time / 6 % 100800);
    uint32_t prev = 0;
    int ii;

    for (ii = 0; ii < 10; ++ii)
    {
        uint32_t in = get_bits(bits, 30 * ii, 30), out;
        uint32_t data = in >> 6, stored, flip = 0;

        /* data is source bits; stored is what the file has for them. */
        if (!inverse && prev & 1)
            data ^= 0xffffff;
        stored = data;
        if (ii == 1)
        {
            uint32_t par;

            if (inverse)
                data ^= tow << 7;
            /* Only D29 and D30 depend on both of the last two data bits:
             * d24 is in D29 and D30, and d23 is only in D30. */
            par = lnav_parity(data & ~(uint32_t)3, prev);
            flip = (par >> 1 & 1) | ((par ^ par >> 1) & 1) << 1;
            if (inverse)
                data ^= flip;
            else
                stored ^= tow << 7 ^ flip;
        }

        if (inverse)
        {
            out = (prev & 1 ? data ^ 0xffffff : data) << 6
                | ((in & 63) ^ lnav_parity(data, prev));
            prev = out & 3;
        }
        else
        {
            out = stored << 6 | ((in & 63) ^ lnav_parity(data, prev));
            prev = in & 3;
        }
        xor_bits(bits, 30 * ii, 30, in ^ out);
    }
}

static void xor_tow(unsigned char *bits, const struct nav_tow *tow, size_t n,
    uint32_t type, uint32_t val)
{
    size_t ii;
    int jj, left = 20;

    for (ii = 0; ii < n; ++ii)
    {
        if (tow[ii].type != type)
            continue;
        for (jj = 0; jj < 3 && tow[ii].range[jj].n; ++jj)
        {
            left -= tow[ii].range[jj].n;
            xor_bits(bits, tow[ii].range[jj].start, tow[ii].range[jj].n,
                val >> left);
        }
    }
}

/** XORs a message's parity or CRC bits with their predictions, which
 * depend on its other bits.  Doing this twice has no effect. */
static void xor_check(const struct nav_layout *lay, unsigned char *bits)
{
    switch (lay->format)
    {
    case SRNX_NAV_GLO:
        xor_bits(bits, 77, 8, glo_check(bits));
        break;
    case SRNX_NAV_BDS_D1:
        d1_xor_parity(bits);
        break;
    case SRNX_NAV_BCNAV1:
        xor_bits(bits, BCNAV1_CRC2, 24,
            crc24q(bits, BCNAV1_DATA2, BCNAV1_CRC2));
        xor_bits(bits, BCNAV1_CRC3, 24,
            crc24q(bits, BCNAV1_DATA3, BCNAV1_CRC3));
        break;
    default:
        xor_bits(bits, lay->crc_start, 24, crc24q(bits, 0, lay->crc_start));
        break;
    }
}

/** Applies or, if \a inverse, reverses the transform for a message that
 * ended at \a time, in units of 0.1 s.
 */
static void transform(const struct nav_layout *lay, unsigned char *bits,
    int64_t time, int inverse)
{
    uint32_t val;

    time /= 10;
    if (lay->format == SRNX_NAV_LNAV)
    {
        lnav_transform(bits, time, inverse);
        return;
    }

    if (!inverse)
        xor_check(lay, bits);
    switch (lay->format)
    {
    case SRNX_NAV_CNAV_L2C:
    case SRNX_NAV_CNAV_L5:
        xor_bits(bits, 20, 17, (uint32_t)(time / 6 % 100800));
        break;
    case SRNX_NAV_FNAV:
        /* Add a week so that early times do not give negative values. */
        xor_tow(bits, fnav_tow, sizeof fnav_tow / sizeof fnav_tow[0],
            get_bits(bits, 0, 6), (uint32_t)((time + 604790) % 604800));
        break;
    case SRNX_NAV_INAV:
        xor_tow(bits, inav_tow, sizeof inav_tow / sizeof inav_tow[0],
            get_bits(bits, 2, 6), (uint32_t)((time + 604798) % 604800));
        break;
    case SRNX_NAV_SBAS_L1:
        xor_bits(bits, 0, 8, sbas_l1_preamble[time % 3]);
        break;
    case SRNX_NAV_SBAS_L5:
        xor_bits(bits, 0, 4, sbas_l5_preamble[time % 6]);
        break;
    case SRNX_NAV_GLO:
        /* String 1 has the start of the frame, in hours, minutes and half
         * minutes of GLONASS time.  Rounding to the nearest half minute
         * makes this independent of the number of leap seconds. */
        if (get_bits(bits, 1, 4) != 1)
            break;
        val = (uint32_t)((time + 10795) / 30 % 2880);
        xor_bits(bits, 9, 12, val / 120 << 7 | val / 2 % 60 << 1 | (val & 1));
        break;
    case SRNX_NAV_BDS_D1:
        /* BeiDou time is 14 seconds behind GPS time. */
        val = (uint32_t)((time + 604780) % 604800);
        xor_bits(bits, 18, 8, val >> 12);
        xor_bits(bits, 30, 12, val);
        break;
    case SRNX_NAV_BCNAV1:
        val = (uint32_t)((time + 604768) % 604800);
        xor_bits(bits, 6, 8, val % 3600 / 18);
        xor_bits(bits, 27, 8, val / 3600);
        break;
    case SRNX_NAV_BCNAV2:
        xor_bits(bits, 12, 18, (uint32_t)((time + 604783) % 604800 / 3));
        break;
    }
    if (inverse)
        xor_check(lay, bits);
}

/** Checks whether the stored parity or CRC bits of a transformed message
 * are all zero. */
static int transformed_ok(const struct nav_layout *lay,
    const unsigned char *bits)
{
    uint32_t bad = 0;
    int ii;

    switch (lay->format)
    {
    case SRNX_NAV_LNAV:
        for (ii = 0; ii < 10; ++ii)
            bad |= get_bits(bits, 30 * ii + 24, 6);
        break;
    case SRNX_NAV_GLO:
        bad = get_bits(bits, 77, 8);
        break;
    case SRNX_NAV_BDS_D1:
        bad = get_bits(bits, 26, 4);
        for (ii = 1; ii < 10; ++ii)
            bad |= get_bits(bits, 30 * ii + 22, 8);
        break;
    case SRNX_NAV_BCNAV1:
        bad = get_bits(bits, BCNAV1_CRC2, 24) | get_bits(bits, BCNAV1_CRC3, 24);
        break;
    default:
        bad = get_bits(bits, lay->crc_start, 24);
        break;
    }
    return !bad;
}

/* Doc comment in srnx_nav.h. */
int srnx_nav_check(int format, const unsigned char *bits)
{
    const struct nav_layout *lay = nav_layout(format);
    unsigned char tmp[SRNX_NAV_MAX_BYTES];

    if (!lay)
        return 0;
    memcpy(tmp, bits, (size_t)(lay->n_bits + 7) >> 3);
    transform(lay, tmp, 0, 0);
    return transformed_ok(lay, tmp);
}

/* ---- Encoder ---- */

struct nav_buf
{
    unsigned char *data;
    size_t used, alloc;
    int failed;
};

static void buf_append(struct nav_buf *buf, const void *src, size_t len)
{
    if (buf->failed)
        return;
    if (buf->alloc - buf->used < len)
    {
        size_t alloc = buf->alloc ? buf->alloc : 4096;
        unsigned char *data;

        while (alloc - buf->used < len)
            alloc *= 2;
        data = realloc(buf->data, alloc);
        if (!data)
        {
            buf->failed = 1;
            return;
        }
        buf->data = data;
        buf->alloc = alloc;
    }
    memcpy(buf->data + buf->used, src, len);
    buf->used += len;
}

static void buf_uleb128(struct nav_buf *buf, uint64_t val)
{
    unsigned char out[10];
    size_t len = 0;

    do {
        out[len] = val & 127;
        val >>= 7;
        if (val)
            out[len] |= 128;
        ++len;
    } while (val);
    buf_append(buf, out, len);
}

/** Orders streams by satellite, then signal.  Different signals from one
 * satellite may send the same data. */
static int compare_streams(const struct srnx_nav_msg *aa,
    const struct srnx_nav_msg *bb)
{
    int res = memcmp(aa->sv, bb->sv, 3);
    return res ? res : memcmp(aa->sig, bb->sig, 2);
}

/** Orders messages by stream, then time, then position in the input. */
static int compare_msgs(const void *pa, const void *pb)
{
    const struct srnx_nav_msg *aa = *(const struct srnx_nav_msg *const *)pa;
    const struct srnx_nav_msg *bb = *(const struct srnx_nav_msg *const *)pb;
    int res = compare_streams(aa, bb);

    if (res)
        return res;
    if (aa->time != bb->time)
        return aa->time < bb->time ? -1 : 1;
    return aa < bb ? -1 : aa > bb;
}

/** Writes the description of the stream of \a count messages at \a msg.
 * \a check_ok has the results of the messages' own checks.
 */
static void encode_stream(struct nav_buf *out, const struct srnx_nav *nav,
    const struct srnx_nav_msg *const *msg, const unsigned char *check_ok,
    size_t count, int64_t base, int duration)
{
    size_t ii, jj, n_runs, skipped;
    int64_t last = base;
    int pass;

    buf_append(out, msg[0]->sv, 3);
    buf_append(out, msg[0]->sig, 2);

    for (n_runs = 1, ii = 1; ii < count; ++ii)
        n_runs += msg[ii]->time - msg[ii - 1]->time != duration;
    buf_uleb128(out, n_runs - 1);
    for (ii = 0; ii < count; ii = jj)
    {
        for (jj = ii + 1; jj < count
            && msg[jj]->time - msg[jj - 1]->time == duration; ++jj)
            ;
        buf_uleb128(out, (uint64_t)(msg[ii]->time - last));
        buf_uleb128(out, jj - ii - 1);
        last = msg[jj - 1]->time;
    }

    /* Count the receiver flag exceptions, then write them. */
    if (nav->qualifiers & SRNX_NAV_FLAGS_UNKNOWN)
    {
        buf_uleb128(out, 0);
        return;
    }
    for (pass = 0, n_runs = 0; pass < 2; ++pass)
    {
        if (pass)
            buf_uleb128(out, n_runs);
        for (ii = 0, skipped = 0; ii < count; ii = jj)
        {
            jj = ii + 1;
            if (!msg[ii]->rx_ok == !check_ok[ii])
            {
                ++skipped;
                continue;
            }
            while (jj < count && !msg[jj]->rx_ok != !check_ok[jj])
                ++jj;
            if (pass)
            {
                buf_uleb128(out, skipped);
                buf_uleb128(out, jj - ii - 1);
            }
            else
                ++n_runs;
            skipped = 0;
        }
    }
}

/** Appends \a raw_len bytes at \a raw to \a out as one Zstandard frame. */
static const char *compress_data(struct nav_buf *out, const void *raw,
    size_t raw_len, int level)
{
#if defined(HAVE_ZSTD)
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    size_t bound = ZSTD_compressBound(raw_len), res = 0;
    void *data = malloc(bound);
    const char *err = "out of memory";

    if (cctx && data)
    {
        if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel,
                level ? level : NAV_DEFAULT_LEVEL))
            || ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog,
                NAV_WINDOW_LOG))
            || ZSTD_isError(res = ZSTD_compress2(cctx, data, bound,
                raw, raw_len)))
            err = "Zstandard compression failed";
        else
        {
            buf_append(out, data, res);
            err = NULL;
        }
    }
    free(data);
    ZSTD_freeCCtx(cctx);
    return err;
#else
    (void)out; (void)raw; (void)raw_len; (void)level;
    return "built without Zstandard support";
#endif
}

/* Doc comment in srnx_nav.h. */
const char *srnx_nav_encode(const struct srnx_nav *nav, int level,
    char **p_payload, size_t *p_len)
{
    const struct nav_layout *lay = nav_layout(nav->format);
    const struct srnx_nav_msg **sorted = NULL;
    struct nav_buf out = { NULL, 0, 0, 0 };
    unsigned char *check_ok = NULL, *raw = NULL, *ptr[2];
    const char *err = "out of memory";
    int size[2], total;
    size_t ii, jj, count = nav->n_msgs, n_streams;
    int64_t base;

    *p_payload = NULL;
    *p_len = 0;
    if (!lay)
        return "unsupported navigation message format";
    if (!count)
        return "no navigation messages";
    size[0] = part_bytes(lay, 0);
    size[1] = part_bytes(lay, 1);
    total = size[0] + size[1];
    if (count > SIZE_MAX / sizeof *sorted || count > SIZE_MAX / (size_t)total)
        return "too many navigation messages";

    sorted = malloc(count * sizeof *sorted);
    check_ok = malloc(count);
    raw = calloc(count, (size_t)total);
    if (!sorted || !check_ok || !raw)
        goto out;

    base = nav->msg[0].time;
    for (ii = 0; ii < count; ++ii)
    {
        const struct srnx_nav_msg *msg = &nav->msg[ii];

        if (msg->time < 0 || (uint64_t)msg->time > NAV_MAX_TIME)
        {
            err = "navigation message time out of range";
            goto out;
        }
        if (strlen(msg->sv) != 3 || strlen(msg->sig) != 2)
        {
            err = "bad satellite or signal name for navigation message";
            goto out;
        }
        if (msg->time < base)
            base = msg->time;
        sorted[ii] = msg;
    }
    qsort(sorted, count, sizeof *sorted, compare_msgs);

    /* Transform the messages and divide them into parts. */
    ptr[0] = raw;
    ptr[1] = raw + count * (size_t)size[0];
    for (ii = 0, n_streams = 0; ii < count; ++ii)
    {
        unsigned char bits[SRNX_NAV_MAX_BYTES] = { 0 };

        memcpy(bits, sorted[ii]->bits, (size_t)(lay->n_bits + 7) >> 3);
        transform(lay, bits, sorted[ii]->time, 0);
        check_ok[ii] = (unsigned char)transformed_ok(lay, bits);
        for (jj = 0; jj < 2; ++jj)
        {
            copy_ranges(ptr[jj], bits, lay->part[jj], 0);
            ptr[jj] += size[jj];
        }
        n_streams += !ii || compare_streams(sorted[ii - 1], sorted[ii]);
    }

    buf_uleb128(&out, (uint64_t)lay->format);
    for (ii = 1; ii < 32; ++ii)
        if (nav->qualifiers & SRNX_NAV_QUALIFIER(ii))
            buf_uleb128(&out, ii);
    buf_uleb128(&out, 0);
    buf_uleb128(&out, 1); /* compression schema */
    buf_uleb128(&out, (uint64_t)base);
    buf_uleb128(&out, n_streams - 1);
    for (ii = 0; ii < count; ii = jj)
    {
        for (jj = ii + 1; jj < count
            && !compare_streams(sorted[ii], sorted[jj]); ++jj)
            ;
        encode_stream(&out, nav, sorted + ii, check_ok + ii, jj - ii, base,
            lay->duration);
    }
    err = compress_data(&out, raw, count * (size_t)total, level);
    if (!err && out.failed)
        err = "out of memory";
    if (!err)
    {
        *p_payload = (char *)out.data;
        *p_len = out.used;
        out.data = NULL;
    }

out:
    free(out.data);
    free(raw);
    free(check_ok);
    free(sorted);
    return err;
}

/* ---- Decoder ---- */

struct nav_cursor
{
    const unsigned char *ptr, *end;
    int failed;
};

/** Reads a ULEB128 value.  Sets \a cur->failed if it is not valid. */
static uint64_t cur_uleb128(struct nav_cursor *cur)
{
    uint64_t val = 0;
    int shift;

    for (shift = 0; shift < 64 && cur->ptr < cur->end; shift += 7)
    {
        unsigned char ch = *cur->ptr++;
        if (shift == 63 && ch > 1)
            break;
        val |= (uint64_t)(ch & 127) << shift;
        if (!(ch & 128))
            return val;
    }
    cur->failed = 1;
    cur->ptr = cur->end;
    return 0;
}

/** Walks the stream descriptions at \a cur.
 *
 * With NULL \a msg, this checks them and counts the messages; otherwise,
 * it fills in \a msg except for the bits, with srnx_nav_msg.rx_ok set
 * for each receiver flag exception.
 *
 * \returns NULL on success, else an explanation of the failure.
 */
static const char *walk_streams(struct nav_cursor *cur,
    const struct nav_layout *lay, uint64_t base, uint64_t n_streams,
    size_t max_msgs, struct srnx_nav_msg *msg, size_t *p_count)
{
    size_t total = 0;
    uint64_t ii, jj, kk;

    for (ii = 0; ii < n_streams; ++ii)
    {
        const unsigned char *name = cur->ptr;
        uint64_t n_runs, n_exc, time = base, pos = 0;
        size_t first = total;

        if (cur->end - cur->ptr < 5)
            return "truncated navigation stream description";
        if (memchr(name, 0, 5))
            return "bad satellite or signal name in navigation stream";
        cur->ptr += 5;
        n_runs = cur_uleb128(cur);
        for (jj = 0; jj <= n_runs && !cur->failed; ++jj)
        {
            uint64_t gap = cur_uleb128(cur), count = cur_uleb128(cur);

            if (cur->failed)
                break;
            if (count >= max_msgs - total)
                return "navigation message count does not match data";
            if (gap > NAV_MAX_TIME
                || count > NAV_MAX_TIME / (unsigned int)lay->duration
                || (time += gap) + count * (unsigned int)lay->duration
                    > NAV_MAX_TIME)
                return "navigation message time out of range";
            for (kk = 0; msg && kk <= count; ++kk)
            {
                struct srnx_nav_msg *out = &msg[total + kk];
                out->time = (int64_t)(time + kk * (unsigned int)lay->duration);
                memcpy(out->sv, name, 3);
                memcpy(out->sig, name + 3, 2);
            }
            time += count * (unsigned int)lay->duration;
            total += count + 1;
        }
        n_exc = cur_uleb128(cur);
        for (jj = 0; jj < n_exc && !cur->failed; ++jj)
        {
            uint64_t skip = cur_uleb128(cur), count = cur_uleb128(cur);

            if (cur->failed)
                break;
            if (skip >= total - first - pos
                || count >= total - first - pos - skip)
                return "bad receiver flag exception in navigation stream";
            pos += skip;
            for (kk = 0; msg && kk <= count; ++kk)
                msg[first + pos + kk].rx_ok = 1;
            pos += count + 1;
        }
        if (cur->failed)
            return "bad number in navigation stream description";
    }
    *p_count = total;
    return NULL;
}

/* Doc comment in srnx_nav.h. */
const char *srnx_nav_decode(struct srnx_nav *nav, const char *payload,
    size_t len)
{
    const struct nav_layout *lay;
    struct nav_cursor cur, streams;
    const unsigned char *ptr[2];
    unsigned char *raw = NULL;
    const char *err;
    uint64_t val, base, n_streams, schema;
    size_t ii, count, raw_len, max_msgs;
    int size[2], total, jj;

    memset(nav, 0, sizeof *nav);
    cur.ptr = (const unsigned char *)payload;
    cur.end = cur.ptr + len;
    cur.failed = 0;

    val = cur_uleb128(&cur);
    lay = val < 256 ? nav_layout((int)val) : NULL;
    if (cur.failed)
        return "truncated NAVM chunk";
    if (!lay)
        return "unsupported navigation message format";
    nav->format = (enum srnx_nav_format)lay->format;
    size[0] = part_bytes(lay, 0);
    size[1] = part_bytes(lay, 1);
    total = size[0] + size[1];

    while ((val = cur_uleb128(&cur)) != 0)
        if (val < 32)
            nav->qualifiers |= SRNX_NAV_QUALIFIER(val);
    schema = cur_uleb128(&cur);
    base = cur_uleb128(&cur);
    n_streams = cur_uleb128(&cur);
    if (cur.failed)
        return "truncated NAVM chunk";
    if (schema > 1)
        return "unsupported NAVM compression schema";
    if (base > NAV_MAX_TIME)
        return "navigation message time out of range";
    if (n_streams >= len)
        return "too many navigation streams";
    ++n_streams;

    /* Check the descriptions, and find where the message data starts. */
    streams = cur;
    max_msgs = SIZE_MAX / sizeof *nav->msg;
    err = walk_streams(&cur, lay, base, n_streams, max_msgs, NULL, &count);
    if (err)
        return err;
    raw_len = (size_t)(cur.end - cur.ptr);
    if (schema == 1)
    {
#if defined(HAVE_ZSTD)
        unsigned long long size64 = ZSTD_getFrameContentSize(cur.ptr, raw_len);
        size_t frame = ZSTD_findFrameCompressedSize(cur.ptr, raw_len);

        if (size64 == ZSTD_CONTENTSIZE_ERROR || ZSTD_isError(frame)
            || frame != raw_len)
            return "NAVM data is not one Zstandard frame";
        if (size64 == ZSTD_CONTENTSIZE_UNKNOWN)
            return "NAVM data has no content size";
        if (size64 != count * (unsigned long long)total)
            return "navigation message count does not match data";
        raw = malloc((size_t)size64);
        if (!raw)
            return "out of memory";
        frame = ZSTD_decompress(raw, (size_t)size64, cur.ptr, raw_len);
        if (ZSTD_isError(frame) || frame != size64)
        {
            free(raw);
            return "NAVM data does not decompress";
        }
        ptr[0] = raw;
#else
        return "built without Zstandard support";
#endif
    }
    else
    {
        if (raw_len / (size_t)total != count || raw_len % (size_t)total)
            return "navigation message count does not match data";
        ptr[0] = cur.ptr;
    }
    ptr[1] = ptr[0] + count * (size_t)size[0];

    nav->msg = calloc(count, sizeof *nav->msg);
    if (!nav->msg)
    {
        free(raw);
        return "out of memory";
    }
    nav->n_msgs = count;
    walk_streams(&streams, lay, base, n_streams, max_msgs, nav->msg, &count);
    for (ii = 0; ii < count; ++ii)
    {
        struct srnx_nav_msg *msg = &nav->msg[ii];

        for (jj = 0; jj < 2; ++jj)
        {
            copy_ranges(msg->bits, ptr[jj], lay->part[jj], 1);
            ptr[jj] += size[jj];
        }
        msg->check_ok = (unsigned char)transformed_ok(lay, msg->bits);
        msg->rx_ok ^= msg->check_ok;
        transform(lay, msg->bits, msg->time, 1);
    }
    free(raw);
    return NULL;
}

/* Doc comment in srnx_nav.h. */
void srnx_nav_free(struct srnx_nav *nav)
{
    free(nav->msg);
    memset(nav, 0, sizeof *nav);
}
