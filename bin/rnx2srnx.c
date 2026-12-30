/** rnx2srnx.c - Convert RINEX files to Succinct RINEX format.
 * Copyright 2021 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * Built three times from this one source file (see CMakeLists.txt):
 *
 *   rnx2srnx        - the real converter.  Writes an actual .srnx file.
 *   rnx2srnx_search - built with -DRNX2SRNX_SEARCH.  A clone that amortizes
 *     RINEX parsing across multiple candidate block-size tuples.  For each
 *     input file and each requested tuple, reports the total encoded byte
 *     count to stdout.  No SRNX bytes are written; only the byte cost of an
 *     encoding under the given tuple is computed.  The DP that picks block
 *     boundaries is parameterized over a runtime tuple of block sizes
 *     (each a positive multiple of 8, up to --max-block) instead of the
 *     rnx2srnx build's fixed spec table.  The transpose step is skipped
 *     entirely: we only need byte counts, not decodable output.
 *     Output: one line per (file, tuple), tab-separated:
 *         <file>\t<tuple>\t<bytes>
 *     where <tuple> is dash-separated, e.g. "8-16-32-64-128".
 *     With --soc2, observation chunks are costed as SOC2 (cross-signal
 *     prediction, SSI references, split-Rice blocks) instead of SOCD.
 *   sbf2srnx        - built with -DRNX2SRNX_ENCODER, which leaves out main()
 *     and what only it uses, and keeps the encoder that rnx2srnx.h declares.
 *
 * rnx2srnx and rnx2srnx_search share the LEB128 helpers, the delta-matrix computation,
 * and the block-choice types; everything else (in particular the DP core,
 * sparse table, and scratch-buffer types) is duplicated under the
 * RNX2SRNX_SEARCH guard below because the two variants need incompatible
 * candidate-list representations (rnx2srnx uses the fixed spec table from
 * rnx_priv.h; rnx2srnx_search uses a runtime tuple bounded by --max-block).
 */

#include "bin/rnx2srnx.h"
#include "bin/tans_plan.h"
#include "rinex/digest.h"
#include "rinex/rinex_load.h"
#include "rinex/rnx_priv.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#elif defined(__AVX2__)
#include <immintrin.h>
#endif
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- Configuration globals (shared) ---- */

/* Digest ids match between builds so the regression check (spec tuple
 * + spec defaults, in rnx2srnx_search) reproduces an unmodified rnx2srnx
 * run's file size. */
static int g_chunk_digest_id = 2;    /* CRC32C */
#if defined(HAVE_BLAKE3)
static int g_file_digest_id  = 5;    /* BLAKE3-256 */
#else
static int g_file_digest_id  = 2;    /* CRC32C */
#endif

/* Upper bound on SLEB128-run length considered by dp_core (--max-sleb-run). */
static int g_max_sleb_run = 16;

/* Which chunks to write observations in.  SOC3 needs SRNX 2.0, so files that
 * have to be version 1.x get SOC2 instead.  rnx2srnx_search does not model
 * SOC3. */
static enum
{
    FORMAT_SOC3, /* and RCLK */
    FORMAT_SOC2, /* --soc2 */
    FORMAT_SOCD  /* --socd */
} g_format =
#if defined(RNX2SRNX_SEARCH)
    FORMAT_SOC2;
#else
    FORMAT_SOC3;
#endif

/* ---- LEB128 length helpers (shared) ---- */

static int uleb128_len(uint64_t val)
{
    int n = 1;
    while (val >= 128) { val >>= 7; n++; }
    return n;
}

static int sleb128_len(int64_t val)
{
    uint64_t uv = ((uint64_t)val << 1) ^ (uint64_t)(val >> 63);
    return uleb128_len(uv);
}

/* SLEB128 byte-length from two's-complement bit-width.
 *
 * For any val with twos_comp_bw(val) == bw, sleb128_len(val) is constant.
 * Derived as ceil(bw / 7), with bw == 0 mapped to 1 (unused sentinel).
 * Covers bw 0..64; bw > 64 is clamped to 255 before use so this never
 * goes out of bounds. */
static const uint8_t sleb128_len_from_bw[65] =
{
    [0]   = 1,
    [1 ... 7]   = 1,
    [8 ... 14]  = 2,
    [15 ... 21] = 3,
    [22 ... 28] = 4,
    [29 ... 35] = 5,
    [36 ... 42] = 6,
    [43 ... 49] = 7,
    [50 ... 56] = 8,
    [57 ... 63] = 9,
    [64]        = 10,
};

/* ---- Zigzag bit-width (shared) ---- */

/** Return minimum bits for two's-complement representation of \a val. */
static uint8_t twos_comp_bw(int64_t val)
{
    uint64_t v = (val >= 0) ? (uint64_t)val : (uint64_t)(~val);
    return v == 0 ? 1 : (uint8_t)(65 - __builtin_clzll(v));
}

/* ---- GCD computation (shared) ---- */

static int64_t gcd(int64_t a, int64_t b)
{
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    while (b) { int64_t t = b; b = a % b; a = t; }
    return a;
}

/* ---- Delta matrix computation (shared) ---- */

/** Compute 8 * count delta values into \a d (caller-owned, 8 * count elements).
 * d[ord * count + i] = ord-th order difference at index i,
 * where order 0 is the raw scaled values (with d[ord][-1] = 0 implied).
 * Differences wrap modulo 2^64, as the decoder's sums do.
 */
static void compute_delta_matrix(int64_t *d, const int64_t *scaled, int count)
{
    int ord, ii;

    for (ii = 0; ii < count; ++ii)
        d[ii] = scaled[ii];

    for (ord = 1; ord <= 7; ++ord)
    {
        const int64_t *prev = d + (ord - 1) * count;
        int64_t *curr = d + ord * count;
        curr[0] = prev[0];
        for (ii = 1; ii < count; ++ii)
            curr[ii] = (int64_t)((uint64_t)prev[ii] - (uint64_t)prev[ii - 1]);
    }
}

/* ---- Block-choice types (shared) ----
 *
 * The greedy "lowest cost-per-value" selector is suboptimal whenever a
 * candidate block size's max_bw exceeds the max_bw of just the leading
 * half — most visibly at m=128 on noisy (e.g. 30 s-decimated) data, where
 * a single high-magnitude delta forces 64 unrelated values to pay the
 * outlier's bit-width.  We replace it with a 1-D dynamic program: each
 * position is a node, each candidate block (plus zero-run and SLEB128
 * fallback) is an edge, and we walk dp[count..0] choosing the edge that
 * minimises total bytes.
 */

enum block_kind
{
    BK_BLOCK,   /**< m × bw transposed bit matrix */
    BK_ZERO,    /**< zero-run (>= 16 zeros) */
    BK_SLEB,    /**< SLEB128 run (1..16 values) */
    BK_RICE     /**< SOC2 split-Rice block; bw holds the Rice parameter */
};

struct block_choice
{
    short kind;     /**< enum block_kind */
    short bw;       /**< BK_BLOCK: 1..32; BK_RICE: Rice parameter 0..31 */
    int   len;      /**< values consumed by this edge */
};

/* ---- Indicator alphabet index (shared) ---- */

/* Returns the alphabet index of ch, or -1 if not in alphabet. */
static int indicator_idx(unsigned char ch)
{
    if (ch == ' ') return 0;
    if (ch >= '0' && ch <= '9') return 1 + (ch - '0');
    return -1;
}

/* ---- SRNX header payload size (shared) ---- */

#define SRNX_PAYLOAD_SIZE 16

/* ---- Epoch span helper (shared) ---- */

/** Returns nonzero if any epoch in \a data has picosecond digits, or is
 * the first after a restart (flag 1), so the output needs an EPO2 chunk
 * (and SRNX 2.0) rather than EPOC.
 */
static int epochs_need_epo2(const struct rinex_data *data)
{
    int ii;

    for (ii = 0; ii < data->epoch_used; ++ii)
    {
        if (data->epoch[ii].has_ps || data->epoch[ii].flag == '1')
            return 1;
    }
    return 0;
}

/** Seconds of minute of \a ep in ticks: picoseconds for EPO2 (if
 * \a epo2), else 1e-7 s for EPOC.
 */
static int64_t epoch_sec_ticks(const struct rinex_epoch *ep, int epo2)
{
    return epo2 ? (int64_t)ep->sec_e7 * 100000 + ep->sec_ps : ep->sec_e7;
}

/** Check if two epochs are in the same span (same interval, in ticks of
 * EPO2 if \a epo2 or else of EPOC, and no minute rollover boundary).
 *
 * Leap seconds, and times that are not valid, start new spans: readers
 * would change some of them, or might not agree, if a step led there.
 */
static int same_span(const struct rinex_epoch *prev,
    const struct rinex_epoch *cur, int64_t interval, int epo2)
{
    int64_t minute = 60 * (epo2 ? RNX_TICKS_PER_SEC_E12 : RNX_TICKS_PER_SEC_E7);
    int64_t prev_sec = epoch_sec_ticks(prev, epo2);
    int64_t expected_sec;

    if (cur->yyyy_mm_dd != prev->yyyy_mm_dd)
        return 0;
    if (epoch_sec_ticks(cur, epo2) >= minute || cur->hh_mm % 100 >= 60
        || cur->hh_mm >= 2400)
        return 0;
    expected_sec = prev_sec + interval;
    if (expected_sec >= minute && prev_sec < minute)
    {
        /* Minute rollover expected. */
        expected_sec -= minute;
        if (cur->hh_mm != prev->hh_mm + 1
            && !(prev->hh_mm % 100 == 59
                 && cur->hh_mm == prev->hh_mm + 41))
            return 0;
        return epoch_sec_ticks(cur, epo2) == expected_sec;
    }
    if (cur->hh_mm != prev->hh_mm)
        return 0;
    return epoch_sec_ticks(cur, epo2) == expected_sec;
}

/** One epoch span of an EPOC or EPO2 chunk. */
struct epoch_span
{
    int64_t interval; /* encoded interval: negative for whole seconds */
    int count;        /* number of epochs in the span */
    uint64_t date;    /* YYYYMMDD */
    uint64_t time;    /* time of day of the first epoch, in ticks */
};

/** Fills \a span with the longest epoch span starting at
 * \a data->epoch[start], in ticks of EPO2 if \a epo2 or else of EPOC.
 */
static void next_epoch_span(const struct rinex_data *data, int start,
    int epo2, struct epoch_span *span)
{
    const struct rinex_epoch *e0 = &data->epoch[start];
    int64_t ticks = epo2 ? RNX_TICKS_PER_SEC_E12 : RNX_TICKS_PER_SEC_E7;
    int64_t interval = 0;
    int len = 1;

    /* Determine interval from first two epochs in this span. */
    if (start + 1 < data->epoch_used)
    {
        const struct rinex_epoch *e1 = &data->epoch[start + 1];
        interval = epoch_sec_ticks(e1, epo2) - epoch_sec_ticks(e0, epo2);
        if (e1->hh_mm != e0->hh_mm)
        {
            int dmin = (e1->hh_mm / 100 - e0->hh_mm / 100) * 60
                     + (e1->hh_mm % 100 - e0->hh_mm % 100);
            interval += (int64_t)dmin * 60 * ticks;
        }
        /* At a day boundary, or going backwards in time (which the
         * encoded interval cannot represent), make a 1-epoch span. */
        if (e1->yyyy_mm_dd != e0->yyyy_mm_dd || interval < 0)
            interval = 0;
    }

    /* Extend the span as far as possible. */
    if (interval != 0)
    {
        while (start + len < data->epoch_used
            && same_span(&data->epoch[start + len - 1],
                &data->epoch[start + len], interval, epo2))
        {
            len++;
        }
    }

    span->interval = (interval != 0 && interval % ticks == 0)
        ? -(interval / ticks) : interval;
    span->count = len;
    span->date = e0->yyyy_mm_dd;
    span->time = (uint64_t)((e0->hh_mm / 100) * 100 + e0->hh_mm % 100)
        * (uint64_t)(100 * ticks) + (uint64_t)epoch_sec_ticks(e0, epo2);
}

#if !defined(RNX2SRNX_ENCODER)
/** Checks whether \a data has flag-1 epochs but spans too long for EPO2.
 * Unless something else needs EPO2, the file can still be written as SRNX
 * 1.x, with those epochs in EVTF (see rinex_settle_restarts()).
 */
static int restarts_need_evtf(const struct rinex_data *data)
{
    int ii;

    for (ii = 0; ii < data->epoch_used; ++ii)
    {
        if (data->epoch[ii].flag == '1')
            return !rnx_epoch_ps_span_ok(data->epoch, (size_t)data->epoch_used);
    }
    return 0;
}

/** Returns nonzero if any epoch in \a data has picosecond digits. */
static int epochs_have_ps(const struct rinex_data *data)
{
    int ii;

    for (ii = 0; ii < data->epoch_used; ++ii)
    {
        if (data->epoch[ii].has_ps)
            return 1;
    }
    return 0;
}
#endif

/** Finds the first flag-1 epoch of \a data from index \a start on.
 * \returns Its index, or data->epoch_used if there are no more.
 */
static int next_restart(const struct rinex_data *data, int start)
{
    while (start < data->epoch_used && data->epoch[start].flag != '1')
        ++start;
    return start;
}

/* ---- SDIR entry (shared) ---- */

struct sdir_entry
{
    char name[4];
    size_t sate_offset;
};

/* ---- Digest flag parser (shared) ---- */

#if !defined(RNX2SRNX_ENCODER)
static int parse_digest_flag(const char *arg, const char *prefix, int *out)
{
    size_t plen = strlen(prefix);
    unsigned char digest[64];
    const char *val;
    char *endp;
    long id;

    if (strncmp(arg, prefix, plen) != 0)
        return 0;
    val = arg + plen;
    id = strtol(val, &endp, 10);
    if (*val == '\0' || *endp != '\0' || id < 0 || id > INT_MAX)
    {
        fprintf(stderr, "Invalid digest id in '%s'\n", arg);
        exit(EXIT_FAILURE);
    }
    if (rnx_digest((int)id, "", 0, digest) < 0)
    {
        fprintf(stderr, "Unsupported digest id %ld\n", id);
        exit(EXIT_FAILURE);
    }
    *out = (int)id;
    return 1;
}
#endif

/* ---- SLEB128-run search (shared) ---- */

/** Best SLEB128-run edge starting at \a ii.
 *
 * Minimises `2 + (psum[ii + L] - psum[ii]) + dp[ii + L]` over lengths
 * L in [1, max_L], storing the best L in \a *out_L: the shortest, if there
 * are several, so that every build writes the same file.  Costs fit in int32
 * (dp < 30 MB; psum delta <= 160 bytes for 16 vals).  Processes 16-wide
 * SIMD chunks updating the running argmin; a scalar tail (starting at
 * chunk_start) handles any remainder. */
static inline int64_t sleb_run_best(const int64_t *dp, const uint32_t *psum,
    int ii, int max_L, int *out_L)
{
    uint32_t pii = psum[ii];
    int64_t sleb_min = INT64_MAX;
    int sleb_min_L = 0;
    int chunk_start = 1, L;
#if defined(__ARM_NEON)
    for (; chunk_start + 15 <= max_L; chunk_start += 16)
    {
        const int64_t *dpv = dp + ii + chunk_start;
        int32x4_t dp0 = vcombine_s32(vmovn_s64(vld1q_s64(dpv+ 0)), vmovn_s64(vld1q_s64(dpv+ 2)));
        int32x4_t dp1 = vcombine_s32(vmovn_s64(vld1q_s64(dpv+ 4)), vmovn_s64(vld1q_s64(dpv+ 6)));
        int32x4_t dp2 = vcombine_s32(vmovn_s64(vld1q_s64(dpv+ 8)), vmovn_s64(vld1q_s64(dpv+10)));
        int32x4_t dp3 = vcombine_s32(vmovn_s64(vld1q_s64(dpv+12)), vmovn_s64(vld1q_s64(dpv+14)));
        uint32x4_t pii_v = vdupq_n_u32(pii);
        const uint32_t *psv = psum + ii + chunk_start;
        int32x4_t d0 = vreinterpretq_s32_u32(vsubq_u32(vld1q_u32(psv+ 0), pii_v));
        int32x4_t d1 = vreinterpretq_s32_u32(vsubq_u32(vld1q_u32(psv+ 4), pii_v));
        int32x4_t d2 = vreinterpretq_s32_u32(vsubq_u32(vld1q_u32(psv+ 8), pii_v));
        int32x4_t d3 = vreinterpretq_s32_u32(vsubq_u32(vld1q_u32(psv+12), pii_v));
        int32x4_t two = vdupq_n_s32(2);
        int32x4_t c0 = vaddq_s32(vaddq_s32(d0, dp0), two);
        int32x4_t c1 = vaddq_s32(vaddq_s32(d1, dp1), two);
        int32x4_t c2 = vaddq_s32(vaddq_s32(d2, dp2), two);
        int32x4_t c3 = vaddq_s32(vaddq_s32(d3, dp3), two);
        /* Find the least cost, then the first length that has it. */
        int32x4_t m4 = vminq_s32(vminq_s32(c0, c1), vminq_s32(c2, c3));
        int32x2_t m2 = vmin_s32(vget_low_s32(m4), vget_high_s32(m4));
        int32_t chunk_min = vget_lane_s32(vpmin_s32(m2, m2), 0);
        if (chunk_min < sleb_min)
        {
            int32x4_t min_v = vdupq_n_s32(chunk_min);
            uint16x8_t e01 = vcombine_u16(vmovn_u32(vceqq_s32(c0, min_v)),
                vmovn_u32(vceqq_s32(c1, min_v)));
            uint16x8_t e23 = vcombine_u16(vmovn_u32(vceqq_s32(c2, min_v)),
                vmovn_u32(vceqq_s32(c3, min_v)));
            uint8x16_t eq = vcombine_u8(vmovn_u16(e01), vmovn_u16(e23));
            /* Narrow to four bits per length. */
            uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(
                vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            sleb_min = chunk_min;
            sleb_min_L = chunk_start + (__builtin_ctzll(mask) >> 2);
        }
    }
#elif defined(__AVX2__)
    for (; chunk_start + 15 <= max_L; chunk_start += 16)
    {
        const int64_t *dpv = dp + ii + chunk_start;
        __m128i n03 = _mm_unpacklo_epi64(
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+ 0)), 0x08),
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+ 2)), 0x08));
        __m128i n47 = _mm_unpacklo_epi64(
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+ 4)), 0x08),
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+ 6)), 0x08));
        __m128i n8b = _mm_unpacklo_epi64(
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+ 8)), 0x08),
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+10)), 0x08));
        __m128i ncf = _mm_unpacklo_epi64(
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+12)), 0x08),
            _mm_shuffle_epi32(_mm_loadu_si128((__m128i*)(dpv+14)), 0x08));
        __m256i dp0 = _mm256_set_m128i(n47, n03);
        __m256i dp1 = _mm256_set_m128i(ncf, n8b);
        __m256i pii_v = _mm256_set1_epi32((int)pii);
        const uint32_t *psv = psum + ii + chunk_start;
        __m256i d0 = _mm256_sub_epi32(_mm256_loadu_si256((__m256i*)(psv+ 0)), pii_v);
        __m256i d1 = _mm256_sub_epi32(_mm256_loadu_si256((__m256i*)(psv+ 8)), pii_v);
        __m256i two = _mm256_set1_epi32(2);
        __m256i c0 = _mm256_add_epi32(_mm256_add_epi32(d0, dp0), two);
        __m256i c1 = _mm256_add_epi32(_mm256_add_epi32(d1, dp1), two);
        /* Find the least cost, then the first length that has it. */
        __m256i m8 = _mm256_min_epi32(c0, c1);
        __m128i m4 = _mm_min_epi32(_mm256_castsi256_si128(m8),
            _mm256_extracti128_si256(m8, 1));
        m4 = _mm_min_epi32(m4, _mm_shuffle_epi32(m4, 0x4E));
        m4 = _mm_min_epi32(m4, _mm_shuffle_epi32(m4, 0xB1));
        int32_t chunk_min = _mm_cvtsi128_si32(m4);
        if (chunk_min < sleb_min)
        {
            __m256i min_v = _mm256_set1_epi32(chunk_min);
            unsigned mask = (unsigned)_mm256_movemask_ps(
                _mm256_castsi256_ps(_mm256_cmpeq_epi32(c0, min_v)));
            mask |= (unsigned)_mm256_movemask_ps(
                _mm256_castsi256_ps(_mm256_cmpeq_epi32(c1, min_v))) << 8;
            sleb_min = chunk_min;
            sleb_min_L = chunk_start + __builtin_ctz(mask);
        }
    }
#endif /* __ARM_NEON || __AVX2__ */
    for (L = chunk_start; L <= max_L; ++L)
    {
        int64_t c = 2 + (int64_t)(psum[ii + L] - pii) + dp[ii + L];
        if (c < sleb_min) { sleb_min = c; sleb_min_L = L; }
    }
    *out_L = sleb_min_L;
    return sleb_min;
}

/* ---- Split-Rice block DP (shared; SOC2) ---- */

/* Quotients above this are capped when summing (fewer for very long
 * sequences, so 32-bit sums cannot overflow).  A 4096-bit quotient costs
 * far more than coding its value any other way, so capping does not
 * change the DP's choices in practice. */
#define RICE_Q_CAP 4095u

/* Zigzag values above this are capped when estimating a block's mean. */
#define RICE_U_CAP ((uint64_t)1 << 40)

/** Scratch arrays for rice_dp(), each with room for at least count + 1
 * entries; rice_q has (RNX_RICE_MAX_R + 1) * (count + 1) entries. */
struct rice_scratch
{
    int64_t  *dp;
    uint32_t *psum;
    uint64_t *usum;
    uint32_t *rice_q;
};

/** SOC2 split-Rice DP: the same shortest-path search as the SOCD DP, but
 * each candidate block of m values (m from \a cand) is a split-Rice block
 * costing 1 + r*m/8 + ceil(sum(q + 1) / 8) bytes for its best Rice
 * parameter r.  Zero-run and SLEB128-run edges are as in SOCD.
 *
 * The best r lies in [0, bitlen(mean u)], searched downward: below the
 * top, a block's bit count is at least 8 + r*m + (sum u >> r), which grows
 * as r shrinks, so the search stops once that bound cannot beat the best
 * block so far.  If \a choices is non-NULL it receives the optimal edge
 * at each position.  Returns the minimal byte count. */
static int64_t rice_dp(const struct rice_scratch *rs, const int64_t *vals,
    int count, const int *cand, int n_cand, struct block_choice *choices)
{
    uint32_t *rice_q = rs->rice_q;
    uint64_t *usum = rs->usum;
    uint32_t *psum = rs->psum;
    int64_t *dp = rs->dp;
    uint64_t u_max = 0;
    uint32_t q_cap;
    int ii, rr, ci, zlen_next, r_max, width, r_start;

    /* The search never exceeds r = bitlen(mean u) <= bitlen(max u), so
     * only those prefix sums are needed.  They are stored position-major:
     * rice_q[ii * width + rr] = sum over the first ii values of q + 1 for
     * Rice parameter rr, so one position's sums share cache lines. */
    for (ii = 0; ii < count; ++ii)
    {
        uint64_t uu = ((uint64_t)vals[ii] << 1) ^ (uint64_t)(vals[ii] >> 63);
        if (uu > u_max)
            u_max = uu;
    }
    if (u_max > RICE_U_CAP)
        u_max = RICE_U_CAP;
    r_max = u_max ? 64 - __builtin_clzll(u_max) : 1;
    if (r_max > RNX_RICE_MAX_R)
        r_max = RNX_RICE_MAX_R;
    width = r_max + 1;
    q_cap = UINT32_MAX / (uint32_t)(count + 1) - 1;
    if (q_cap > RICE_Q_CAP)
        q_cap = RICE_Q_CAP;

    usum[0] = 0;
    psum[0] = 0;
    for (rr = 0; rr < width; ++rr)
        rice_q[rr] = 0;
    for (ii = 0; ii < count; ++ii)
    {
        uint64_t uu = ((uint64_t)vals[ii] << 1) ^ (uint64_t)(vals[ii] >> 63);
        uint8_t bw = twos_comp_bw(vals[ii]);
        const uint32_t *prev = rice_q + (size_t)ii * width;
        uint32_t *next = rice_q + (size_t)(ii + 1) * width;
        usum[ii + 1] = usum[ii] + (uu < RICE_U_CAP ? uu : RICE_U_CAP);
        psum[ii + 1] = psum[ii] + sleb128_len_from_bw[bw > 64 ? 64 : bw];
        for (rr = 0; rr < width; ++rr)
        {
            uint64_t qq = uu >> rr;
            next[rr] = prev[rr] + (qq < q_cap ? (uint32_t)qq : q_cap) + 1;
        }
    }

    dp[count] = 0;
    zlen_next = 0;
    for (ii = count - 1; ii >= 0; --ii)
    {
        int remaining = count - ii, max_L, sleb_L, zlen;
        int64_t best = INT64_MAX, cost;
        struct block_choice best_choice = {BK_SLEB, 0, 1};

        zlen = (vals[ii] == 0) ? zlen_next + 1 : 0;
        zlen_next = zlen;
        if (zlen > 0)
        {
            cost = 1 + uleb128_len((uint64_t)(zlen - 1)) + dp[ii + zlen];
            if (cost < best)
            {
                best = cost;
                best_choice.kind = BK_ZERO;
                best_choice.bw = 0;
                best_choice.len = zlen;
            }
        }

        for (ci = 0, r_start = -1; ci < n_cand; ++ci)
        {
            int m = cand[ci], r_hi, best_r;
            uint64_t usum_m, mean, best_bits, best_block;
            const uint32_t *qa, *qb;

            if (remaining < m)
                break;
            usum_m = usum[ii + m] - usum[ii];
            mean = usum_m / (uint64_t)m;
            r_hi = mean ? 64 - __builtin_clzll(mean) : 1;
            if (r_hi > r_max)
                r_hi = r_max;

            /* A block's bit count, r*m + sum(q + 1), is convex in r, and
             * its byte count is that rounded up, so walk downhill over
             * [0, r_hi] from the previous block size's best r. */
            qa = rice_q + (size_t)ii * width;
            qb = rice_q + (size_t)(ii + m) * width;
            best_r = r_start < 0 ? r_hi : r_start > r_hi ? r_hi : r_start;
            best_bits = (uint64_t)best_r * m + (qb[best_r] - qa[best_r]);
            while (best_r > 0)
            {
                uint64_t bits = (uint64_t)(best_r - 1) * m
                    + (qb[best_r - 1] - qa[best_r - 1]);
                if (bits >= best_bits)
                    break;
                best_bits = bits;
                best_r--;
            }
            if (best_r == (r_start < 0 ? r_hi : r_start > r_hi ? r_hi : r_start))
            {
                while (best_r < r_hi)
                {
                    uint64_t bits = (uint64_t)(best_r + 1) * m
                        + (qb[best_r + 1] - qa[best_r + 1]);
                    if (bits >= best_bits)
                        break;
                    best_bits = bits;
                    best_r++;
                }
            }
            /* Another parameter may tie in bytes; any is equally good. */
            best_block = 1 + (best_bits + 7) / 8;
            r_start = best_r;
            cost = (int64_t)best_block + dp[ii + m];
            if (cost < best)
            {
                best = cost;
                best_choice.kind = BK_RICE;
                best_choice.bw = (short)best_r;
                best_choice.len = m;
            }
        }

        max_L = remaining < g_max_sleb_run ? remaining : g_max_sleb_run;
        cost = sleb_run_best(dp, psum, ii, max_L, &sleb_L);
        if (cost < best)
        {
            best = cost;
            best_choice.kind = BK_SLEB;
            best_choice.bw = 0;
            best_choice.len = sleb_L;
        }

        dp[ii] = best;
        if (choices)
            choices[ii] = best_choice;
    }

    return dp[0];
}

/* ---- SOC2 delta-order search (shared) ---- */

/* How SOC2 coding chooses a delta order (--order-search=).  ORDER_SCAN
 * evaluates orders 0, 1, 2, ... until two consecutive orders fail to
 * improve; ORDER_GUESS starts at the order with the smallest residual
 * bit-length sum and moves to neighbouring orders while that improves. */
enum order_search { ORDER_SCAN, ORDER_GUESS };
static int g_order_search = ORDER_GUESS;

/* With ORDER_GUESS, a neighbouring delta order is tried only if its
 * bit-length estimate is within this fraction of the guess's
 * (--order-margin=<percent>); negative ("off") means always try it. */
static double g_order_margin = 0.05;

/* SOC2 or SOC3 coding with and without a predictor are both coded in full
 * unless one's estimate beats the other's by more than this fraction
 * (--pred-margin=<percent>); negative ("off") means always code both. */
static double g_pred_margin = 0.05;

#if !defined(RNX2SRNX_ENCODER)
/** Parses a --<name>=<percent> margin option into \a *out (as a
 * fraction; "off" is negative); returns 1 if \a arg was that option. */
static int parse_margin(const char *arg, const char *prefix, double *out)
{
    size_t len = strlen(prefix);
    char *end;
    double value;

    if (strncmp(arg, prefix, len))
        return 0;
    if (!strcmp(arg + len, "off"))
    {
        *out = -1;
        return 1;
    }
    value = strtod(arg + len, &end);
    if (end == arg + len || *end != '\0' || value < 0)
    {
        fprintf(stderr, "Invalid %s value '%s' (percent or off)\n", prefix, arg + len);
        exit(EXIT_FAILURE);
    }
    *out = value / 100;
    return 1;
}
#endif

#if !defined(RNX2SRNX_ENCODER)
/** Parses an --order-search= option; returns 1 if \a arg was one. */
static int parse_order_search(const char *arg)
{
    if (strncmp(arg, "--order-search=", 15))
        return 0;
    if (!strcmp(arg + 15, "scan"))
        g_order_search = ORDER_SCAN;
    else if (!strcmp(arg + 15, "guess"))
        g_order_search = ORDER_GUESS;
    else
    {
        fprintf(stderr, "Invalid --order-search value '%s' (scan or guess)\n", arg + 15);
        exit(EXIT_FAILURE);
    }
    return 1;
}
#endif

/** Cheap estimate of the best delta order for the \a count values whose
 * delta matrix (stride \a count) is \a delta_matrix: the order minimizing
 * the sum of the residuals' ZigZag bit lengths plus its initial state.
 * If \a est is not NULL, est[ord] receives each order's estimate in bits
 * (UINT64_MAX for orders that do not apply). */
static int rice_order_guess(const int64_t *delta_matrix, int count, uint64_t *est)
{
    uint64_t best_bits = UINT64_MAX;
    int ord, best = 0;

    if (est)
        for (ord = 0; ord < 8; ++ord)
            est[ord] = UINT64_MAX;
    for (ord = 0; ord <= 7 && ord < count; ++ord)
    {
        const int64_t *vals = delta_matrix + (size_t)ord * count;
        uint64_t bits = 8 * (uint64_t)ord;
        int ii;
        for (ii = 0; ii < count; ++ii)
        {
            uint64_t uu = ((uint64_t)vals[ii] << 1) ^ (uint64_t)(vals[ii] >> 63);
            bits += uu ? 64 - __builtin_clzll(uu) : 0;
        }
        if (est)
            est[ord] = bits;
        if (bits < best_bits)
        {
            best_bits = bits;
            best = ord;
        }
    }
    return best;
}

/** Chooses a delta order for \a count values with delta matrix
 * \a delta_matrix, per g_order_search.  \a eval(ctx, ord) returns the
 * byte cost of coding with delta order \a ord, excluding its initial
 * state.  If \a accept is not NULL, it is called right after each
 * evaluation that becomes the best so far.  Stores the chosen order's
 * cost (excluding initial state) in \a *out_cost and returns the order. */
static int rice_select_order(const int64_t *delta_matrix, int count,
    int64_t (*eval)(void *ctx, int ord), void (*accept)(void *ctx),
    void *ctx, int64_t *out_cost)
{
    int64_t best_total, best_cost;
    int best_order, ord, dir, no_improve;

    if (g_order_search == ORDER_SCAN)
    {
        best_order = 0;
        best_cost = best_total = eval(ctx, 0);
        if (accept)
            accept(ctx);
        no_improve = 0;
        for (ord = 1; ord <= 7 && ord < count; ++ord)
        {
            int64_t cost = eval(ctx, ord);
            if (ord + cost < best_total)
            {
                best_total = ord + cost;
                best_cost = cost;
                best_order = ord;
                no_improve = 0;
                if (accept)
                    accept(ctx);
            }
            else if (++no_improve >= 2)
                break;
        }
    }
    else
    {
        uint64_t est[8];
        int guess = rice_order_guess(delta_matrix, count, est);
        best_order = guess;
        best_cost = eval(ctx, guess);
        best_total = guess + best_cost;
        if (accept)
            accept(ctx);
        for (dir = -1; dir <= 1; dir += 2)
        {
            for (ord = guess + dir; ord >= 0 && ord <= 7 && ord < count; ord += dir)
            {
                int64_t cost;
                if (g_order_margin >= 0
                    && (double)est[ord] > (double)est[guess] * (1 + g_order_margin))
                    break;
                cost = eval(ctx, ord);
                if (ord + cost >= best_total)
                    break;
                best_total = ord + cost;
                best_cost = cost;
                best_order = ord;
                if (accept)
                    accept(ctx);
            }
        }
    }

    *out_cost = best_cost;
    return best_order;
}

/* ---- SOC2 predictor planning (shared) ----
 *
 * Following the SOC2 encoder guidance in Succinct_RINEX.md: each
 * satellite's reference carrier phase (the one present at the most
 * epochs) is coded without prediction; other carrier phases are
 * predicted from it, and pseudoranges and Doppler from the carrier phase
 * on their own band, the reference, or an earlier signal of the same type,
 * whichever is estimated to be smaller.  Whether the planned
 * predictor pays off is decided per signal by comparing coded sizes.
 */

/* Markers in a SOC2 value sequence. */
#define SOC2_ABSENT INT64_MIN        /* no observation at this satellite epoch */
#define SOC2_UNPRED (INT64_MIN + 1)  /* observation in an unpredicted-values block */

/* Finest step that soc3_find_scale() looks for, as the number of steps per
 * unit.  With 1000 or more, a step would be no larger than the 0.001 units
 * of RINEX. */
#define SOC3_MAX_STEPS_PER_UNIT 999

/* Doppler predictor max_span, in seconds (scaled to ticks when used). */
#define SOC2_DOPPLER_MAX_SPAN 300

/* glo_chan[] entry for a GLONASS slot without a known frequency channel. */
#define GLO_CHAN_UNKNOWN 127

struct soc2_pred
{
    int      kind;     /* SRNX_PRED_* */
    int      ref;      /* reference observation index */
    int64_t  num;
    uint64_t den;
    int      stencil;  /* rate: 0 backward, 1 central, 2 forward */
    uint64_t max_span; /* rate: in ticks, 0 = unlimited */
    int64_t  ticks;    /* rate: ticks per second (not written) */
    int      clock;    /* clock kinds: receiver clock column */
    int64_t  clock_num;
    uint64_t clock_den;
    const int64_t *clock_vals; /* clock kinds: the column's values at the
                        * satellite's epochs (not written) */
};

/* The plan for one signal of a satellite. */
struct soc2_plan
{
    struct soc2_pred pred; /* predictor to try; kind 0 if none applies */
    int64_t freq;          /* carrier frequency in Hz, or 0 if unknown */
    int phase;             /* satellite's reference carrier phase, or -1 */
    int s_ref;             /* same-band S observation for SSIs, or -1 */
    struct rnx_rational scale; /* a fraction only for SOC3 */
};

/** Carrier frequency in Hz of band \a band of system \a sys, or 0 if
 * unknown.  \a glo_chan is the GLONASS FDMA frequency channel. */
static int64_t soc2_freq_hz(char sys, char band, int glo_chan)
{
    switch (sys)
    {
    case 'G': case 'J': case 'S': case 'I':
        if (band == '1') return 1575420000;
        if (band == '2' && (sys == 'G' || sys == 'J')) return 1227600000;
        if (band == '5') return 1176450000;
        if (band == '6' && sys == 'J') return 1278750000;
        if (band == '9' && sys == 'I') return 2492028000;
        return 0;
    case 'E':
        switch (band)
        {
        case '1': return 1575420000;
        case '5': return 1176450000;
        case '6': return 1278750000;
        case '7': return 1207140000;
        case '8': return 1191795000;
        }
        return 0;
    case 'C':
        switch (band)
        {
        case '1': return 1575420000;
        case '2': return 1561098000;
        case '5': return 1176450000;
        case '6': return 1268520000;
        case '7': return 1207140000;
        case '8': return 1191795000;
        }
        return 0;
    case 'R':
        switch (band)
        {
        case '1': return 1602000000 + (int64_t)glo_chan * 562500;
        case '2': return 1246000000 + (int64_t)glo_chan * 437500;
        case '3': return 1202025000;
        case '4': return 1600995000;
        case '6': return 1248060000;
        }
        return 0;
    }
    return 0;
}

/** Byte count of a ULEB128-length-prefixed RLE of \a sym[] over an
 * alphabet of \a n_sym symbols, omitting trailing runs of symbol 0
 * (space), as SOCD and SOC2 indicator RLEs do. */
static size_t rle_symbols_bytes(const unsigned char *sym, int count, int n_sym)
{
    size_t rle_used = 0;
    int ii = 0;

    while (count > 0 && sym[count - 1] == 0)
        count--;
    while (ii < count)
    {
        int run_start = ii;
        while (ii < count && sym[ii] == sym[run_start])
            ii++;
        rle_used += (size_t)uleb128_len((uint64_t)(ii - run_start - 1) * n_sym
            + sym[run_start]);
    }
    return (size_t)uleb128_len((uint64_t)rle_used) + rle_used;
}

/** Fill \a sym[] with the SOC2 SSI symbols of \a ssi[]: the indicator's
 * alphabet index, or 11 where it equals the SSI predicted from
 * \a svals[] (NULL for no SSI reference).  Returns the index of the first
 * SSI outside the alphabet (mapped to symbol 0), or -1 if none. */
static int soc2_ssi_symbols(unsigned char *sym, const char *ssi,
    const int64_t *svals, int count)
{
    int kk, bad = -1;
    for (kk = 0; kk < count; ++kk)
    {
        int idx = indicator_idx((unsigned char)ssi[kk]);
        if (idx < 0)
        {
            if (bad < 0)
                bad = kk;
            idx = 0;
        }
        if (svals && svals[kk] != INT64_MIN
            && ssi[kk] == rnx_ssi_from_strength(svals[kk]))
            idx = 11;
        sym[kk] = (unsigned char)idx;
    }
    return bad;
}

/** Bytes of the predictor fields (the kind itself is in the mode value). */
static size_t soc2_pred_bytes(const struct soc2_pred *pr)
{
    size_t nn = 0;
    if (pr->kind == SRNX_PRED_NONE)
        return nn;
    if (pr->kind != SRNX_PRED_CLOCK)
    {
        nn += (size_t)uleb128_len((uint64_t)pr->ref);
        nn += (size_t)sleb128_len(pr->num);
        nn += (size_t)uleb128_len(pr->den);
    }
    if (pr->kind == SRNX_PRED_RATE || pr->kind == SRNX_PRED_RATE_CLOCK)
    {
        nn += (size_t)uleb128_len((uint64_t)pr->stencil);
        nn += (size_t)uleb128_len(pr->max_span);
    }
    if (pr->kind >= SRNX_PRED_CLOCK)
    {
        nn += (size_t)uleb128_len((uint64_t)pr->clock);
        nn += (size_t)sleb128_len(pr->clock_num);
        nn += (size_t)uleb128_len(pr->clock_den);
    }
    return nn;
}

/** Set \a pr's multiplier to num / den in lowest terms. */
static void soc2_set_ratio(struct soc2_pred *pr, int64_t num, int64_t den)
{
    int64_t div = gcd(num, den);
    if (div > 1)
    {
        num /= div;
        den /= div;
    }
    pr->num = num;
    pr->den = (uint64_t)den;
}

/** Parse GLONASS SLOT / FRQ # records from the RINEX header \a hdr into
 * \a glo_chan[slot], leaving GLO_CHAN_UNKNOWN for unlisted slots. */
static void soc2_parse_glo_chan(const char *hdr, int len, signed char glo_chan[100])
{
    const char *end = hdr + len;
    const char *line;

    memset(glo_chan, GLO_CHAN_UNKNOWN, 100);
    for (line = hdr; line < end; )
    {
        const char *eol = memchr(line, '\n', (size_t)(end - line));
        size_t line_len = eol ? (size_t)(eol - line) : (size_t)(end - line);
        if (line_len >= 80 && !memcmp(line + 60, "GLONASS SLOT / FRQ #", 20))
        {
            int ii;
            for (ii = 0; ii + 3 <= 60; ++ii)
            {
                if (line[ii] == 'R' && isdigit((unsigned char)line[ii + 1])
                    && isdigit((unsigned char)line[ii + 2]))
                {
                    char field[8];
                    int slot = (line[ii + 1] - '0') * 10 + (line[ii + 2] - '0');
                    long chan;
                    char *endp;
                    memcpy(field, line + ii + 3, 4);
                    field[4] = '\0';
                    chan = strtol(field, &endp, 10);
                    if (endp != field && chan >= -7 && chan <= 13)
                        glo_chan[slot] = (signed char)chan;
                    ii += 6;
                }
            }
        }
        line += line_len + 1;
    }
}

/** Estimate a GLONASS FDMA channel as the one making the band-1
 * code-minus-carrier sequence smoothest (least total |second difference|). */
static int soc2_estimate_glo_chan(const int64_t *code, const int64_t *phase,
    int count)
{
    int best_chan = 0, chan, kk;
    double best_sum = -1;

    for (chan = -7; chan <= 6; ++chan)
    {
        int64_t freq = soc2_freq_hz('R', '1', chan);
        int64_t prev1 = INT64_MIN, prev2 = INT64_MIN;
        double sum = 0;
        for (kk = 0; kk < count; ++kk)
        {
            int64_t cmc;
            if (code[kk] == INT64_MIN || phase[kk] == INT64_MIN)
            {
                prev1 = prev2 = INT64_MIN;
                continue;
            }
            cmc = code[kk] - rnx_rdiv128((__int128)phase[kk] * 299792458, freq);
            if (prev1 != INT64_MIN && prev2 != INT64_MIN)
            {
                int64_t d2 = cmc - 2 * prev1 + prev2;
                sum += (double)(d2 < 0 ? -d2 : d2);
            }
            prev2 = prev1;
            prev1 = cmc;
        }
        if (best_sum < 0 || sum < best_sum)
        {
            best_sum = sum;
            best_chan = chan;
        }
    }
    return best_chan;
}

/** Index of the observation of type \a type on the band of \a code,
 * preferring the same tracking attribute, else the most-present one;
 * never observation \a skip (a signal cannot reference itself); -1 if
 * none. */
static int soc2_same_band(const struct rinex_system_data *p_sys,
    const struct rinex_satellite_data *sv, const int *present, char type,
    const char *code, int skip)
{
    int jj, best = -1;
    for (jj = 0; jj < p_sys->n_obs; ++jj)
    {
        const char *oc = p_sys->obs[jj];
        if (jj == skip || oc[0] != type || oc[1] != code[1] || !present[jj])
        {
            continue;
        }
        if (oc[2] == code[2])
            return jj;
        if (best < 0 || present[jj] > present[best])
            best = jj;
    }
    return best;
}

/** Fill \a seq[] for observations \a obs[] (\a count satellite epochs) at
 * \a scale under predictor \a pr, with reference values \a ref_vals and
 * satellite epoch times \a t7: each entry is the scaled residual
 * x / scale - q, or SOC2_ABSENT, or SOC2_UNPRED.  With kind 0, residuals
 * are just x / scale.  Returns the number of residuals, which are modulo
 * 2^64, so one may (very rarely) look like a marker. */
static int soc2_build_seq(int64_t *seq, const int64_t *obs, int count,
    int64_t scale, const struct soc2_pred *pr, const int64_t *ref_vals,
    const int64_t *t7)
{
    struct rnx_predictor calc, clock_calc;
    int kk, coded = 0;

    if (pr->kind != SRNX_PRED_NONE && pr->kind != SRNX_PRED_CLOCK)
        rnx_predictor_init(&calc, pr->num, pr->den, pr->ticks, scale);
    if (pr->kind >= SRNX_PRED_CLOCK)
        rnx_predictor_init(&clock_calc, pr->clock_num, pr->clock_den, 0, scale);
    for (kk = 0; kk < count; ++kk)
    {
        int64_t pp = 0;
        int avail = 0;

        if (obs[kk] == INT64_MIN)
        {
            seq[kk] = SOC2_ABSENT;
            continue;
        }
        if (pr->kind == SRNX_PRED_VALUE && ref_vals[kk] != INT64_MIN)
        {
            pp = rnx_predict_value(&calc, ref_vals[kk]);
            avail = 1;
        }
        else if (pr->kind == SRNX_PRED_CLOCK)
        {
            pp = rnx_predict_value(&clock_calc, pr->clock_vals[kk]);
            avail = 1;
        }
        else if (pr->kind == SRNX_PRED_RATE || pr->kind == SRNX_PRED_RATE_CLOCK)
        {
            int aa = pr->stencil == 2 ? kk : kk - 1;
            int bb = pr->stencil == 0 ? kk : kk + 1;
            if (aa >= 0 && bb < count && ref_vals[aa] != INT64_MIN
                && ref_vals[bb] != INT64_MIN)
            {
                int64_t dt = t7[bb] - t7[aa];
                if (dt > 0 && (pr->max_span == 0 || (uint64_t)dt <= pr->max_span))
                {
                    avail = rnx_predict_rate(&calc, ref_vals[aa],
                        ref_vals[bb], dt, &pp);
                    if (pr->kind == SRNX_PRED_RATE_CLOCK)
                    {
                        pp = (int64_t)((uint64_t)pp + (uint64_t)
                            rnx_predict_value(&clock_calc, pr->clock_vals[kk]));
                    }
                }
            }
        }

        if (pr->kind == SRNX_PRED_NONE)
        {
            seq[kk] = obs[kk] / scale;
            coded++;
        }
        else if (avail)
        {
            seq[kk] = (int64_t)((uint64_t)(obs[kk] / scale) - (uint64_t)pp);
            coded++;
        }
        else
            seq[kk] = SOC2_UNPRED;
    }
    return coded;
}

/** Bytes of the absent-value (0xFD) and unpredicted-value (0xFC) blocks
 * that \a seq[] needs. */
static size_t soc2_marker_bytes(const int64_t *seq, const int64_t *obs,
    int count, int64_t scale)
{
    size_t bytes = 0;
    int kk, run;

    for (kk = 0; kk < count; kk += run)
    {
        int64_t marker = seq[kk];
        run = 1;
        if (marker != SOC2_ABSENT && marker != SOC2_UNPRED)
            continue;
        while (kk + run < count && seq[kk + run] == marker)
            run++;
        bytes += 1 + (size_t)uleb128_len((uint64_t)(run - 1));
        if (marker == SOC2_UNPRED)
        {
            int jj;
            for (jj = kk; jj < kk + run; ++jj)
                bytes += (size_t)sleb128_len(obs[jj] / scale);
        }
    }
    return bytes;
}

/* Shortest sequence worth a filter. */
#define SOC3_FILTER_MIN_COUNT 32

/* Values that count alike when fitting a filter. */
#define SOC3_FILTER_PART 56

/** A way to code values in SOC3: a delta order, and perhaps a filter. */
struct soc3_form
{
    int order, filtered;
    struct rnx_filter filter; /* if filtered */
    uint64_t bits;            /* estimated size, in 256ths of a bit */
};

/* Most forms that soc3_find_forms() finds. */
#define SOC3_MAX_FORMS 16

/** Determinant of the matrix with rows \a aa, \a bb and \a cc. */
static __int128 det3(const int64_t aa[3], const int64_t bb[3], const int64_t cc[3])
{
    return aa[0] * ((__int128)bb[1] * cc[2] - (__int128)bb[2] * cc[1])
        - aa[1] * ((__int128)bb[0] * cc[2] - (__int128)bb[2] * cc[0])
        + aa[2] * ((__int128)bb[0] * cc[1] - (__int128)bb[1] * cc[0]);
}

/** Fits \a filter to the \a count values of \a vals[] by least squares.  A
 * value's size in bits depends on the ratio of its error to the usual one
 * near it, so parts with less noise count for more.
 * This uses only integers so that every build writes the same file.
 * Returns zero if there is no useful filter. */
static int soc3_fit_filter(struct rnx_filter *filter, const int64_t *vals, int count)
{
    /* Sums of products of each value and the three before it. */
    __int128 total[4][4] = { { 0 } }, top = 0, det;
    int64_t past[4] = { 0 }, row[3][3], rhs[3], limit;
    int hist[65] = { 0 }, ii, jj, kk, below, shift;

    memset(filter, 0, sizeof *filter);

    /* Ignore values that are much larger than nine tenths of them, such as
     * those from cycle slips. */
    for (ii = 0; ii < count; ++ii)
    {
        uint64_t mag = vals[ii] < 0 ? -(uint64_t)vals[ii] : (uint64_t)vals[ii];
        hist[mag ? 64 - __builtin_clzll(mag) : 0]++;
    }
    for (ii = 0, below = hist[0]; (int64_t)below * 10 < (int64_t)count * 9; )
        below += hist[++ii];
    if (ii == 0 || ii + 2 > RNX_FILTER_MAX_BITS)
        return 0;
    filter->bits = ii + 2;
    limit = (int64_t)1 << filter->bits;

    for (ii = 0; ii < count; )
    {
        __int128 sums[4][4] = { { 0 } };
        int end = count - ii < SOC3_FILTER_PART ? count : ii + SOC3_FILTER_PART;
        int len = end - ii;

        for (; ii < end; ++ii)
        {
            past[3] = past[2];
            past[2] = past[1];
            past[1] = past[0];
            past[0] = vals[ii] < limit && vals[ii] > -limit ? vals[ii] : 0;
            for (jj = 0; jj < 4; ++jj)
                for (kk = jj; kk < 4; ++kk)
                    sums[jj][kk] += (__int128)past[jj] * past[kk];
        }
        /* Weight this by about the inverse of its mean square, in units of
         * 2^-20.  (Products have at most 86 bits, so this cannot overflow.) */
        for (jj = 0; jj < 4; ++jj)
            for (kk = jj; kk < 4; ++kk)
                total[jj][kk] += sums[jj][kk] * (len << 20) / (sums[0][0] + len / 10 + 1);
    }

    /* Scale these so that det3() cannot overflow, and add a tiny ridge. */
    for (ii = 1; ii < 4; ++ii)
        if (total[ii][ii] > top)
            top = total[ii][ii];
    for (shift = 0; top >> shift >= (__int128)1 << 36; )
        shift++;
    for (ii = 0; ii < 3; ++ii)
    {
        rhs[ii] = (int64_t)(total[0][ii + 1] >> shift);
        for (jj = 0; jj < 3; ++jj)
            row[ii][jj] = (int64_t)((ii < jj ? total[ii + 1][jj + 1]
                : total[jj + 1][ii + 1]) >> shift);
        row[ii][ii] += (int64_t)(top >> shift >> 20) + 1;
        if (llabs(rhs[ii]) > (int64_t)1 << 38)
            return 0;
    }

    /* Solve the normal equations by Cramer's rule. */
    det = det3(row[0], row[1], row[2]);
    if (det <= 0)
        return 0;
    for (ii = 0; ii < 3; ++ii)
    {
        /* The matrix is symmetric, so its rows serve as its columns. */
        __int128 num = 64 * det3(ii == 0 ? rhs : row[0], ii == 1 ? rhs : row[1],
            ii == 2 ? rhs : row[2]);
        __int128 mag = ((num < 0 ? -num : num) + det / 2) / det;
        if (mag > RNX_FILTER_MAX_WEIGHT)
            return 0;
        filter->weight[ii] = num < 0 ? -(int64_t)mag : (int64_t)mag;
    }
    return filter->weight[0] || filter->weight[1] || filter->weight[2];
}

/** Bytes of the fields of \a filter. */
static int soc3_filter_bytes(const struct rnx_filter *filter)
{
    return sleb128_len(filter->weight[0]) + sleb128_len(filter->weight[1])
        + sleb128_len(filter->weight[2]) + uleb128_len((uint64_t)filter->bits);
}

/** Fills \a out[] with what \a form leaves to code of the \a count values
 * whose delta matrix is \a delta_matrix. */
static void soc3_apply_form(int64_t *out, const struct soc3_form *form,
    const int64_t *delta_matrix, int count)
{
    const int64_t *vals = delta_matrix + (size_t)form->order * count;
    struct rnx_filter filter = form->filter;
    int ii;

    if (!form->filtered)
    {
        memcpy(out, vals, (size_t)count * sizeof *out);
        return;
    }
    for (ii = 0; ii < count; ++ii)
    {
        out[ii] = (int64_t)((uint64_t)vals[ii]
            - (uint64_t)rnx_filter_predict(&filter));
        rnx_filter_update(&filter, vals[ii]);
    }
}

/** Finds likely forms for the \a count (at least 1) values whose delta
 * matrix is \a delta_matrix: each useful delta order, without and with a
 * filter, by increasing estimated size.  \a work[] is a scratch array with
 * \a count entries.  Returns the number of forms. */
static int soc3_find_forms(struct soc3_form forms[SOC3_MAX_FORMS],
    const int64_t *delta_matrix, int count, int64_t *work)
{
    uint64_t least = UINT64_MAX;
    int n_forms = 0, best = 0, ord, ii;

    for (ord = 0; ord <= 7 && ord < count && ord <= best + 2; ++ord)
    {
        struct soc3_form *form = &forms[n_forms++];
        memset(form, 0, sizeof *form);
        form->order = ord;
        form->bits = tans_estimate(delta_matrix + (size_t)ord * count, count);
        if (form->bits < forms[best].bits)
            best = ord;
    }

    /* The best order with a filter is often lower than without. */
    for (ord = best; ord >= 0 && count >= SOC3_FILTER_MIN_COUNT; --ord)
    {
        struct soc3_form *form = &forms[n_forms];
        form->order = ord;
        form->filtered = 1;
        if (!soc3_fit_filter(&form->filter, delta_matrix + (size_t)ord * count, count))
            break;
        soc3_apply_form(work, form, delta_matrix, count);
        form->bits = tans_estimate(work, count)
            + 8 * 256 * (uint64_t)soc3_filter_bytes(&form->filter);
        n_forms++;
        if (form->bits >= least)
            break;
        least = form->bits;
    }

    for (ii = 1; ii < n_forms; ++ii)
    {
        struct soc3_form form = forms[ii];
        int jj;
        for (jj = ii; jj > 0 && form.bits < forms[jj - 1].bits; --jj)
            forms[jj] = forms[jj - 1];
        forms[jj] = form;
    }
    return n_forms;
}

/** Cheap estimate, in bytes, of packed data for \a seq[]: the residuals at
 * the best delta order (and for SOC3, perhaps with a filter), plus absent and
 * unpredicted values.
 * \a coded, \a delta_matrix and \a work are scratch arrays with room for
 * \a count, 8 * \a count and \a count entries; \a work is only for SOC3. */
static double soc2_estimate(int64_t *coded, int64_t *delta_matrix, int64_t *work,
    const int64_t *seq, const int64_t *obs, int count, int64_t scale)
{
    double markers = (double)soc2_marker_bytes(seq, obs, count, scale);
    uint64_t est[8];
    int ii, n_coded = 0;

    for (ii = 0; ii < count; ++ii)
        if (seq[ii] > SOC2_UNPRED)
            coded[n_coded++] = seq[ii];
    if (n_coded == 0)
        return markers;
    compute_delta_matrix(delta_matrix, coded, n_coded);
    if (g_format == FORMAT_SOC3)
    {
        struct soc3_form forms[SOC3_MAX_FORMS];
        soc3_find_forms(forms, delta_matrix, n_coded, work);
        return (double)forms[0].bits / 2048 + markers;
    }
    ii = rice_order_guess(delta_matrix, n_coded, est);
    return est[ii] / 8.0 + markers;
}

/** The scale for SOC2 coding of \a obs[]: the greatest common divisor of
 * the present values, or 1 if that is zero or implausibly large. */
static int64_t soc2_scale(const int64_t *obs, int count)
{
    int64_t scale = 0;
    int ii;

    for (ii = 0; ii < count; ++ii)
        if (obs[ii] != INT64_MIN)
            scale = gcd(scale, obs[ii]);
    return scale <= 0 || scale > 1000000 ? 1 : scale;
}

/** Finds the SOC3 scale \a *rs for the \a count observations in \a obs[].
 *
 * That is usually their greatest common divisor.  Some receivers measure
 * C/N0 in steps of 1/16 or 1/32 dB, pseudoranges in steps of 1/128 or 1/256
 * m, or Doppler in steps of 1/256 Hz, for example, which RINEX rounds to
 * three decimals, leaving no common divisor.  In that case, this looks for
 * the coarsest step of 1/n units, not a multiple of 0.001 units, that gives
 * every value exactly.  Most values are not a multiple of any one wrong
 * step, so each is rejected quickly. */
static void soc3_find_scale(const int64_t *obs, int count, struct rnx_rational *rs)
{
    int64_t common = 0, last;
    int per_unit, even, kk, present = 0;

    rs->num = soc2_scale(obs, count);
    rs->den = 1;
    rs->even = 0;
    for (kk = 0; kk < count; ++kk)
    {
        if (obs[kk] != INT64_MIN)
        {
            present++;
            if (common != 1)
                common = gcd(common, obs[kk]);
        }
    }
    if (common != 1)
        return;

    for (per_unit = 3; per_unit <= SOC3_MAX_STEPS_PER_UNIT; ++per_unit)
    {
        int64_t div = gcd(1000, per_unit);
        struct rnx_rational cand = { 1000 / div, per_unit / div, 0 };

        if (cand.den == 1)
            continue; /* an integer scale is enough */
        /* The tie rule matters only if there can be ties. */
        for (even = 0; even <= !(cand.den & 1); ++even)
        {
            cand.even = even;
            for (kk = 0, last = INT64_MIN; kk < count; ++kk)
            {
                if (obs[kk] == INT64_MIN || obs[kk] == last)
                    continue;
                last = obs[kk];
                if (rnx_rational_value(&cand,
                    rnx_rdiv128((__int128)last * cand.den, cand.num)) != last)
                    break;
            }
            if (kk == count)
            {
                /* A few values may have such a step by chance.  Use it only
                 * if it saves more than its fields take; log2(x) is at least
                 * its integer part, and more than 1 - 1/x. */
                int64_t milli_bits = 1000 - per_unit;
                int whole = 63 - __builtin_clzll(1000 / (unsigned)per_unit);
                if (milli_bits < 1000 * whole)
                    milli_bits = 1000 * whole;
                if (milli_bits * present > 8000 * (int64_t)(uleb128_len((uint64_t)cand.num)
                    + uleb128_len((uint64_t)cand.den << 1 | (unsigned)even)))
                    *rs = cand;
                return;
            }
        }
    }
}

/** Sets \a *out to \a pred with predictions in units of \a scale, so that
 * dividing by the scale is not a separate step with its own rounding.
 * Returns zero if its numbers would be too large. */
static int soc3_scale_pred(struct soc2_pred *out, const struct soc2_pred *pred,
    const struct rnx_rational *scale)
{
    *out = *pred;
    return !__builtin_mul_overflow(pred->num, scale->den, &out->num)
        && !__builtin_mul_overflow(pred->den, scale->num, &out->den)
        && !__builtin_mul_overflow(pred->clock_num, scale->den, &out->clock_num)
        && !__builtin_mul_overflow(pred->clock_den, scale->num, &out->clock_den);
}

/** Fills \a steps[] with \a obs[] in units of \a scale. */
static void soc3_steps(int64_t *steps, const int64_t *obs, int count,
    const struct rnx_rational *scale)
{
    int kk;

    for (kk = 0; kk < count; ++kk)
        steps[kk] = obs[kk] == INT64_MIN ? INT64_MIN
            : rnx_rdiv128((__int128)obs[kk] * scale->den, scale->num);
}

/** Estimated bytes for observation \a jj of \a sv at \a scale with predictor
 * \a pred, including the predictor's fields.  \a work is a scratch array
 * with room for 12 * sv->obs_used entries. */
static double soc2_signal_bytes(int64_t *work, const struct rinex_data *data,
    const struct rinex_satellite_data *sv, int jj,
    const struct rnx_rational *scale, const struct soc2_pred *pred,
    const int64_t *t7)
{
    const int64_t *obs = data->obs + sv->start[jj], *ref_vals = NULL;
    int count = sv->obs_used;
    int64_t *seq = work, *coded = seq + count, *steps = coded + count;
    int64_t whole = scale->num;
    struct soc2_pred calc = *pred;

    if (scale->den != 1)
    {
        if (!soc3_scale_pred(&calc, pred, scale))
            return HUGE_VAL;
        soc3_steps(steps, obs, count, scale);
        obs = steps;
        whole = 1;
    }
    if (pred->kind != SRNX_PRED_NONE && pred->kind != SRNX_PRED_CLOCK)
        ref_vals = data->obs + sv->start[pred->ref];
    soc2_build_seq(seq, obs, count, whole, &calc, ref_vals, t7);
    return soc2_estimate(coded, steps + count, steps + 9 * (size_t)count, seq, obs,
        count, whole)
        + soc2_pred_bytes(pred);
}

/** Nonzero if codes \a aa and \a bb are both Doppler, both pseudoranges, or
 * both signal strengths that may come from semi-codeless (Z) tracking of GPS
 * P(Y), which are S1W and S2W, or S1 and S2 in RINEX 2.  Such tracking
 * combines L1 and L2, so receivers report equal or similar strengths for the
 * two; other signals' strengths are not close enough for prediction to be
 * worth its cost. */
static int soc2_same_type(const char *aa, const char *bb)
{
    if (aa[0] == 'D')
        return bb[0] == 'D';
    if (aa[0] == 'S')
        return bb[0] == 'S' && aa[2] == bb[2]
            && (aa[2] == 'W' || ((aa[2] == '\0' || aa[2] == ' ')
                && (aa[1] == '1' || aa[1] == '2') && (bb[1] == '1' || bb[1] == '2')));
    return (aa[0] == 'C' || aa[0] == 'P') && (bb[0] == 'C' || bb[0] == 'P');
}

/** Sets \a pred to predict a pseudorange or Doppler, as \a type says, on a
 * carrier of \a freq Hz, from carrier phase \a phase, whose carrier has
 * \a f_phase Hz.  \a ticks is the number of time units in a second. */
static void soc2_from_phase(struct soc2_pred *pred, char type, int64_t freq,
    int phase, int64_t f_phase, int64_t ticks)
{
    memset(pred, 0, sizeof *pred);
    pred->ref = phase;
    pred->ticks = ticks;
    if (type == 'D')
    {
        pred->kind = SRNX_PRED_RATE;
        pred->stencil = 1;
        pred->max_span = (uint64_t)(SOC2_DOPPLER_MAX_SPAN * ticks);
        soc2_set_ratio(pred, -freq, f_phase);
    }
    else
    {
        pred->kind = SRNX_PRED_VALUE;
        soc2_set_ratio(pred, 299792458, f_phase);
    }
}

/** Reconsiders the predictors in \a plans[] for the signals of \a sv that are
 * of the same type as signal \a first, which is the first of them: each may
 * instead be predicted from the satellite's reference carrier phase \a ref
 * (if not negative), or from an earlier signal of the same type (see
 * soc2_same_type()), if soc2_signal_bytes() says that is smaller.
 * Pseudoranges from one satellite share noise, and Doppler shares even more,
 * that a carrier phase does not predict.
 *
 * A signal's own planned predictor may be a carrier phase that is itself
 * predicted from the reference.  Such a signal cannot be a reference, because
 * prediction chains have at most two steps, so if \a hub is not negative,
 * that signal is predicted from \a ref even if that makes it larger.
 *
 * A reference always precedes its user in the order of observation codes,
 * and is itself unpredicted or predicted from an unpredicted signal.  (The
 * encoder may still drop a planned predictor, which only shortens chains.)
 * A signal strength's reference is always unpredicted, because older
 * versions of the reader reject SSI references predicted in two steps.
 * Returns the estimated bytes for all of these signals. */
static double soc2_plan_group(int64_t *work, const struct rinex_data *data,
    const struct rinex_satellite_data *sv,
    const struct rinex_system_data *p_sys, int64_t ticks, const int64_t *t7,
    int first, int ref, int hub, struct soc2_plan *plans)
{
    const char type = p_sys->obs[first][0];
    double total = 0;
    int jj, kk;

    for (jj = first; jj < p_sys->n_obs; ++jj)
    {
        const char *code = p_sys->obs[jj];
        struct soc2_plan *plan = &plans[jj];
        struct soc2_pred pred;
        double best, est;

        if (sv->start[jj] < 0
            || (jj != first && !soc2_same_type(code, p_sys->obs[first])))
            continue;

        if (type != 'S' && ref >= 0 && plan->freq
            && (plan->pred.kind == SRNX_PRED_NONE || plan->pred.ref != ref))
        {
            soc2_from_phase(&pred, type, plan->freq, ref, plans[ref].freq,
                ticks);
            best = soc2_signal_bytes(work, data, sv, jj, &plan->scale, &pred, t7);
            est = jj == hub ? HUGE_VAL : soc2_signal_bytes(work, data, sv, jj,
                &plan->scale, &plan->pred, t7);
            if (best < est)
                plan->pred = pred;
            else
                best = est;
        }
        else
            best = soc2_signal_bytes(work, data, sv, jj, &plan->scale,
                &plan->pred, t7);

        for (kk = first; kk < jj; ++kk)
        {
            const struct soc2_pred *kk_pred = &plans[kk].pred;

            if (sv->start[kk] < 0 || !soc2_same_type(code, p_sys->obs[kk]))
                continue;
            if (kk_pred->kind != SRNX_PRED_NONE
                && (type == 'S' || plans[kk_pred->ref].pred.kind != SRNX_PRED_NONE))
                continue;
            memset(&pred, 0, sizeof pred);
            pred.kind = SRNX_PRED_VALUE;
            pred.ref = kk;
            pred.num = 1;
            pred.den = 1;
            if (type == 'D')
            {
                if (!plan->freq || !plans[kk].freq)
                    continue;
                soc2_set_ratio(&pred, plan->freq, plans[kk].freq);
            }
            est = soc2_signal_bytes(work, data, sv, jj, &plan->scale, &pred, t7);
            if (est < best)
            {
                best = est;
                plan->pred = pred;
            }
        }
        total += best;
    }
    return total;
}

/** Reconsiders the predictors in \a plans[] for the pseudoranges, Doppler
 * and signal strengths of \a sv, with soc2_plan_group().  \a present[] has the
 * number of values of each signal, and \a ref is the reference carrier phase
 * or -1.
 * Returns 0, or -1 if out of memory. */
static int soc2_plan_same_type(const struct rinex_data *data,
    const struct rinex_satellite_data *sv,
    const struct rinex_system_data *p_sys, int64_t ticks, const int64_t *t7,
    const int *present, int ref, struct soc2_plan *plans)
{
    const size_t n_obs = (size_t)p_sys->n_obs;
    int64_t *work;
    struct soc2_plan *trial;
    int first, jj, kk;

    work = malloc(12 * (size_t)sv->obs_used * sizeof *work);
    trial = malloc(n_obs * sizeof *trial);
    if (!work || !trial)
    {
        free(work);
        free(trial);
        return -1;
    }

    for (first = 0; first < p_sys->n_obs; ++first)
    {
        const char *code = p_sys->obs[first];
        int hub = first, n_group = 0;
        double plain;

        /* Is this the first signal of its type? */
        if (sv->start[first] < 0 || !soc2_same_type(code, code))
            continue;
        for (kk = 0; kk < first; ++kk)
            if (sv->start[kk] >= 0 && soc2_same_type(code, p_sys->obs[kk]))
                break;
        if (kk < first)
            continue;

        /* The hub is the signal with the most values. */
        for (jj = first; jj < p_sys->n_obs; ++jj)
        {
            if (sv->start[jj] < 0 || !soc2_same_type(code, p_sys->obs[jj]))
                continue;
            n_group++;
            if (present[jj] > present[hub])
                hub = jj;
        }

        memcpy(trial, plans, n_obs * sizeof *trial);
        plain = soc2_plan_group(work, data, sv, p_sys, ticks, t7, first,
            ref, -1, plans);
        /* The hub matters only if it was going to be the end of a chain. */
        if (n_group > 1 && code[0] != 'S' && ref >= 0
            && plans[hub].pred.kind != SRNX_PRED_NONE
            && plans[plans[hub].pred.ref].pred.kind != SRNX_PRED_NONE
            && soc2_plan_group(work, data, sv, p_sys, ticks, t7, first,
                ref, hub, trial) < plain)
            memcpy(plans, trial, n_obs * sizeof *trial);
    }

    free(work);
    free(trial);
    return 0;
}

/** Plan SOC2 coding for the signals of satellite \a sv: fills \a t7[]
 * (satellite epoch times in ticks from rnx_epoch_ticks(), picoseconds if
 * \a epo2 and otherwise 1e-7 s; obs_used entries) and \a plans[]
 * (p_sys->n_obs entries).  \a glo_chan_tab is from soc2_parse_glo_chan().
 * Scales may be fractions only for SOC3.
 * Returns 0, or -1 if out of memory. */
static int soc2_plan_sv(const struct rinex_data *data,
    const struct rinex_satellite_data *sv,
    const struct rinex_system_data *p_sys, const signed char glo_chan_tab[100],
    int epo2, int64_t *t7, struct soc2_plan *plans)
{
    int64_t ticks = epo2 ? RNX_TICKS_PER_SEC_E12 : RNX_TICKS_PER_SEC_E7;
    __int128 t0_ps = data->epoch_used ? rnx_epoch_time_ps(&data->epoch[0]) : 0;
    int count = sv->obs_used, n_obs = p_sys->n_obs;
    char sys = sv->id[0];
    int *present;
    int jj, kk, ref = -1, glo_chan = 0, res;

    present = calloc((size_t)n_obs, sizeof *present);
    if (!present)
        return -1;

    kk = 0;
    for (jj = 0; jj < sv->when_used; ++jj)
    {
        int ei;
        for (ei = sv->when[jj].start; ei < sv->when[jj].end; ++ei)
            t7[kk++] = rnx_epoch_ticks(&data->epoch[ei], epo2, t0_ps);
    }

    for (jj = 0; jj < n_obs; ++jj)
    {
        const int64_t *obs;
        if (sv->start[jj] < 0)
            continue;
        obs = data->obs + sv->start[jj];
        for (kk = 0; kk < count; ++kk)
            present[jj] += obs[kk] != INT64_MIN;
    }

    if (sys == 'R')
    {
        int slot = atoi(sv->id + 1);
        if (slot > 0 && slot < 100 && glo_chan_tab[slot] != GLO_CHAN_UNKNOWN)
            glo_chan = glo_chan_tab[slot];
        else
        {
            int cj = -1, lj = -1;
            for (jj = 0; jj < n_obs; ++jj)
            {
                const char *oc = p_sys->obs[jj];
                if (sv->start[jj] < 0 || oc[1] != '1')
                    continue;
                if ((oc[0] == 'C' || oc[0] == 'P') && cj < 0)
                    cj = jj;
                if (oc[0] == 'L' && lj < 0)
                    lj = jj;
            }
            if (cj >= 0 && lj >= 0)
                glo_chan = soc2_estimate_glo_chan(data->obs + sv->start[cj],
                    data->obs + sv->start[lj], count);
        }
    }

    /* Reference carrier phase: the one present at the most epochs. */
    for (jj = 0; jj < n_obs; ++jj)
    {
        const char *oc = p_sys->obs[jj];
        if (sv->start[jj] < 0 || oc[0] != 'L'
            || !soc2_freq_hz(sys, oc[1], glo_chan))
            continue;
        if (present[jj] > (ref < 0 ? 0 : present[ref]))
            ref = jj;
    }

    for (jj = 0; jj < n_obs; ++jj)
    {
        const char *code = p_sys->obs[jj];
        struct soc2_pred *pred = &plans[jj].pred;
        int64_t f_tgt;
        int src;

        memset(pred, 0, sizeof *pred);
        pred->den = 1;
        pred->ticks = ticks;
        plans[jj].s_ref = -1;
        plans[jj].phase = ref;
        plans[jj].freq = 0;
        plans[jj].scale = (struct rnx_rational){ 1, 1, 0 };
        if (sv->start[jj] < 0)
            continue;
        if (g_format == FORMAT_SOC3)
            soc3_find_scale(data->obs + sv->start[jj], count, &plans[jj].scale);
        else
            plans[jj].scale.num = soc2_scale(data->obs + sv->start[jj], count);
        plans[jj].s_ref = soc2_same_band(p_sys, sv, present, 'S', code, jj);

        f_tgt = soc2_freq_hz(sys, code[1], glo_chan);
        plans[jj].freq = f_tgt;
        src = soc2_same_band(p_sys, sv, present, 'L', code, jj);
        if (src < 0 || !soc2_freq_hz(sys, p_sys->obs[src][1], glo_chan))
            src = ref;
        if (ref < 0 || !f_tgt)
            continue;
        if (code[0] == 'L' && jj != ref)
        {
            int64_t f_ref = soc2_freq_hz(sys, p_sys->obs[ref][1], glo_chan);
            pred->kind = SRNX_PRED_VALUE;
            pred->ref = ref;
            soc2_set_ratio(pred, f_tgt, f_ref);
        }
        else if (code[0] == 'C' || code[0] == 'P' || code[0] == 'D')
            soc2_from_phase(pred, code[0], f_tgt, src,
                soc2_freq_hz(sys, p_sys->obs[src][1], glo_chan), ticks);
    }

    res = soc2_plan_same_type(data, sv, p_sys, ticks, t7, present, ref, plans);
    free(present);
    return res;
}

#if !defined(RNX2SRNX_ENCODER)
/* ---- Input files (shared) ---- */

/** Opens an SRNX input, by name if it is a plain file.
 *
 * \param[in] input_name Input name, or "-" for stdin.
 * \param[in] input Stream with all of the (decompressed) input.
 * \param[in] decompressed Nonzero if the named file is compressed.
 * \param[out] p_srnx Receives the reader, which the caller must close even
 *   after an error.
 * \returns Zero on success, else an error code.
 */
static int open_srnx_input(const char input_name[],
    const struct rinex_stream *input, int decompressed,
    struct srnx_reader **p_srnx)
{
    if (!decompressed && strcmp(input_name, "-") != 0)
        return srnx_open(p_srnx, input_name, SRNX_OPEN_UNCHECKED);
    return srnx_reset(p_srnx) ? srnx_open_buffer(*p_srnx, input->buffer,
        input->size, SRNX_OPEN_UNCHECKED) : ENOMEM;
}

/** Checks whether an SRNX input has flag-1 epochs in EVTF.  They might be
 * ordinary epochs in the output, which would make it worth re-encoding
 * whatever its version.  Parameters are as for open_srnx_input(), except
 * that this reads the rest of \a input if it needs to.
 *
 * \param[out] old_columns If not NULL, set to nonzero if observations are in
 *   chunks older than SOC3.
 * \returns Nonzero if so.  Problems with the file count as "no": loading it
 *   will report them.
 */
static int has_old_restarts(const char input_name[],
    struct rinex_stream *input, int decompressed, int *old_columns)
{
    struct srnx_reader *srnx = NULL;
    const char *header, *text = NULL;
    size_t header_len, text_len;
    unsigned int last_size, req = BLOCK_SIZE;
    uint64_t index;
    int res, version, found = 0;

    if (decompressed || !strcmp(input_name, "-"))
    {
        do
        {
            last_size = input->size;
            req = req > (unsigned int)INT_MAX / 2 ? (unsigned int)INT_MAX : req * 2;
            if (input->advance(input, req, 0))
                return 0;
        } while (input->size > last_size);
    }

    res = open_srnx_input(input_name, input, decompressed, &srnx);
    if (!res)
        res = srnx_get_header(srnx, &header, &header_len);
    if (!res)
    {
        version = (int)strtol(header, NULL, 10);
        while (!found
            && !srnx_next_special_event(srnx, &text, &text_len, &index))
            found = rnx_event_is_restart(text, text_len, version);
        if (old_columns)
            *old_columns = srnx_has_old_columns(srnx);
    }
    srnx_close(srnx);
    return found;
}

/** input_file is an open input and what the start of it says. */
struct input_file
{
    /** Name of the file, or "-" for stdin. */
    const char *name;

    /** The file itself. */
    struct rinex_stream *stream;

    /** Decompresses \a stream, or NULL if that is not compressed. */
    struct rinex_stream *decomp;

    /** Whichever of the above has the uncompressed data. */
    struct rinex_stream *input;

    /** Nonzero for SRNX. */
    int is_srnx;

    /** SRNX version. */
    int major, minor;
};

/** Opens \a name ("-" for stdin), and reads just enough to recognize SRNX,
 * including versions that this library cannot decode.
 *
 * \param[out] in Receives the open file, which the caller must pass to
 *   close_input() even after an error.  If the file could not be opened,
 *   in->stream is NULL.
 * \returns NULL on success, else an error message.
 */
static const char *open_input(struct input_file *in, const char name[])
{
    const char *err, *program;
    int res;

    memset(in, 0, sizeof *in);
    in->name = name;
    in->stream = strcmp(name, "-") ? rinex_mmap_stream(name)
        : rinex_stdin_stream();
    if (!in->stream)
        return strerror(errno);

    /* Look past any compression for the SRNX header. */
    in->input = in->stream;
    res = in->stream->advance(in->stream, BLOCK_SIZE, 0);
    program = res ? NULL : rnx_decompressor(in->stream);
    if (program)
    {
        err = rnx_decomp_stream(&in->decomp, in->stream, program);
        if (err)
            return err;
        in->input = in->decomp;
        res = in->input->advance(in->input, BLOCK_SIZE, 0);
    }
    if (res)
        return strerror(res);
    in->is_srnx = !srnx_peek_version(in->input->buffer, in->input->size,
        &in->major, &in->minor);
    return NULL;
}

static void close_input(struct input_file *in)
{
    if (in->decomp)
        in->decomp->destroy(in->decomp);
    if (in->stream)
        in->stream->destroy(in->stream);
}

/** Checks whether \a in is SRNX with flag-1 epochs in EVTF.
 * \a old_columns is as for has_old_restarts(). */
static int input_has_old_restarts(struct input_file *in, int *old_columns)
{
    if (old_columns)
        *old_columns = 0;
    return in->is_srnx && in->major <= SRNX_MAX_MAJOR
        && has_old_restarts(in->name, in->input, in->decomp != NULL,
            old_columns);
}

/** Loads \a in, and decides how to store its flag-1 epochs.
 *
 * They normally become rows of \a data.  They stay as events, for EVTF
 * chunks, if the file spans too long for EPO2.
 *
 * \param[in] in Open input.
 * \param[in] old_restarts Result of input_has_old_restarts().
 * \param[out] data Receives the contents.  Unless this fails, the caller
 *   must pass it to rinex_settle_restarts().
 * \param[out] keep_events Set to nonzero if flag-1 epochs stay as events.
 * \returns NULL on success, else an error message.
 */
static const char *load_epochs(struct input_file *in, int old_restarts,
    struct rinex_data *data, int *keep_events)
{
    const char *err;
    int flags;

    /* Uncompressed files load fastest by name (SRNX column by column, if
     * there is no need for the text of flag-1 epochs). */
    flags = in->is_srnx && !old_restarts ? 0 : RINEX_LOAD_RESTART_TEXT;
    if (!in->decomp && strcmp(in->name, "-") != 0)
        err = rinex_load_file_flags(in->name, data, flags);
    else
        err = rinex_load_flags(in->input, data, flags);
    if (!err)
        *keep_events = restarts_need_evtf(data);
    return err;
}

#endif /* !defined(RNX2SRNX_ENCODER) */

#if !defined(RNX2SRNX_SEARCH)
/* ============================================================
 * rnx2srnx: the real converter.  Writes an actual SRNX file.
 * ============================================================
 */

#if defined(RNX2SRNX_ENCODER)
# define PROGRAM_NAME "sbf2srnx"
#else
# define PROGRAM_NAME "rnx2srnx"
#endif

/* Output filename for cleanup on fatal error. */
static const char *g_output_name;

#if !defined(RNX2SRNX_ENCODER)
/* Nonzero (--recompress) to re-encode SRNX input even if it is already
 * the version that would be written. */
static int g_recompress;

/* Exit status when an SRNX input is not re-encoded because it is
 * already the version that would be written (or newer). */
#define EXIT_ALREADY_CURRENT 2
#endif

/* ---- Output buffer ----
 *
 * The output is built in memory and written to the file at the end.
 * (Storing through a MAP_SHARED mapping of the file instead makes each
 * page fault read the page first, which doubles network traffic on
 * NFS.) */

struct mmbuf
{
    unsigned char *data;
    size_t used;
    size_t cap;
};

/* Report a fatal error, unlink the output file if one was opened, and exit. */
_Noreturn static void fail_and_exit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
_Noreturn static void fail_and_exit(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    fprintf(stderr, PROGRAM_NAME ": ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);

    if (g_output_name)
        unlink(g_output_name);
    exit(EXIT_FAILURE);
}

static void mm_require(struct mmbuf *mm, size_t need)
{
    unsigned char *data;
    size_t cap;

    if (need <= mm->cap - mm->used)
        return;
    cap = mm->cap ? mm->cap : 1 << 20;
    while (cap - mm->used < need)
    {
        if (cap > SIZE_MAX / 2)
            fail_and_exit("Output too large (used=%zu need=%zu)",
                mm->used, need);
        cap *= 2;
    }
    data = realloc(mm->data, cap);
    if (!data)
        fail_and_exit("Out of memory for %zu bytes of output", cap);
    mm->data = data;
    mm->cap = cap;
}

/** Writes the contents of \a mm to \a fd and flushes them to storage.
 *
 * \returns Zero on success, else an errno value.
 */
static int mm_write(const struct mmbuf *mm, int fd)
{
    size_t done = 0, len;
    ssize_t res;

    while (done < mm->used)
    {
        /* Bound each request: macOS rejects writes over INT_MAX bytes. */
        len = mm->used - done;
        if (len > 1 << 20)
            len = 1 << 20;
        res = write(fd, mm->data + done, len);
        if (res < 0)
        {
            if (errno == EINTR)
                continue;
            return errno;
        }
        done += (size_t)res;
    }
    return fsync(fd) ? errno : 0;
}

static void mm_append(struct mmbuf *mm, const void *src, size_t len)
{
    mm_require(mm, len);
    memcpy(mm->data + mm->used, src, len);
    mm->used += len;
}

static void mm_byte(struct mmbuf *mm, unsigned char ch)
{
    mm_require(mm, 1);
    mm->data[mm->used++] = ch;
}

static void mm_uleb128(struct mmbuf *mm, uint64_t val)
{
    do {
        unsigned char ch = val & 127;
        val >>= 7;
        if (val)
            ch |= 128;
        mm_byte(mm, ch);
    } while (val);
}

/* ---- Growable scratch buffer (used for per-chunk payload assembly) ---- */

struct wbuf
{
    char *data;
    size_t used;
    size_t alloc;
};

static void wbuf_init(struct wbuf *wb)
{
    wb->data = NULL;
    wb->used = 0;
    wb->alloc = 0;
}

static void wbuf_free(struct wbuf *wb)
{
    free(wb->data);
    wb->data = NULL;
    wb->used = wb->alloc = 0;
}

static void wbuf_ensure(struct wbuf *wb, size_t need)
{
    if (wb->used + need <= wb->alloc)
        return;
    if (wb->alloc == 0)
        wb->alloc = 4096;
    while (wb->used + need > wb->alloc)
        wb->alloc *= 2;
    wb->data = realloc(wb->data, wb->alloc);
    if (!wb->data)
    {
        fail_and_exit("Out of memory");
    }
}

static void wbuf_append(struct wbuf *wb, const void *src, size_t len)
{
    wbuf_ensure(wb, len);
    memcpy(wb->data + wb->used, src, len);
    wb->used += len;
}

static void wbuf_byte(struct wbuf *wb, unsigned char ch)
{
    wbuf_ensure(wb, 1);
    wb->data[wb->used++] = ch;
}

/* ---- LEB128 encoding ---- */

static void wbuf_uleb128(struct wbuf *wb, uint64_t val)
{
    do {
        unsigned char ch = val & 127;
        val >>= 7;
        if (val)
            ch |= 128;
        wbuf_byte(wb, ch);
    } while (val);
}

static void wbuf_sleb128(struct wbuf *wb, int64_t val)
{
    uint64_t uv = ((uint64_t)val << 1) ^ (uint64_t)(val >> 63);
    wbuf_uleb128(wb, uv);
}

/* ---- Write a chunk to the output buffer ---- */

/** Compute and write the trailing chunk digest for the current
 * chunk-digest algorithm.  The chunk's FOURCC + ULEB128(len) header
 * and payload have already been appended to \a mm starting at
 * \a chunk_start.  Returns the number of digest bytes written (0 if
 * the current digest id is null).
 */
static size_t write_chunk_digest(struct mmbuf *mm, size_t chunk_start)
{
    int dig_len;

    dig_len = rnx_digest_length(g_chunk_digest_id);
    if (dig_len <= 0)
        return 0;
    mm_require(mm, (size_t)dig_len);
    if (rnx_digest(g_chunk_digest_id,
            mm->data + chunk_start, mm->used - chunk_start,
            mm->data + mm->used) < 0)
    {
        fail_and_exit("Unsupported chunk digest id=%d", g_chunk_digest_id);
    }
    mm->used += (size_t)dig_len;
    return (size_t)dig_len;
}

static void write_chunk(struct mmbuf *mm, const char fourcc[4],
    const void *payload, size_t payload_len)
{
    size_t chunk_start = mm->used;
    mm_append(mm, fourcc, 4);
    mm_uleb128(mm, payload_len);
    mm_append(mm, payload, payload_len);
    write_chunk_digest(mm, chunk_start);
}

/* ---- RLE-encode indicator array (LLI or SSI) ---- */

/* " 0123456789" — the only 11 symbols permitted in LLI/SSI streams. */
static const char indicator_alphabet[] = " 0123456789";

static void rle_encode_indicators(struct wbuf *wb, const char *ind, int count,
    const char *filename, const char *type, const char *obs_name)
{
    struct wbuf rle;
    int ii, run_start, idx;
    char cur;

    wbuf_init(&rle);

    /* Strip trailing spaces. */
    while (count > 0 && ind[count - 1] == ' ')
        count--;

    ii = 0;
    while (ii < count)
    {
        cur = ind[ii];
        run_start = ii;
        while (ii < count && ind[ii] == cur)
            ii++;
        idx = indicator_idx((unsigned char)cur);
        if (idx < 0)
        {
            fail_and_exit("%s: %s_%s %s byte 0x%02X not in alphabet (%d~%d/%d)",
                filename, obs_name, obs_name+4, type,
                (unsigned char)cur, run_start, ii, count);
        }
        /* Packed encoding: single ULEB128 = (count-1)*11 + idx */
        wbuf_uleb128(&rle, (uint64_t)(ii - run_start - 1) * 11 + (uint64_t)idx);
    }

    wbuf_uleb128(wb, rle.used);
    wbuf_append(wb, rle.data, rle.used);
    wbuf_free(&rle);
}

/* ---- DP-based block selection ---- */

/* ---- Reusable scratch buffers ----
 *
 * One scratch struct is owned by the top-level converter and threaded
 * through to compute_block_dp / encode_delta_run / write_socd_chunk so
 * the per-SOCD allocations (delta matrix, scaled arrays, DP tables,
 * choices) become a single grow-on-demand realloc per signal instead
 * of half a dozen mallocs.
 */
struct rnx2srnx_scratch
{
    size_t   cap;            /**< capacity in elements */
    int64_t *delta_matrix;   /**< 8 * cap */
    int64_t *full_scaled;    /**< cap */
    int64_t *present_scaled; /**< cap */
    int64_t *dp;             /**< cap + 1 */
    uint8_t *spt;            /**< RNX_N_BLOCK_SIZES * cap : sparse table for dp_core window-max */
    uint8_t *all_bw;         /**< 8 * cap : bw for all 8 delta orders */
    uint32_t *psum_arr;      /**< cap + 1 : prefix sums of sleb[] within dp_core */
    struct block_choice *choices_a; /**< cap; "best so far" */
    struct block_choice *choices_b; /**< cap; "candidate" */
    uint32_t *rice_q;        /**< (RNX_RICE_MAX_R + 1) * (cap + 1) : SOC2 prefix sums of q+1 per Rice parameter */
    uint64_t *usum;          /**< cap + 1 : SOC2 prefix sums of capped zigzag values */
    int64_t *seq;            /**< 2 * cap : SOC2 candidate value sequences */
    int64_t *filtered;       /**< cap : values as SOC3 codes them */
};

static void scratch_init(struct rnx2srnx_scratch *s)
{
    memset(s, 0, sizeof *s);
}

static void scratch_free(struct rnx2srnx_scratch *s)
{
    free(s->delta_matrix);
    free(s->full_scaled);
    free(s->present_scaled);
    free(s->dp);
    free(s->spt);
    free(s->all_bw);
    free(s->psum_arr);
    free(s->choices_a);
    free(s->choices_b);
    free(s->rice_q);
    free(s->usum);
    free(s->seq);
    free(s->filtered);
    memset(s, 0, sizeof *s);
}

static void *xrealloc(void *p, size_t bytes)
{
    void *q = realloc(p, bytes);
    if (!q)
    {
        fail_and_exit("Out of memory");
    }
    return q;
}

static void scratch_reserve(struct rnx2srnx_scratch *s, size_t need)
{
    size_t cap;
    if (need <= s->cap)
        return;
    cap = s->cap ? s->cap : 2880;
    while (cap < need)
        cap *= 2;
    s->delta_matrix   = xrealloc(s->delta_matrix, 8 * cap * sizeof *s->delta_matrix);
    s->full_scaled    = xrealloc(s->full_scaled,      cap * sizeof *s->full_scaled);
    s->present_scaled = xrealloc(s->present_scaled,   cap * sizeof *s->present_scaled);
    s->dp             = xrealloc(s->dp,         (cap + 1) * sizeof *s->dp);
    s->spt            = xrealloc(s->spt,          RNX_N_BLOCK_SIZES * cap * sizeof *s->spt);
    s->all_bw         = xrealloc(s->all_bw,       8 * cap * sizeof *s->all_bw);
    s->psum_arr       = xrealloc(s->psum_arr,   (cap + 1) * sizeof *s->psum_arr);
    s->choices_a      = xrealloc(s->choices_a,        cap * sizeof *s->choices_a);
    s->choices_b      = xrealloc(s->choices_b,        cap * sizeof *s->choices_b);
    s->rice_q         = xrealloc(s->rice_q,
        (size_t)(RNX_RICE_MAX_R + 1) * (cap + 1) * sizeof *s->rice_q);
    s->usum           = xrealloc(s->usum,       (cap + 1) * sizeof *s->usum);
    s->seq            = xrealloc(s->seq,          2 * cap * sizeof *s->seq);
    if (g_format == FORMAT_SOC3)
        s->filtered   = xrealloc(s->filtered,         cap * sizeof *s->filtered);
    s->cap = cap;
}

/* Block sizes for high-3-bits values 0..6; shared with the decoder and
 * scanner via rnx_block_sizes (rnx_priv.h). */

/* Per-cand[] sparse table: spt[k * cap + ii] = max(bw[ii .. ii + cand[k])).
 * Query is a direct load: max_bw for candidate ci starting at ii is
 * scratch->spt[ci * scratch->cap + ii]. */
static void build_spt(struct rnx2srnx_scratch *scratch,
    const uint8_t *bw, int count)
{
    uint8_t *spt = scratch->spt;
    size_t cap = scratch->cap;
    int ii, jj;

    /* Level 0: window = cand[0] = 8; scan 8 elements directly. */
    for (ii = 0; ii + 8 <= count; ++ii)
    {
        uint8_t mx = bw[ii];
        for (jj = 1; jj < 8; ++jj)
        {
            if (bw[ii + jj] > mx)
                mx = bw[ii + jj];
        }
        spt[ii] = mx;
    }

    /* Levels 1..5: cand[k] = cand[k-1]+8, so spt[k][ii] = max(spt[0][ii], spt[k-1][ii+8]).
     * Back-to-front single pass: when processing ii, ii+8 is already written for this
     * sweep, so all five levels can be updated at each position in one pass. */
    for (ii = count - 8; ii > 0; )
    {
        uint8_t a, b, *s = spt + --ii;

        a = s[0]; b = s[8];  a = a > b ? a : b;  s[1 * cap] = a;
        b = s[1 * cap + 8];  a = a > b ? a : b;  s[2 * cap] = a;
        b = s[2 * cap + 8];  a = a > b ? a : b;  s[3 * cap] = a;
        b = s[3 * cap + 8];  a = a > b ? a : b;  s[4 * cap] = a;
        b = s[4 * cap + 8];  a = a > b ? a : b;  s[5 * cap] = a;
    }

    /* Level 6: cand[6] = 112 = cand[5]+cand[5]+cand[1] = 48+48+16.
     * spt[6][ii] = max(spt[5][ii], spt[5][ii+48], spt[1][ii+96]). */
    if (count < 112)
        return;
    {
        const uint8_t *l1 = spt + 1 * cap;
        const uint8_t *l5 = spt + 5 * cap;
        uint8_t *l6 = spt + 6 * cap;
        for (ii = 0; ii + 112 <= count; ++ii)
        {
            uint8_t a = l5[ii + 0];
            uint8_t b = l5[ii + 48];
            uint8_t c = l1[ii + 96];
            uint8_t mx = a > b ? a : b;
            l6[ii] = mx > c ? mx : c;
        }
    }
}

/** Core DP: sparse-table window-max + right-to-left walk.
 *
 * \a bw is a pre-filled array of \a count bit-widths.  SLEB128 byte lengths
 * are derived from \a bw via the \c sleb128_len_from_bw lookup table.  \a vals
 * is needed only for zero-run detection.
 */
static int64_t dp_core(struct rnx2srnx_scratch *scratch,
    const int64_t *vals, const uint8_t *bw, int count, struct block_choice *choices)
{
    int64_t *dp;
    uint32_t *psum;
    int64_t result, cost;
    int ii, ci, zlen_here, zlen_next, max_L;

    dp = scratch->dp;
    psum = scratch->psum_arr;

    /* Build sparse table for O(1) range-max queries. */
    build_spt(scratch, bw, count);

    /* Prefix sums of SLEB128 byte lengths, derived from bit-widths.
     * SLEB128 length is a function of bit-width alone, so we can look
     * it up instead of storing a separate array.
     */
    psum[0] = 0;
    for (ii = 0; ii < count; ++ii)
        psum[ii + 1] = psum[ii] + sleb128_len_from_bw[bw[ii]];

    dp[count] = 0;

    /* zlen_next = length of the maximal zero run starting at ii+1,
     * maintained as we walk right-to-left.  Avoids O(N) re-scanning at
     * every position (which would be O(N^2) on constant signals).
     */
    zlen_next = 0;

    for (ii = count - 1; ii >= 0; --ii)
    {
        int remaining = count - ii, sleb_min_L;
        int64_t best = INT64_MAX, sleb_min;
        struct block_choice best_choice = {BK_SLEB, 0, 1};

        /* Zero-run transition (only the maximal run; splitting never wins). */
        zlen_here = (vals[ii] == 0) ? zlen_next + 1 : 0;
        zlen_next = zlen_here;
        if (zlen_here > 0)
        {
            cost = 1 + uleb128_len(zlen_here - 1) + dp[ii + zlen_here];
            if (cost < best)
            {
                best = cost;
                best_choice.kind = BK_ZERO;
                best_choice.bw = 0;
                best_choice.len = zlen_here;
            }
        }

        /* Block transitions.  cand[] is ascending so we can stop once
         * remaining < m or the bit width is too large.
         */
        for (ci = 0; ci < RNX_N_BLOCK_SIZES; ++ci)
        {
            int m = rnx_block_sizes[ci];
            int max_bw;

            max_bw = scratch->spt[(size_t)ci * scratch->cap + ii];
            if (remaining < m || max_bw > 32)
                break;
            cost = 1 + (int64_t)max_bw * m / 8 + dp[ii + m];
            if (cost < best)
            {
                best = cost;
                best_choice.kind = BK_BLOCK;
                best_choice.bw = (short)max_bw;
                best_choice.len = m;
            }
        }

        /* SLEB128-run transition: consider every length 1..min(remaining,g_max_sleb_run). */
        max_L = remaining < g_max_sleb_run ? remaining : g_max_sleb_run;
        sleb_min = sleb_run_best(dp, psum, ii, max_L, &sleb_min_L);
        if (sleb_min < best)
        {
            best = sleb_min;
            best_choice.kind = BK_SLEB;
            best_choice.bw = 0;
            best_choice.len = sleb_min_L;
        }

        dp[ii] = best;
        if (choices)
            choices[ii] = best_choice;
    }

    result = dp[0];
    return result;
}

/** Precompute bit-widths for all 8 delta orders into scratch->all_bw
 * (8 * cap entries, strided by cap).  Call after compute_delta_matrix while
 * the delta values are hot in cache. */
static void precompute_all_bw(struct rnx2srnx_scratch *scratch,
    const int64_t *delta_matrix, int count)
{
    int ord, ii;
    for (ord = 0; ord < 8; ++ord)
    {
        const int64_t *vals = delta_matrix + (size_t)ord * count;
        uint8_t *bw = scratch->all_bw + (size_t)ord * scratch->cap;
        for (ii = 0; ii < count; ++ii)
        {
            bw[ii] = (uint8_t)twos_comp_bw(vals[ii]);
        }
    }
}

/** Compute optimal byte cost to encode \a vals[0..count-1] as SOCD blocks.
 *
 * If \a bw is non-NULL it is used as the precomputed bit-width array;
 * otherwise bit-widths are computed from \a vals.
 *
 * If \a choices is non-NULL, it must have room for \a count entries; on
 * return it is populated such that walking forward from index 0 by
 * \c choices[i].len steps reproduces the optimal block sequence.
 *
 * Runs in O(count) time: bit-widths are computed once, and the per-window
 * max over each candidate block size m ∈ {8,16,24,32,40,48,112} is built
 * by a power-of-2 sparse table (7 levels, O(count) build, O(1) query).
 */
static int64_t compute_block_dp(struct rnx2srnx_scratch *scratch,
    const int64_t *vals, uint8_t *bw, int count, struct block_choice *choices)
{
    if (count <= 0)
        return 0;

    scratch_reserve(scratch, (size_t)count);

    return dp_core(scratch, vals, bw, count, choices);
}

/* ---- Delta order selection ---- */

/** Select the best delta order (0..7) for a pre-computed delta matrix.
 *
 * Each candidate order's choices are computed into the "candidate" buffer
 * (scratch->choices_b); when it beats the running best we swap pointers so
 * scratch->choices_a always holds the best order's choices.  On return,
 * \a *out_choices points to the chosen order's choices (suitable for direct
 * use by the encoder, modulo the gap caveat).
 *
 * Early-stop: break once two consecutive orders fail to improve.
 */
static int select_delta_order(struct rnx2srnx_scratch *scratch,
    const int64_t *delta_matrix, int count, struct block_choice **out_choices)
{
    int best_order = 0;
    int64_t best_cost;
    int ord, no_improve;
    struct block_choice *best_buf = scratch->choices_a;
    struct block_choice *cand_buf = scratch->choices_b;

    precompute_all_bw(scratch, delta_matrix, count);

    best_cost = dp_core(scratch, delta_matrix,
        scratch->all_bw,
        count, best_buf);
    no_improve = 0;

    for (ord = 1; ord <= 7 && ord < count; ++ord)
    {
        const int64_t *ord_vals = delta_matrix + (size_t)ord * count;
        /* Cost of zero-valued SLEB128 init values: 1 byte each. */
        int64_t cost = ord;
        cost += dp_core(scratch, ord_vals,
            scratch->all_bw + (size_t)ord * scratch->cap,
            count, cand_buf);

        if (cost < best_cost)
        {
            struct block_choice *tmp = best_buf;
            best_buf = cand_buf;
            cand_buf = tmp;
            best_cost = cost;
            best_order = ord;
            no_improve = 0;
        }
        else if (++no_improve >= 2)
        {
            break;
        }
    }

    *out_choices = best_buf;
    return best_order;
}

/* ---- Bit-matrix transposition (encode direction) ---- */

/** Write a bit-transposed block of \a count values (a multiple of 8, at
 * most RNX_MAX_RICE_BLOCK), each \a bits wide (at most 32).
 */
static void write_transposed_block(struct wbuf *wb, const int64_t *vals,
    int count, int bits)
{
    int byte_col, row;
    int bytes_per_row = count >> 3;
    char matrix[32 * (RNX_MAX_RICE_BLOCK / 8)];

    /* Process 8 columns at a time (one output byte per row).
     * Each group of 8 vals[] is loaded once and reused across all rows,
     * eliminating the bits-fold reload of the row-major layout. */
    for (byte_col = 0; byte_col < bytes_per_row; ++byte_col)
    {
        const int64_t *v = vals + byte_col * 8;
        uint64_t v0 = (uint64_t)v[0], v1 = (uint64_t)v[1];
        uint64_t v2 = (uint64_t)v[2], v3 = (uint64_t)v[3];
        uint64_t v4 = (uint64_t)v[4], v5 = (uint64_t)v[5];
        uint64_t v6 = (uint64_t)v[6], v7 = (uint64_t)v[7];
        char *out = matrix + byte_col;

        for (row = 0; row < bits; ++row)
        {
            int shift = bits - 1 - row;
            char b = (char)(
                ((v0 >> shift) & 1) << 7 |
                ((v1 >> shift) & 1) << 6 |
                ((v2 >> shift) & 1) << 5 |
                ((v3 >> shift) & 1) << 4 |
                ((v4 >> shift) & 1) << 3 |
                ((v5 >> shift) & 1) << 2 |
                ((v6 >> shift) & 1) << 1 |
                ((v7 >> shift) & 1));
            out[row * bytes_per_row] = b;
        }
    }

    wbuf_append(wb, matrix, bits * bytes_per_row);
}

/* ---- Encode packed observation data ---- */

/** Emit blocks for \a run_len values from \a ord_vals using \a choices. */
static void emit_blocks(struct wbuf *packed, const int64_t *ord_vals,
    int run_len, const struct block_choice *choices)
{
    int ii = 0;
    while (ii < run_len)
    {
        struct block_choice c = choices[ii];

        switch (c.kind)
        {
        case BK_BLOCK:
        {
            unsigned char header;
            int hi3;
            for (hi3 = 0; hi3 < RNX_N_BLOCK_SIZES - 1; ++hi3)
                if (rnx_block_sizes[hi3] == c.len)
                    break;
            header = (unsigned char)(hi3 << 5)
                   | (unsigned char)(c.bw - 1);
            wbuf_byte(packed, header);
            write_transposed_block(packed, ord_vals + ii, c.len, c.bw);
            break;
        }
        case BK_ZERO:
            wbuf_byte(packed, 0xFE);
            wbuf_uleb128(packed, c.len - 1);
            break;
        case BK_SLEB:
        {
            int jj;
            wbuf_byte(packed, 0xFF);
            wbuf_uleb128(packed, c.len - 1);
            for (jj = 0; jj < c.len; ++jj)
                wbuf_sleb128(packed, ord_vals[ii + jj]);
            break;
        }
        case BK_RICE:
            fail_and_exit("split-Rice block in SOCD encoding");
        }

        ii += c.len;
    }
}

/** Encode a run of \a run_len present delta values from \a ord_vals into \a packed.
 *
 * If \a precomputed is non-NULL it is used as-is; otherwise the choices are
 * computed via the DP into scratch->choices_b (overwriting any candidate
 * buffer left by a prior selection pass — caller must not rely on it).
 * \a bw points to the precomputed bit-widths for this run (may be NULL).
 */
static void encode_delta_run(struct wbuf *packed,
    struct rnx2srnx_scratch *scratch,
    const int64_t *ord_vals, uint8_t *bw, int run_len,
    const struct block_choice *precomputed)
{
    const struct block_choice *choices;

    if (run_len <= 0)
        return;

    if (precomputed)
    {
        choices = precomputed;
    }
    else
    {
        compute_block_dp(scratch, ord_vals, bw, run_len, scratch->choices_b);
        choices = scratch->choices_b;
    }

    emit_blocks(packed, ord_vals, run_len, choices);
}

/** Encode packed observation data.
 *
 * \a full_obs is the full observation array (total_count elements); absent
 * observations are marked with INT64_MIN.  \a delta_matrix holds the
 * delta-coded values for the \a present_count non-absent observations only
 * (in the same layout as compute_delta_matrix).  Absent values are emitted
 * as 0xFD blocks; the delta accumulator is not advanced for them.
 */
static void encode_packed_observations(struct wbuf *wb,
    struct rnx2srnx_scratch *scratch,
    const int64_t *full_obs, int total_count,
    const int64_t *delta_matrix, int present_count, int order, int64_t obs_gcd,
    const struct block_choice *cached_choices)
{
    struct wbuf packed;
    const struct block_choice *run_choices;
    const int64_t *ord_vals;
    uint8_t *bw_base;
    int ii, pi, run_end, run_len;

    ord_vals = (delta_matrix && present_count > 0)
        ? delta_matrix + (size_t)order * present_count
        : NULL;
    bw_base = (delta_matrix && present_count > 0)
        ? scratch->all_bw + (size_t)order * scratch->cap
        : NULL;

    wbuf_init(&packed);

    if (obs_gcd > 1)
    {
        wbuf_uleb128(&packed, order + 8);
        wbuf_uleb128(&packed, obs_gcd);
    }
    else
    {
        wbuf_uleb128(&packed, order);
    }

    /* SLEB128 initialization sequence: order zero values (cold start). */
    for (ii = 0; ii < order; ++ii)
        wbuf_sleb128(&packed, 0);

    /* Walk full_obs interleaving absent (0xFD) and present delta blocks. */
    ii = 0;
    pi = 0;
    while (ii < total_count)
    {
        /* Absent run. */
        if (full_obs[ii] == INT64_MIN)
        {
            int absent_len = 0;
            while (ii + absent_len < total_count
                && full_obs[ii + absent_len] == INT64_MIN)
                absent_len++;
            wbuf_byte(&packed, 0xFD);
            wbuf_uleb128(&packed, absent_len - 1);
            ii += absent_len;
            continue;
        }

        /* Present run: find its extent then block-encode. */
        run_end = ii;
        run_choices = NULL;
        while (run_end < total_count && full_obs[run_end] != INT64_MIN)
            run_end++;
        run_len = run_end - ii;
        /* Cached choices are valid only when the present values form a
         * single contiguous run starting at offset 0 of ord_vals — i.e.
         * the SOCD has no absent observations.  Otherwise per-run DP
         * boundaries differ, so recompute. */
        if (cached_choices && pi == 0 && run_len == present_count)
            run_choices = cached_choices;
        encode_delta_run(&packed, scratch, ord_vals + pi, bw_base + pi, run_len, run_choices);
        pi += run_len;
        ii = run_end;
    }

    wbuf_uleb128(wb, packed.used);
    wbuf_append(wb, packed.data, packed.used);
    wbuf_free(&packed);
}

/* ---- Write SOCD chunk ---- */

/** Write a SOCD chunk for one (satellite, signal) pair.
 * Returns the offset (within \a mm) where the SOCD chunk starts.
 */
static size_t write_socd_chunk(struct mmbuf *mm,
    struct rnx2srnx_scratch *scratch,
    const struct rinex_data *data,
    const struct rinex_satellite_data *sv, int sig_idx,
    const struct rinex_system_data *p_sys,
    const char *filename)
{
    struct wbuf payload;
    size_t offset;
    char obs_name[8];
    const int64_t *obs_arr;
    const char *lli_arr, *ssi_arr;
    int obs_count, ii;
    int64_t obs_gcd;

    if (sv->start[sig_idx] < 0)
        return 0; /* signal never observed */

    obs_arr = data->obs + sv->start[sig_idx];
    lli_arr = data->lli + sv->start[sig_idx];
    ssi_arr = data->ssi + sv->start[sig_idx];
    obs_count = sv->obs_used;

    /* Build 8-byte observation name. */
    memset(obs_name, 0, 8);
    memcpy(obs_name, sv->id, 3);
    /* obs_name[3] = '\0' already */
    memcpy(obs_name + 4, p_sys->obs[sig_idx], 3);

    wbuf_init(&payload);
    wbuf_append(&payload, obs_name, 8);

    /* Count-minus-1 of observations. */
    wbuf_uleb128(&payload, obs_count - 1);

    /* RLE-encode LLI and SSI. */
    rle_encode_indicators(&payload, lli_arr, obs_count, filename, "LLI", obs_name);
    rle_encode_indicators(&payload, ssi_arr, obs_count, filename, "SSI", obs_name);

    /* Compute GCD of non-missing observation values (skip INT64_MIN sentinel). */
    obs_gcd = 0;
    for (ii = 0; ii < obs_count; ++ii)
    {
        if (obs_arr[ii] != INT64_MIN)
            obs_gcd = gcd(obs_gcd, obs_arr[ii]);
    }
    if (obs_gcd <= 0 || obs_gcd > 1000000)
        obs_gcd = 1;

    /* Build present-only scaled array for delta order selection and encoding.
     * Absent values (INT64_MIN) are excluded from delta coding and GCD; they
     * will be emitted as 0xFD blocks interleaved with the delta blocks.
     */
    {
        int64_t *full_scaled;
        int64_t *present_scaled;
        int64_t *delta_matrix = NULL;
        struct block_choice *cached_choices = NULL;
        int present_count = 0;
        int order = 0;

        scratch_reserve(scratch, (size_t)obs_count);
        full_scaled    = scratch->full_scaled;
        present_scaled = scratch->present_scaled;

        for (ii = 0; ii < obs_count; ++ii)
        {
            if (obs_arr[ii] == INT64_MIN)
            {
                full_scaled[ii] = INT64_MIN;
            }
            else
            {
                full_scaled[ii] = obs_arr[ii] / obs_gcd;
                present_scaled[present_count++] = full_scaled[ii];
            }
        }

        if (present_count > 0)
        {
            delta_matrix = scratch->delta_matrix;
            compute_delta_matrix(delta_matrix, present_scaled, present_count);
            order = select_delta_order(scratch, delta_matrix, present_count,
                &cached_choices);
        }

        encode_packed_observations(&payload, scratch, full_scaled, obs_count,
            delta_matrix, present_count, order, obs_gcd, cached_choices);
    }

    /* Write the chunk. */
    offset = mm->used;
    write_chunk(mm, "SOCD", payload.data, payload.used);
    wbuf_free(&payload);
    return offset;
}

/* ---- Write SOC2 chunk ---- */

/** Rice-DP scratch view of the converter's scratch buffers. */
static struct rice_scratch enc_rice_scratch(struct rnx2srnx_scratch *scratch)
{
    struct rice_scratch rs;
    rs.dp = scratch->dp;
    rs.psum = scratch->psum_arr;
    rs.usum = scratch->usum;
    rs.rice_q = scratch->rice_q;
    return rs;
}

/* Context for select_delta_order_rice()'s order evaluations.  Each
 * evaluation writes its block choices to #cand; accepting it swaps #cand
 * and #best, as select_delta_order() does for SOCD. */
struct rice_order_ctx
{
    struct rnx2srnx_scratch *scratch;
    const int64_t *delta_matrix;
    int count;
    struct block_choice *best;
    struct block_choice *cand;
};

static int64_t rice_order_eval(void *ctx, int ord)
{
    struct rice_order_ctx *oc = ctx;
    struct rice_scratch rs = enc_rice_scratch(oc->scratch);
    return rice_dp(&rs, oc->delta_matrix + (size_t)ord * oc->count, oc->count,
        rnx_rice_block_sizes, RNX_N_BLOCK_SIZES, oc->cand);
}

static void rice_order_accept(void *ctx)
{
    struct rice_order_ctx *oc = ctx;
    struct block_choice *tmp = oc->best;
    oc->best = oc->cand;
    oc->cand = tmp;
}

/** Select the delta order for the split-Rice coding of the \a count values
 * whose delta matrix is \a delta_matrix, per --order-search;
 * \a *out_choices receives the chosen order's block choices, and \a *out_cost
 * their size. */
static int select_delta_order_rice(struct rnx2srnx_scratch *scratch,
    const int64_t *delta_matrix, int count, struct block_choice **out_choices,
    int64_t *out_cost)
{
    struct rice_order_ctx oc = { scratch, delta_matrix, count,
        scratch->choices_a, scratch->choices_b };
    int order = rice_select_order(delta_matrix, count, rice_order_eval,
        rice_order_accept, &oc, out_cost);

    *out_choices = oc.best;
    return order;
}

/** Write a split-Rice block of \a m values with Rice parameter \a rr:
 * the header byte, the transposed matrix of remainders, then the unary
 * quotients padded to a byte boundary. */
static void write_rice_block(struct wbuf *wb, const int64_t *vals, int m, int rr)
{
    int64_t rem[RNX_MAX_RICE_BLOCK];
    uint64_t mask = rr ? ((uint64_t)1 << rr) - 1 : 0;
    unsigned acc = 0;
    int size_idx, nbits = 0, ii;

    for (size_idx = 0; size_idx < RNX_N_BLOCK_SIZES - 1; ++size_idx)
        if (rnx_rice_block_sizes[size_idx] == m)
            break;
    wbuf_byte(wb, (unsigned char)(size_idx << 5 | rr));

    if (rr > 0)
    {
        for (ii = 0; ii < m; ++ii)
        {
            uint64_t uu = ((uint64_t)vals[ii] << 1) ^ (uint64_t)(vals[ii] >> 63);
            rem[ii] = (int64_t)(uu & mask);
        }
        write_transposed_block(wb, rem, m, rr);
    }

    /* Quotients: q one bits then a zero bit, most significant bit first. */
    for (ii = 0; ii < m; ++ii)
    {
        uint64_t uu = ((uint64_t)vals[ii] << 1) ^ (uint64_t)(vals[ii] >> 63);
        uint64_t qq = uu >> rr;
        for (; qq > 0; --qq)
        {
            acc = acc << 1 | 1;
            if (++nbits == 8)
            {
                wbuf_byte(wb, (unsigned char)acc);
                acc = 0;
                nbits = 0;
            }
        }
        acc <<= 1;
        if (++nbits == 8)
        {
            wbuf_byte(wb, (unsigned char)acc);
            acc = 0;
            nbits = 0;
        }
    }
    if (nbits > 0)
        wbuf_byte(wb, (unsigned char)(acc << (8 - nbits)));
}

/** Emit SOC2 blocks for \a run_len values from \a ord_vals using \a choices. */
static void emit_rice_blocks(struct wbuf *packed, const int64_t *ord_vals,
    int run_len, const struct block_choice *choices)
{
    int ii = 0, jj;
    while (ii < run_len)
    {
        struct block_choice cc = choices[ii];
        switch (cc.kind)
        {
        case BK_RICE:
            write_rice_block(packed, ord_vals + ii, cc.len, cc.bw);
            break;
        case BK_ZERO:
            wbuf_byte(packed, 0xFE);
            wbuf_uleb128(packed, cc.len - 1);
            break;
        case BK_SLEB:
            wbuf_byte(packed, 0xFF);
            wbuf_uleb128(packed, cc.len - 1);
            for (jj = 0; jj < cc.len; ++jj)
                wbuf_sleb128(packed, ord_vals[ii + jj]);
            break;
        case BK_BLOCK:
            fail_and_exit("bit-matrix block in SOC2 encoding");
        }
        ii += cc.len;
    }
}

/* ---- SOC3 tokens ----
 *
 * See RNX_TANS_LOG and so on in rnx_priv.h.
 */

/** Returns the costs of tokens with the format's tables, for tans_plan(). */
static const int32_t *soc3_costs(void)
{
    static int32_t costs[RNX_TANS_TOKENS * RNX_TANS_TABLES];

    if (!costs[0])
        tans_costs(costs, rnx_tans_freq, RNX_TANS_TABLES);
    return costs;
}

/** Appends to \a out the \a count ZigZag values \a uu[], which are last-level
 * deltas (or, with a filter, its residuals), as the blocks that tans_plan()
 * chose in \a choices[], and then tokens. */
static void encode_tans(struct wbuf *out, const uint64_t *uu, int count,
    const struct tans_choice *choices)
{
    /* For each table and token, the state that leads to each state. */
    static uint16_t (*states)[RNX_TANS_TOKENS][RNX_TANS_SIZE];
    const uint32_t (*tables)[RNX_TANS_SIZE] = rnx_tans_tables();
    uint32_t *bits = xrealloc(NULL, ((size_t)count + 1) * sizeof *bits);
    unsigned char *tokens = xrealloc(NULL, (size_t)count + 1);
    unsigned char *table = xrealloc(NULL, (size_t)count + 1);
    const int lanes = RNX_TANS_LANES((uint64_t)count);
    uint32_t state[4] = { 0 };
    struct wbuf blocks;
    uint64_t acc = 0;
    int ii, jj, len, n_bits = 0;

    if (!states)
    {
        states = xrealloc(NULL, RNX_TANS_TABLES * sizeof *states);
        for (ii = 0; ii < RNX_TANS_TABLES; ++ii)
        {
            for (jj = 0; jj < RNX_TANS_SIZE; ++jj)
            {
                uint32_t ee = tables[ii][jj], raw;
                int token = tans_token(RNX_TANS_BASE(ee), &raw), kk;
                for (kk = 0; kk < 1 << RNX_TANS_BITS(ee); ++kk)
                    states[ii][token][RNX_TANS_NEXT(ee) + kk] = (uint16_t)jj;
            }
        }
    }

    /* Block headers, low bits and escapes. */
    wbuf_init(&blocks);
    for (ii = 0; ii < count; ii += len)
    {
        struct tans_choice cc = choices[ii / TANS_GRID];
        int64_t rem[RNX_MAX_RICE_BLOCK];
        uint64_t mask = ((uint64_t)1 << cc.shift) - 1;

        len = tans_block_len(cc.size, count - ii);
        wbuf_byte(&blocks, (unsigned char)(cc.size << 5 | cc.shift));
        wbuf_byte(&blocks, cc.table);
        if (cc.shift)
        {
            for (jj = 0; jj < len; ++jj)
                rem[jj] = (int64_t)(uu[ii + jj] & mask);
            for (; jj % 8; ++jj)
                rem[jj] = 0;
            write_transposed_block(&blocks, rem, jj, cc.shift);
        }
        for (jj = 0; jj < len; ++jj)
        {
            uint64_t vv = uu[ii + jj] >> cc.shift;
            tokens[ii + jj] = (unsigned char)tans_token(vv, &bits[ii + jj]);
            table[ii + jj] = cc.table;
            if (tokens[ii + jj] == RNX_TANS_ESCAPE)
                wbuf_uleb128(&blocks, vv - RNX_TANS_ESCAPED);
        }
    }
    wbuf_uleb128(out, blocks.used);
    wbuf_append(out, blocks.data, blocks.used);
    wbuf_free(&blocks);

    /* Find the states from the last to the first, and what to add to each
     * to get the next one.  Pack this with the raw bits: raw bits first,
     * and the length of both in the high byte. */
    for (ii = count - 1; ii >= 0; --ii)
    {
        uint32_t *st = &state[ii & (lanes - 1)], ee;
        uint32_t from = states[table[ii]][tokens[ii]][*st];
        ee = tables[table[ii]][from];
        bits[ii] |= (*st - RNX_TANS_NEXT(ee)) << RNX_TANS_RAW(ee)
            | RNX_TANS_TOTAL(ee) << 24;
        *st = from;
    }

    for (ii = -lanes; ii < count; ++ii)
    {
        uint32_t add = ii < 0 ? state[ii + lanes] | (uint32_t)RNX_TANS_LOG << 24 : bits[ii];
        acc |= (uint64_t)(add & 0xFFFFFF) << n_bits;
        n_bits += (int)(add >> 24);
        for (; n_bits >= 8; n_bits -= 8, acc >>= 8)
            wbuf_byte(out, (unsigned char)acc);
    }
    if (n_bits > 0)
        wbuf_byte(out, (unsigned char)acc);

    free(bits);
    free(tokens);
    free(table);
}

/** Encode SOC2 packed observation data for \a seq[] (scaled residuals or
 * SOC2_ABSENT / SOC2_UNPRED markers; \a obs[] supplies unpredicted
 * values) into \a out, with its ULEB128 length prefix.  SOC2_UNPRED is a
 * marker only if \a predicted says there is a predictor. */
static void encode_soc2_packed(struct wbuf *out, struct rnx2srnx_scratch *scratch,
    const int64_t *seq, const int64_t *obs, int count, int64_t scale,
    int predicted)
{
    const int64_t least = predicted ? SOC2_UNPRED + 1 : SOC2_ABSENT + 1;
    struct wbuf packed;
    struct block_choice *cached_choices = NULL;
    const int64_t *ord_vals = NULL;
    int64_t *coded = scratch->present_scaled;
    int64_t cost;
    int ii, pi, n_coded = 0, order = 0;

    for (ii = 0; ii < count; ++ii)
        if (seq[ii] >= least)
            coded[n_coded++] = seq[ii];
    if (n_coded > 0)
    {
        compute_delta_matrix(scratch->delta_matrix, coded, n_coded);
        order = select_delta_order_rice(scratch, scratch->delta_matrix,
            n_coded, &cached_choices, &cost);
        ord_vals = scratch->delta_matrix + (size_t)order * n_coded;
    }

    wbuf_init(&packed);
    wbuf_uleb128(&packed, order | (scale > 1 ? 8 : 0));
    if (scale > 1)
        wbuf_uleb128(&packed, scale);
    for (ii = 0; ii < order; ++ii)
        wbuf_sleb128(&packed, 0);

    for (ii = 0, pi = 0; ii < count; )
    {
        int run = 1, jj;
        if (seq[ii] < least)
        {
            while (ii + run < count && seq[ii + run] == seq[ii])
                run++;
            wbuf_byte(&packed, seq[ii] == SOC2_ABSENT ? 0xFD : SRNX_BLOCK_UNPRED);
            wbuf_uleb128(&packed, run - 1);
            if (seq[ii] == SOC2_UNPRED)
                for (jj = ii; jj < ii + run; ++jj)
                    wbuf_sleb128(&packed, obs[jj] / scale);
        }
        else
        {
            const struct block_choice *choices = cached_choices;
            while (ii + run < count && seq[ii + run] >= least)
                run++;
            /* Whole-sequence choices are valid only for a single run. */
            if (!(pi == 0 && run == n_coded))
            {
                struct rice_scratch rs = enc_rice_scratch(scratch);
                rice_dp(&rs, ord_vals + pi, run, rnx_rice_block_sizes,
                    RNX_N_BLOCK_SIZES, scratch->choices_b);
                choices = scratch->choices_b;
            }
            emit_rice_blocks(&packed, ord_vals + pi, run, choices);
            pi += run;
        }
        ii += run;
    }

    wbuf_uleb128(out, packed.used);
    wbuf_append(out, packed.data, packed.used);
    wbuf_free(&packed);
}

/* Forms whose estimate is larger than the best one's by more than this
 * fraction (1 / SOC3_FORM_MARGIN) are not tried, nor more than this many. */
#define SOC3_FORM_MARGIN 50
#define SOC3_FORM_TRIES 4

/** How to code some values: the form, what it leaves of them in ZigZag
 * form, and the blocks for those. */
struct soc3_plan
{
    struct soc3_form form;
    uint64_t *uu;
    struct tans_choice *choices;
};

/** Finds the smallest way to code the \a count values \a coded[], by planning
 * blocks for the forms with the smallest estimates.  The caller must free the
 * arrays of \a plan. */
static void soc3_plan(struct soc3_plan *plan, struct rnx2srnx_scratch *scratch,
    const int64_t *coded, int count)
{
    struct soc3_form forms[SOC3_MAX_FORMS];
    const size_t n_uu = (size_t)count + 1, n_choices = (size_t)count / TANS_GRID + 1;
    struct tans_choice *choices;
    uint64_t *uu;
    int64_t best = INT64_MAX;
    int n_forms, ii, jj;

    memset(plan, 0, sizeof *plan);
    if (count == 0)
        return;
    plan->uu = xrealloc(NULL, n_uu * sizeof *uu);
    plan->choices = xrealloc(NULL, n_choices * sizeof *choices);
    uu = xrealloc(NULL, n_uu * sizeof *uu);
    choices = xrealloc(NULL, n_choices * sizeof *choices);

    compute_delta_matrix(scratch->delta_matrix, coded, count);
    n_forms = soc3_find_forms(forms, scratch->delta_matrix, count, scratch->filtered);
    for (ii = 0; ii < n_forms && ii < SOC3_FORM_TRIES
        && forms[ii].bits <= forms[0].bits + forms[0].bits / SOC3_FORM_MARGIN; ++ii)
    {
        int64_t *vals = scratch->filtered, cost;

        soc3_apply_form(vals, &forms[ii], scratch->delta_matrix, count);
        for (jj = 0; jj < count; ++jj)
            uu[jj] = ((uint64_t)vals[jj] << 1) ^ (uint64_t)(vals[jj] >> 63);
        cost = tans_plan(uu, count, soc3_costs(), RNX_TANS_TABLES, choices);
        if (cost < 0)
            fail_and_exit("Out of memory");
        if (forms[ii].filtered)
            cost += 8 * 256 * soc3_filter_bytes(&forms[ii].filter);
        if (cost < best)
        {
            uint64_t *old_uu = plan->uu;
            struct tans_choice *old_choices = plan->choices;
            best = cost;
            plan->form = forms[ii];
            plan->uu = uu;
            plan->choices = choices;
            uu = old_uu;
            choices = old_choices;
        }
    }
    free(uu);
    free(choices);
}

/** Encode SOC3 packed values for \a seq[] (residuals or SOC2_ABSENT /
 * SOC2_UNPRED markers) into \a out.  \a obs[] supplies unpredicted values,
 * already reduced to \a scale, if \a predicted says there is a predictor.
 * If not, SOC2_UNPRED is a value like any other. */
static void encode_soc3_packed(struct wbuf *out, struct rnx2srnx_scratch *scratch,
    const int64_t *seq, const int64_t *obs, int count,
    const struct rnx_rational *scale, int predicted)
{
    struct wbuf gaps, unpred;
    struct soc3_plan plan;
    int64_t *coded = scratch->present_scaled, last = 0;
    int ii, jj, n_coded = 0, n_gaps = 0, n_unpred = 0, gap_end = 0;
    int scaled = scale->num != 1 || scale->den != 1;

    wbuf_init(&gaps);
    wbuf_init(&unpred);
    for (ii = 0; ii < count; ii = jj)
    {
        jj = ii + 1;
        if (seq[ii] == SOC2_ABSENT)
        {
            while (jj < count && seq[jj] == SOC2_ABSENT)
                jj++;
            wbuf_uleb128(&gaps, (uint64_t)(ii - gap_end));
            wbuf_uleb128(&gaps, (uint64_t)(jj - ii - 1));
            gap_end = jj;
            n_gaps++;
        }
        else if (predicted && seq[ii] == SOC2_UNPRED)
        {
            wbuf_sleb128(&unpred, (int64_t)((uint64_t)obs[ii] - (uint64_t)last));
            last = obs[ii];
            n_unpred++;
        }
        else
            coded[n_coded++] = seq[ii];
    }

    soc3_plan(&plan, scratch, coded, n_coded);

    wbuf_uleb128(out, (uint64_t)(plan.form.order | (scaled ? SOC3_SCHEMA_SCALE : 0)
        | (plan.form.filtered ? SOC3_SCHEMA_FILTER : 0)));
    if (scaled)
    {
        wbuf_uleb128(out, (uint64_t)scale->num);
        wbuf_uleb128(out, (uint64_t)scale->den << 1 | scale->even);
    }
    if (plan.form.filtered)
    {
        for (ii = 0; ii < 3; ++ii)
            wbuf_sleb128(out, plan.form.filter.weight[ii]);
        wbuf_uleb128(out, (uint64_t)plan.form.filter.bits);
    }
    wbuf_uleb128(out, (uint64_t)n_gaps);
    if (gaps.used)
        wbuf_append(out, gaps.data, gaps.used);
    if (predicted)
    {
        wbuf_uleb128(out, (uint64_t)n_unpred);
        if (unpred.used)
            wbuf_append(out, unpred.data, unpred.used);
    }
    encode_tans(out, plan.uu, n_coded, plan.choices);
    free(plan.uu);
    free(plan.choices);
    wbuf_free(&gaps);
    wbuf_free(&unpred);
}

/** Write a ULEB128-length-prefixed RLE of \a sym[] over \a n_sym symbols. */
static void wbuf_rle_symbols(struct wbuf *wb, const unsigned char *sym,
    int count, int n_sym)
{
    struct wbuf rle;
    int ii = 0;

    wbuf_init(&rle);
    while (count > 0 && sym[count - 1] == 0)
        count--;
    while (ii < count)
    {
        int run_start = ii;
        while (ii < count && sym[ii] == sym[run_start])
            ii++;
        wbuf_uleb128(&rle, (uint64_t)(ii - run_start - 1) * n_sym + sym[run_start]);
    }
    wbuf_uleb128(wb, rle.used);
    wbuf_append(wb, rle.data, rle.used);
    wbuf_free(&rle);
}

/** Write a SOC2 or SOC3 chunk (as g_format says) for one (satellite,
 * signal) pair, using the planned
 * predictor and SSI reference only where they make the chunk smaller.
 * Returns the offset (within \a mm) where the chunk starts.
 */
static size_t write_soc_chunk(struct mmbuf *mm,
    struct rnx2srnx_scratch *scratch,
    const struct rinex_data *data,
    const struct rinex_satellite_data *sv, int sig_idx,
    const struct rinex_system_data *p_sys,
    const struct soc2_plan *plan, const int64_t *t7,
    const char *filename)
{
    static const struct soc2_pred none = {.den = 1};
    struct wbuf payload, packed[2];
    const struct soc2_pred *pred[2];
    char obs_name[8];
    const int64_t *obs_arr;
    const char *lli_arr, *ssi_arr;
    unsigned char *sym;
    size_t offset, ssi_plain, ssi_pred = SIZE_MAX, cost[2];
    int obs_count, ii, jj, bad, n_cand, best, ssi_ref = 0, n_resid, coded[2];
    const int soc3 = g_format == FORMAT_SOC3;
    const int kind_bits = soc3 ? 3 : 2; /* in the mode value */
    const struct rnx_rational scale = plan->scale;
    int64_t obs_gcd = 1, *steps = NULL;

    if (sv->start[sig_idx] < 0)
        return 0;
    obs_arr = data->obs + sv->start[sig_idx];
    lli_arr = data->lli + sv->start[sig_idx];
    ssi_arr = data->ssi + sv->start[sig_idx];
    obs_count = sv->obs_used;
    scratch_reserve(scratch, (size_t)obs_count);

    memset(obs_name, 0, 8);
    memcpy(obs_name, sv->id, 3);
    memcpy(obs_name + 4, p_sys->obs[sig_idx], 3);

    if (soc3)
    {
        /* Code counts of steps, as if they were the observations. */
        steps = xrealloc(NULL, (size_t)obs_count * sizeof *steps);
        soc3_steps(steps, obs_arr, obs_count, &scale);
        obs_arr = steps;
    }
    else
        obs_gcd = scale.num;

    /* SSI coding: plain, or against the planned S observation. */
    sym = (unsigned char *)xrealloc(NULL, (size_t)obs_count);
    bad = soc2_ssi_symbols(sym, ssi_arr, NULL, obs_count);
    if (bad >= 0)
    {
        fail_and_exit("%s: %s_%s SSI byte 0x%02X not in alphabet (%d/%d)",
            filename, obs_name, obs_name + 4, (unsigned char)ssi_arr[bad],
            bad, obs_count);
    }
    ssi_plain = 1 + rle_symbols_bytes(sym, obs_count, 11);
    if (plan->s_ref >= 0)
    {
        soc2_ssi_symbols(sym, ssi_arr, data->obs + sv->start[plan->s_ref], obs_count);
        ssi_pred = (size_t)uleb128_len(((uint64_t)plan->s_ref + 1) << kind_bits)
            + rle_symbols_bytes(sym, obs_count, 12);
        if (ssi_pred < ssi_plain)
            ssi_ref = plan->s_ref + 1;
    }

    /* Code the values without and (if planned) with the predictor, and
     * keep the smaller.  With --pred-margin, a coding whose estimate is
     * clearly worse than the other's is not coded at all. */
    pred[0] = &none;
    pred[1] = &plan->pred;
    n_cand = plan->pred.kind != SRNX_PRED_NONE ? 2 : 1;
    for (ii = 0; ii < n_cand; ++ii)
    {
        struct soc2_pred calc = *pred[ii];
        coded[ii] = 1;
        if (soc3 && ii && !soc3_scale_pred(&calc, pred[ii], &scale))
        {
            n_cand = 1;
            break;
        }
        n_resid = soc2_build_seq(scratch->seq + (size_t)ii * scratch->cap,
            obs_arr, obs_count, obs_gcd, &calc,
            ii && pred[ii]->kind != SRNX_PRED_CLOCK
                ? data->obs + sv->start[pred[ii]->ref] : NULL, t7);
        /* The predictor is unusable if a residual looks like a marker. */
        for (jj = 0; ii && jj < obs_count; ++jj)
            n_resid -= scratch->seq[scratch->cap + (size_t)jj] > SOC2_UNPRED;
        if (ii && n_resid)
        {
            n_cand = 1;
            break;
        }
    }
    if (n_cand == 2 && g_pred_margin >= 0)
    {
        double est[2];
        for (ii = 0; ii < 2; ++ii)
            est[ii] = soc2_estimate(scratch->present_scaled,
                scratch->delta_matrix, scratch->filtered,
                scratch->seq + (size_t)ii * scratch->cap,
                obs_arr, obs_count, obs_gcd) + soc2_pred_bytes(pred[ii]);
        if (est[1] < est[0] * (1 - g_pred_margin))
            coded[0] = 0;
        else if (est[0] < est[1] * (1 - g_pred_margin))
            coded[1] = 0;
    }
    best = -1;
    for (ii = 0; ii < n_cand; ++ii)
    {
        wbuf_init(&packed[ii]);
        if (!coded[ii])
            continue;
        if (soc3)
            encode_soc3_packed(&packed[ii], scratch,
                scratch->seq + (size_t)ii * scratch->cap, obs_arr, obs_count,
                &scale, ii);
        else
            encode_soc2_packed(&packed[ii], scratch,
                scratch->seq + (size_t)ii * scratch->cap, obs_arr, obs_count,
                obs_gcd, ii);
        cost[ii] = soc2_pred_bytes(pred[ii]) + packed[ii].used;
        if (best < 0 || cost[ii] < cost[best])
            best = ii;
    }

    wbuf_init(&payload);
    wbuf_append(&payload, obs_name, 8);
    wbuf_uleb128(&payload, obs_count - 1);
    rle_encode_indicators(&payload, lli_arr, obs_count, filename, "LLI", obs_name);
    wbuf_uleb128(&payload, (uint64_t)ssi_ref << kind_bits
        | (uint64_t)pred[best]->kind);
    if (ssi_ref)
        wbuf_rle_symbols(&payload, sym, obs_count, 12);
    else
    {
        soc2_ssi_symbols(sym, ssi_arr, NULL, obs_count);
        wbuf_rle_symbols(&payload, sym, obs_count, 11);
    }
    if (pred[best]->kind != SRNX_PRED_NONE && pred[best]->kind != SRNX_PRED_CLOCK)
    {
        wbuf_uleb128(&payload, (uint64_t)pred[best]->ref);
        wbuf_sleb128(&payload, pred[best]->num);
        wbuf_uleb128(&payload, pred[best]->den);
        if (pred[best]->kind != SRNX_PRED_VALUE)
        {
            wbuf_uleb128(&payload, (uint64_t)pred[best]->stencil);
            wbuf_uleb128(&payload, pred[best]->max_span);
        }
    }
    if (pred[best]->kind >= SRNX_PRED_CLOCK)
    {
        wbuf_uleb128(&payload, (uint64_t)pred[best]->clock);
        wbuf_sleb128(&payload, pred[best]->clock_num);
        wbuf_uleb128(&payload, pred[best]->clock_den);
    }
    wbuf_append(&payload, packed[best].data, packed[best].used);

    offset = mm->used;
    write_chunk(mm, soc3 ? "SOC3" : "SOC2", payload.data, payload.used);
    wbuf_free(&payload);
    for (ii = 0; ii < n_cand; ++ii)
        wbuf_free(&packed[ii]);
    free(sym);
    free(steps);
    return offset;
}

/* ---- Receiver clock columns ----
 *
 * Errors of the receiver's clock affect all of its carrier phases alike,
 * in proportion to their frequencies, and all of its Doppler.  An RCLK
 * chunk holds an estimate of each, for every epoch in the file, which the
 * signals that no other signal predicts can use as their predictor.  Only
 * the unpredictable part matters: delta coding removes anything smooth
 * from a signal, so the estimates may differ from the true clock error by
 * something smooth.
 */

/* Columns of the RCLK chunk, both for CLOCK_FREQ_HZ: thousandths of a
 * cycle, and of a hertz. */
#define CLOCK_PHASE 0
#define CLOCK_DOPPLER 1
#define CLOCK_N_COLUMNS 2
#define CLOCK_FREQ_HZ 1575420000

/* Fewest satellites that say anything about the clock at an epoch. */
#define CLOCK_MIN_SATS 3

/* Values beyond this are not used to estimate a clock column, and columns
 * may not reach beyond it. */
#define CLOCK_LIMIT ((int64_t)1 << 50)

/* A satellite's noise near one epoch is averaged with this many values of its
 * noise over the whole file, because there may be few values nearby. */
#define CLOCK_NOISE_PRIOR 10

/* Distances from the mean count as at most this when finding noise, so that
 * weights are never zero. */
#define CLOCK_MAX_NOISE ((int64_t)1 << 21)

/* What is planned for the signals of one satellite. */
struct sv_plan
{
    const struct rinex_satellite_data *sv;
    const struct rinex_system_data *p_sys;
    struct soc2_plan *plans; /* p_sys->n_obs entries */
    int64_t *t7;             /* sv->obs_used entries */
    int64_t *clock[CLOCK_N_COLUMNS]; /* the columns, if used, at t7[] */
};

static void free_sv_plans(struct sv_plan *svp, int count)
{
    int ii, jj;

    for (ii = 0; svp && ii < count; ++ii)
    {
        free(svp[ii].plans);
        free(svp[ii].t7);
        for (jj = 0; jj < CLOCK_N_COLUMNS; ++jj)
            free(svp[ii].clock[jj]);
    }
    free(svp);
}

/** Plans SOC2 coding for every satellite that has observations, in the
 * order that they are written.  Returns NULL if out of memory. */
static struct sv_plan *plan_satellites(const struct rinex_data *data,
    const signed char glo_chan[100], int epo2, int *p_count)
{
    struct sv_plan *svp;
    int sys_idx, sv_idx, count = 0;

    for (sys_idx = 0; sys_idx < 32; ++sys_idx)
        if (data->sys[sys_idx].n_obs > 0)
            count += data->sys[sys_idx].sv.end - data->sys[sys_idx].sv.start;
    svp = calloc((size_t)count + 1, sizeof *svp);
    if (!svp)
        return NULL;

    count = 0;
    for (sys_idx = 0; sys_idx < 32; ++sys_idx)
    {
        const struct rinex_system_data *p_sys = &data->sys[sys_idx];

        if (p_sys->n_obs <= 0)
            continue;
        for (sv_idx = p_sys->sv.start; sv_idx < p_sys->sv.end; ++sv_idx)
        {
            const struct rinex_satellite_data *sv = data->sv[sv_idx];
            struct sv_plan *plan = &svp[count];

            if (!sv || sv->obs_used <= 0)
                continue;
            count++;
            plan->sv = sv;
            plan->p_sys = p_sys;
            plan->plans = calloc((size_t)p_sys->n_obs, sizeof *plan->plans);
            plan->t7 = calloc((size_t)sv->obs_used, sizeof *plan->t7);
            if (!plan->plans || !plan->t7
                || soc2_plan_sv(data, sv, p_sys, glo_chan, epo2, plan->t7,
                    plan->plans) != 0)
            {
                free_sv_plans(svp, count);
                return NULL;
            }
        }
    }
    *p_count = count;
    return svp;
}

static int compare_i64(const void *aa, const void *bb)
{
    int64_t va = *(const int64_t *)aa, vb = *(const int64_t *)bb;
    return (va > vb) - (va < vb);
}

/** Nonzero if signal \a obs_idx of \a plan can use clock column \a column. */
static int clock_applies(const struct sv_plan *plan, int obs_idx, int column)
{
    const struct soc2_plan *sp = &plan->plans[obs_idx];

    if (plan->sv->start[obs_idx] < 0 || !sp->freq)
        return 0;
    return column == CLOCK_PHASE
        ? plan->p_sys->obs[obs_idx][0] == 'L' && sp->pred.kind == SRNX_PRED_NONE
        : sp->pred.kind == SRNX_PRED_RATE;
}

/** Returns the signal of \a plan to estimate clock column \a column from, or
 * -1 if there is none.  For Doppler, that is one on the band of the reference
 * phase if possible: receivers often measure both well for the same band. */
static int clock_source(const struct sv_plan *plan, int column)
{
    int jj, best = -1;

    for (jj = 0; jj < plan->p_sys->n_obs; ++jj)
    {
        int phase = plan->plans[jj].phase;

        if (column == CLOCK_DOPPLER)
        {
            if (plan->sv->start[jj] < 0 || plan->p_sys->obs[jj][0] != 'D'
                || !plan->plans[jj].freq || phase < 0)
                continue;
            if (plan->p_sys->obs[jj][1] == plan->p_sys->obs[phase][1])
                return jj;
        }
        else if (!clock_applies(plan, jj, column))
            continue;
        if (best < 0)
            best = jj;
    }
    return best;
}

/** Estimates a clock column.
 *
 * \a vals[] has a value for each epoch of each satellite, one satellite
 * after another, or INT64_MIN: changes of its signal that the clock could
 * explain, in the column's units.  \a when[] has the epoch of each, and
 * satellite \a ss has the entries from \a first[ss] up to \a first[ss + 1].
 * \a half is half the number of epochs over which a satellite's own part
 * of the changes is averaged.
 *
 * This finds what is common to the satellites at each epoch: the mean of
 * their changes, less each satellite's own smooth part, without outliers
 * such as cycle slips.  Each satellite's weight is the inverse square of its
 * recent noise, because those near the horizon are much noisier than others.
 * Only integers are used, so that every build writes the same bytes.
 *
 * Writes the common part to \a common[], and to \a *p_spread the typical
 * distance of a satellite from it.
 * Returns the mean number of satellites used, or -1 if out of memory. */
static int estimate_common(const int64_t *vals, const int *when,
    const size_t *first, int n_sats, int n_epochs, int half,
    int64_t *common, int64_t *p_spread)
{
    size_t total = first[n_sats], *row, *order, pos, used = 0;
    int64_t *own, *weight, *away, *sorted;
    int ii, ee, ss, round, rows = 0;
    char *good;

    row = calloc((size_t)n_epochs + 2, sizeof *row);
    order = malloc((total + 1) * sizeof *order);
    own = calloc(total + 1, sizeof *own);
    weight = malloc((total + 1) * sizeof *weight);
    away = malloc((total + 1) * sizeof *away);
    sorted = malloc((2 * (size_t)n_sats + (size_t)n_epochs + 1) * sizeof *sorted);
    good = malloc(total + 1);
    if (!row || !order || !own || !weight || !away || !sorted || !good)
    {
        rows = -1;
        goto done;
    }

    /* List the values of each epoch. */
    for (pos = 0; pos < total; ++pos)
        if (vals[pos] != INT64_MIN)
            row[when[pos] + 2]++;
    for (ee = 0; ee < n_epochs; ++ee)
        row[ee + 2] += row[ee + 1];
    for (pos = 0; pos < total; ++pos)
        if (vals[pos] != INT64_MIN)
            order[row[when[pos] + 1]++] = pos;

    for (pos = 0; pos < total; ++pos)
        weight[pos] = 1;

    /* The first two rounds improve the satellites' own parts and weights. */
    for (round = 0; round < 3; ++round)
    {
        int64_t *spreads = sorted + 2 * n_sats;

        memset(good, 0, total + 1);
        rows = 0;
        used = 0;
        for (ee = 0; ee < n_epochs; ++ee)
        {
            int count = (int)(row[ee + 1] - row[ee]), n_good = 0;
            int64_t median, spread, limit, sum_weights = 0;
            __int128 acc = 0;

            common[ee] = 0;
            if (count < CLOCK_MIN_SATS)
                continue;
            for (ii = 0; ii < count; ++ii)
                sorted[ii] = vals[order[row[ee] + ii]] - own[order[row[ee] + ii]];
            qsort(sorted, (size_t)count, sizeof *sorted, compare_i64);
            median = sorted[count / 2];
            for (ii = 0; ii < count; ++ii)
                sorted[ii] = llabs(sorted[ii] - median);
            qsort(sorted, (size_t)count, sizeof *sorted, compare_i64);
            spread = sorted[count / 2];
            /* Noisy satellites do little harm, because of their weights. */
            limit = 10 * spread + 10;
            for (ii = 0; ii < count; ++ii)
            {
                pos = order[row[ee] + ii];
                if (llabs(vals[pos] - own[pos] - median) > limit)
                    continue;
                good[pos] = 1;
                acc += (__int128)(vals[pos] - own[pos] - median) * weight[pos];
                sum_weights += weight[pos];
                n_good++;
            }
            common[ee] = median + rnx_rdiv128(acc, sum_weights);
            spreads[rows++] = spread;
            used += (size_t)n_good;
        }
        if (rows == 0)
            break;
        qsort(spreads, (size_t)rows, sizeof *spreads, compare_i64);
        *p_spread = spreads[rows / 2];

        /* Average each satellite's own part over nearby epochs, and then its
         * distance from the mean without that part, which is not noise. */
        for (ss = 0; ss < n_sats; ++ss)
        {
            size_t end = first[ss + 1], lo = first[ss], hi = first[ss];
            int64_t acc = 0, size = 0, usual = CLOCK_MAX_NOISE;
            int n_good = 0;

            for (pos = first[ss]; pos < end; ++pos)
            {
                for (; hi < end && when[hi] <= when[pos] + half; ++hi)
                    if (good[hi])
                    {
                        acc += vals[hi] - common[when[hi]];
                        n_good++;
                    }
                for (; when[lo] < when[pos] - half; ++lo)
                    if (good[lo])
                    {
                        acc -= vals[lo] - common[when[lo]];
                        n_good--;
                    }
                own[pos] = n_good ? rnx_rdiv128(acc, n_good) : 0;
            }

            n_good = 0;
            for (pos = first[ss]; pos < end; ++pos)
            {
                if (!good[pos])
                    continue;
                away[pos] = llabs(vals[pos] - own[pos] - common[when[pos]]);
                if (away[pos] > CLOCK_MAX_NOISE)
                    away[pos] = CLOCK_MAX_NOISE;
                size += away[pos];
                n_good++;
            }
            /* Noise is in units of 1/16 from here on. */
            usual = 16 * (n_good ? size : usual) / (n_good ? n_good : 1);

            lo = hi = first[ss];
            size = 0;
            n_good = 0;
            for (pos = first[ss]; pos < end; ++pos)
            {
                int64_t noise;

                for (; hi < end && when[hi] <= when[pos] + half; ++hi)
                    if (good[hi])
                    {
                        size += away[hi];
                        n_good++;
                    }
                for (; when[lo] < when[pos] - half; ++lo)
                    if (good[lo])
                    {
                        size -= away[lo];
                        n_good--;
                    }
                /* The last two terms limit the weight of a satellite that is
                 * near the mean by chance, or because the mean follows it. */
                noise = (16 * size + CLOCK_NOISE_PRIOR * usual)
                    / (n_good + CLOCK_NOISE_PRIOR) + usual / 10 + 8;
                weight[pos] = ((int64_t)1 << 60) / (noise * noise);
            }
        }
    }

done:
    free(row);
    free(order);
    free(own);
    free(weight);
    free(away);
    free(sorted);
    free(good);
    return rows > 0 ? (int)(used / (size_t)rows) : rows;
}

/** Fills \a vals[] for estimate_common() with satellite \a plan's part of
 * clock column \a column, given its values \a obs[] for signal \a obs_idx.
 * \a seq[] is scratch space. */
static void clock_changes(const struct rinex_data *data,
    const struct sv_plan *plan, int obs_idx, int column, const int *when,
    int64_t *seq, int64_t *vals)
{
    const struct soc2_plan *sp = &plan->plans[obs_idx];
    const int64_t *obs = data->obs + plan->sv->start[obs_idx], *ref_vals = NULL;
    const int64_t *t7 = plan->t7;
    int count = plan->sv->obs_used, kk;
    struct soc2_pred pred = {.den = 1};

    if (column == CLOCK_DOPPLER)
    {
        soc2_from_phase(&pred, 'D', sp->freq, sp->phase,
            plan->plans[sp->phase].freq, RNX_TICKS_PER_SEC_E12);
        ref_vals = data->obs + plan->sv->start[sp->phase];
    }
    soc2_build_seq(seq, obs, count, 1, &pred, ref_vals, t7);
    for (kk = 0; kk < count; ++kk)
    {
        if (seq[kk] <= SOC2_UNPRED || llabs(seq[kk]) > CLOCK_LIMIT)
            seq[kk] = INT64_MIN;
        else
            seq[kk] = rnx_rdiv128((__int128)seq[kk] * CLOCK_FREQ_HZ, sp->freq);
    }
    for (kk = 0; kk < count; ++kk)
    {
        vals[kk] = INT64_MIN;
        if (column == CLOCK_DOPPLER)
            vals[kk] = seq[kk];
        else if (kk >= 3 && when[kk] - when[kk - 3] == 3
            && t7[kk] - t7[kk - 1] == t7[kk - 1] - t7[kk - 2]
            && t7[kk] - t7[kk - 1] == t7[kk - 2] - t7[kk - 3]
            && seq[kk] != INT64_MIN && seq[kk - 1] != INT64_MIN
            && seq[kk - 2] != INT64_MIN && seq[kk - 3] != INT64_MIN)
        {
            vals[kk] = seq[kk] - seq[kk - 3] - 3 * (seq[kk - 1] - seq[kk - 2]);
        }
    }
}

/** Estimates clock column \a column into \a values[], one for each epoch.
 * Returns the step (scale) of its values, 0 if there is no such column, or
 * -1 if out of memory. */
static int64_t estimate_clock(const struct rinex_data *data,
    const struct sv_plan *svp, int n_svp, int column, int *p_sats,
    int users, int64_t *values)
{
    size_t *first, total = 0;
    int64_t *vals, *seq, spread = 0, step = -1, limit, interval = 0;
    int *when, n_epochs = data->epoch_used, n_sats = 0, sats, ii, jj, kk, ee, half;

    for (ii = 0; ii < n_svp; ++ii)
        total += (size_t)svp[ii].sv->obs_used;
    first = calloc((size_t)n_svp + 1, sizeof *first);
    vals = malloc((total + 1) * sizeof *vals);
    seq = malloc((total + 1) * sizeof *seq);
    when = malloc((total + 1) * sizeof *when);
    if (!first || !vals || !seq || !when)
        goto done;

    for (ii = 0; ii < n_svp; ++ii)
    {
        const struct rinex_satellite_data *sv = svp[ii].sv;
        size_t pos = first[n_sats];

        jj = clock_source(&svp[ii], column);
        if (jj < 0)
            continue;
        for (kk = 0; kk < sv->when_used; ++kk)
            for (ee = sv->when[kk].start; ee < sv->when[kk].end; ++ee)
                when[pos++] = ee;
        clock_changes(data, &svp[ii], jj, column, when + first[n_sats], seq,
            vals + first[n_sats]);
        first[++n_sats] = pos;
    }

    /* Average a satellite's own changes over about four minutes on either
     * side: its acceleration hardly changes in that time. */
    if (n_epochs > 1)
    {
        interval = (rnx_epoch_time_e7(&data->epoch[n_epochs - 1])
            - rnx_epoch_time_e7(&data->epoch[0])) / (n_epochs - 1);
    }
    half = interval > 0 && interval < 60 * RNX_TICKS_PER_SEC_E7
        ? (int)(240 * RNX_TICKS_PER_SEC_E7 / interval) : 4;
    half = half > 240 ? 240 : half;
    sats = estimate_common(vals, when, first, n_sats, n_epochs, half, values, &spread);
    step = sats <= 0 ? sats : 1;
    if (step <= 0)
        goto done;
    *p_sats = sats;
    if (users == 0)
        users = sats;

    /* The phase changes were third differences, so undo that. */
    if (column == CLOCK_PHASE)
    {
        int64_t rate = 0, accel = 0, level = 0;
        for (ee = 0; ee < n_epochs; ++ee)
        {
            if (llabs(values[ee]) > CLOCK_LIMIT)
                break;
            accel += values[ee];
            rate += accel;
            level += rate;
            if (llabs(accel) > CLOCK_LIMIT || llabs(rate) > CLOCK_LIMIT
                || llabs(level) > CLOCK_LIMIT)
                break;
            values[ee] = level;
        }
        if (ee < n_epochs)
        {
            step = 0;
            goto done;
        }
    }

    /* Rounding the column to steps adds error to every satellite that uses
     * it, but saves bits in the column.  The best step balances the two:
     * the error's variance is step^2 / 12, times 20 in third differences,
     * and a satellite's standard deviation is about 1.5 times the spread. */
    spread = spread > 1000000 ? 1000000 : spread;
    limit = spread * spread * 27 / (column == CLOCK_PHASE ? 20 : 1)
        / (users > 1 ? users - 1 : 1);
    while (step < 1000000 && (step + 1) * (step + 1) <= limit)
        step++;
    for (ee = 0; ee < n_epochs; ++ee)
        values[ee] = rnx_rdiv128(values[ee], step) * step;

done:
    free(first);
    free(vals);
    free(seq);
    free(when);
    return step;
}

/** Copies clock column \a values[] at the epochs of satellite \a sv. */
static int64_t *clock_at_satellite(const struct rinex_satellite_data *sv,
    const int64_t *values)
{
    int64_t *res = xrealloc(NULL, (size_t)sv->obs_used * sizeof *res);
    int ii, ee, kk = 0;

    for (ii = 0; ii < sv->when_used; ++ii)
        for (ee = sv->when[ii].start; ee < sv->when[ii].end; ++ee)
            res[kk++] = values[ee];
    return res;
}

/** Plans to use clock column \a column, which is \a values[], as column number
 * \a index of the RCLK chunk, for each signal in \a svp[] that is smaller with
 * it.  \a old[] receives the predictors that this replaced, or their kind is -1
 * for other signals.  \a *p_users receives the mean number of signals that use
 * the column at each epoch.
 * Returns the estimated number of bytes saved. */
static double use_clock(const struct rinex_data *data, struct sv_plan *svp,
    int n_svp, int column, int index, const int64_t *values,
    struct soc2_pred *old, int *p_users)
{
    /* RCLK is only in files with SOC3 and EPO2. */
    const int64_t ticks = RNX_TICKS_PER_SEC_E12;
    int64_t *work = NULL, used = 0;
    double saved = 0;
    int ii, jj;

    for (ii = 0; ii < n_svp; ++ii)
    {
        struct sv_plan *plan = &svp[ii];

        free(plan->clock[column]);
        plan->clock[column] = clock_at_satellite(plan->sv, values);
        work = xrealloc(work, 12 * (size_t)plan->sv->obs_used * sizeof *work);
        for (jj = 0; jj < plan->p_sys->n_obs; ++jj, ++old)
        {
            struct soc2_plan *sp = &plan->plans[jj];
            struct soc2_pred pred = sp->pred;
            int64_t div = gcd(sp->freq, CLOCK_FREQ_HZ);
            double before, after;

            old->kind = -1;
            /* A Doppler that was to be predicted from another may be smaller
             * with the carrier phase and clock together. */
            if (column == CLOCK_DOPPLER && sp->pred.kind == SRNX_PRED_VALUE
                && plan->p_sys->obs[jj][0] == 'D' && sp->freq && sp->phase >= 0)
                soc2_from_phase(&pred, 'D', sp->freq, sp->phase,
                    plan->plans[sp->phase].freq, ticks);
            else if (!clock_applies(plan, jj, column))
                continue;
            pred.kind = column == CLOCK_PHASE ? SRNX_PRED_CLOCK
                : SRNX_PRED_RATE_CLOCK;
            pred.clock = index;
            pred.clock_num = sp->freq / div;
            pred.clock_den = (uint64_t)(CLOCK_FREQ_HZ / div);
            pred.clock_vals = plan->clock[column];
            before = soc2_signal_bytes(work, data, plan->sv, jj, &sp->scale,
                &sp->pred, plan->t7);
            after = soc2_signal_bytes(work, data, plan->sv, jj, &sp->scale,
                &pred, plan->t7);
            if (after >= before)
                continue;
            saved += before - after;
            used += plan->sv->obs_used;
            *old = sp->pred;
            sp->pred = pred;
        }
    }
    free(work);
    *p_users = (int)(used / data->epoch_used);
    return saved;
}

/** Undoes what use_clock() did to the predictors in \a svp[]. */
static void unuse_clock(struct sv_plan *svp, int n_svp, const struct soc2_pred *old)
{
    int ii, jj;

    for (ii = 0; ii < n_svp; ++ii)
        for (jj = 0; jj < svp[ii].p_sys->n_obs; ++jj, ++old)
            if (old->kind >= 0)
                svp[ii].plans[jj].pred = *old;
}

/** Estimates the receiver clock columns, and writes those that save more
 * than they cost in an RCLK chunk, updating the plans in \a svp[] to use
 * them. */
static void write_rclk_chunk(struct mmbuf *mm, struct rnx2srnx_scratch *scratch,
    const struct rinex_data *data, struct sv_plan *svp, int n_svp)
{
    struct wbuf payload, columns, packed;
    struct rnx_rational scale = { 1, 1, 0 };
    struct soc2_pred *old;
    int64_t *values, *scaled, step;
    size_t n_signals = 0;
    int column, n_columns = 0, ii, ee;

    if (data->epoch_used <= 0)
        return;
    for (ii = 0; ii < n_svp; ++ii)
        n_signals += (size_t)svp[ii].p_sys->n_obs;
    old = xrealloc(NULL, (n_signals + 1) * sizeof *old);
    values = xrealloc(NULL, 2 * (size_t)data->epoch_used * sizeof *values);
    scaled = values + data->epoch_used;
    wbuf_init(&columns);
    for (column = 0; column < CLOCK_N_COLUMNS; ++column)
    {
        double saved;
        int users, sats;

        step = estimate_clock(data, svp, n_svp, column, &sats, 0, values);
        if (step < 0)
            fail_and_exit("Out of memory");
        if (step == 0)
            continue;
        saved = use_clock(data, svp, n_svp, column, n_columns, values, old, &users);
        /* If satellites have several signals that use this column, it is worth
         * a finer step. */
        if (users > sats + sats / 2)
        {
            unuse_clock(svp, n_svp, old);
            step = estimate_clock(data, svp, n_svp, column, &sats, users, values);
            if (step <= 0)
                fail_and_exit("Out of memory");
            saved = use_clock(data, svp, n_svp, column, n_columns, values, old,
                &users);
        }

        for (ee = 0; ee < data->epoch_used; ++ee)
            scaled[ee] = values[ee] / step;
        scratch_reserve(scratch, (size_t)data->epoch_used);
        wbuf_init(&packed);
        scale.num = step;
        encode_soc3_packed(&packed, scratch, scaled, NULL, data->epoch_used,
            &scale, 0);
        if (saved > (double)packed.used)
        {
            wbuf_uleb128(&columns, packed.used);
            wbuf_append(&columns, packed.data, packed.used);
            n_columns++;
        }
        else
            unuse_clock(svp, n_svp, old);
        wbuf_free(&packed);
    }

    if (n_columns > 0)
    {
        wbuf_init(&payload);
        wbuf_uleb128(&payload, (uint64_t)n_columns - 1);
        wbuf_append(&payload, columns.data, columns.used);
        write_chunk(mm, "RCLK", payload.data, payload.used);
        wbuf_free(&payload);
    }
    wbuf_free(&columns);
    free(values);
    free(old);
}

/* ---- Write SATE chunk ---- */

static size_t write_sate_chunk(struct mmbuf *mm,
    const struct rinex_satellite_data *sv,
    int n_obs, const size_t *socd_offsets, size_t sate_file_pos)
{
    struct wbuf payload;
    size_t offset;
    int ii, prev_end;

    wbuf_init(&payload);

    /* Satellite name + '\0'. */
    wbuf_append(&payload, sv->id, 4);

    /* SLEB128 file offsets for each signal's SOCD chunk,
     * relative to the start of this SATE chunk's FOURCC.
     */
    for (ii = 0; ii < n_obs; ++ii)
    {
        if (socd_offsets[ii] == 0)
            wbuf_sleb128(&payload, 0);
        else
            wbuf_sleb128(&payload, (int64_t)socd_offsets[ii] - (int64_t)sate_file_pos);
    }

    /* Epoch presence RLE. */
    wbuf_uleb128(&payload, sv->when_used - 1);
    prev_end = 0;
    for (ii = 0; ii < sv->when_used; ++ii)
    {
        int absent = sv->when[ii].start - prev_end;
        int present = sv->when[ii].end - sv->when[ii].start;
        wbuf_uleb128(&payload, absent);
        wbuf_uleb128(&payload, present - 1);
        prev_end = sv->when[ii].end;
    }

    offset = mm->used;
    write_chunk(mm, "SATE", payload.data, payload.used);
    wbuf_free(&payload);
    return offset;
}

/* ---- Write EPOC or EPO2 chunk ---- */

/** Writes the epochs of \a data as an EPO2 chunk if \a epo2, else EPOC.
 * \returns The chunk's offset.
 */
static size_t write_epoc_chunk(struct mmbuf *mm, const struct rinex_data *data,
    int epo2)
{
    const char *fourcc = epo2 ? "EPO2" : "EPOC";
    struct wbuf payload;
    struct epoch_span span;
    size_t offset;
    int ii, span_start;

    wbuf_init(&payload);

    /* ULEB128 count of epochs. */
    wbuf_uleb128(&payload, data->epoch_used);

    if (data->epoch_used == 0)
    {
        offset = mm->used;
        write_chunk(mm, fourcc, payload.data, payload.used);
        wbuf_free(&payload);
        return offset;
    }

    /* Build epoch spans: interval, count-minus-1, date, time of day. */
    for (span_start = 0; span_start < data->epoch_used; span_start += span.count)
    {
        next_epoch_span(data, span_start, epo2, &span);
        wbuf_sleb128(&payload, span.interval);
        wbuf_uleb128(&payload, span.count - 1);
        wbuf_uleb128(&payload, span.date);
        wbuf_uleb128(&payload, span.time);
    }

    /* RLE-encode receiver clock offsets.
     * Trailing zeros may be omitted, unless a list of flag-1 epochs
     * follows.
     */
    {
        int last_nonzero = data->epoch_used;
        int restart = next_restart(data, 0);
        while (restart == data->epoch_used && last_nonzero > 0
            && data->epoch[last_nonzero - 1].clock_offset == 0)
            last_nonzero--;

        ii = 0;
        while (ii < last_nonzero)
        {
            int64_t val = data->epoch[ii].clock_offset;
            int run = 1;
            while (ii + run < last_nonzero
                && data->epoch[ii + run].clock_offset == val)
                run++;
            wbuf_sleb128(&payload, val);
            wbuf_uleb128(&payload, run - 1);
            ii += run;
        }

        /* List flag-1 epochs by the number of epochs before each one. */
        for (ii = 0; restart < data->epoch_used; ii = restart + 1,
            restart = next_restart(data, ii))
        {
            wbuf_uleb128(&payload, (uint64_t)(restart - ii));
        }
    }

    offset = mm->used;
    write_chunk(mm, fourcc, payload.data, payload.used);
    wbuf_free(&payload);
    return offset;
}

/* ---- Write SRNX header ---- */

/** Return a pointer to the start of the RINEX header within \a hdr.
 *
 * CRX (Hatanaka-compressed) files prepend CRINEX-specific lines
 * before the RINEX VERSION / TYPE line.  The SRNX RHDR chunk must
 * contain only the RINEX portion of the header (per the spec), so
 * callers skip any such preamble.
 */
static const char *rinex_header_start(const char *hdr, int len)
{
    const char *p;

    if (len >= 80 && !memcmp(hdr + 60, "RINEX VERSION / TYPE", 20))
        return hdr;

    for (p = memchr(hdr, '\n', (size_t)len); p != NULL; )
    {
        ++p;
        if (hdr + len - p >= 80 && !memcmp(p + 60, "RINEX VERSION / TYPE", 20))
            return p;
        p = memchr(p, '\n', (size_t)(hdr + len - p));
    }

    return hdr;
}

/** Writes the SRNX header chunk, for version \a major.\a minor. Returns
 * the offset (within \a mm) of the SDIR-offset field for later patching.
 */
static size_t write_srnx_header(struct mmbuf *mm, int major, int minor)
{
    char payload[SRNX_PAYLOAD_SIZE];
    struct wbuf tmp;
    size_t chunk_start, sdir_field_offset;
    char hdr[5];
    int hdr_len;

    memset(payload, 0, sizeof payload);

    /* Build payload into a fixed-size buffer.
     * Fields: major=<major>, minor=<minor>, chunk_digest=<g_chunk_digest_id>,
     * file_digest=<g_file_digest_id>, sdir_offset=0 and adir_offset=0
     * (patched later), padding.
     */
    wbuf_init(&tmp);
    wbuf_uleb128(&tmp, (uint64_t)major); /* 2 with EPO2, else 1 */
    wbuf_uleb128(&tmp, (uint64_t)minor); /* 1 for SOC2 without EPO2, else 0 */
    wbuf_uleb128(&tmp, (uint64_t)g_chunk_digest_id); /* chunk digest */
    wbuf_uleb128(&tmp, (uint64_t)g_file_digest_id); /* file digest */
    /* sdir_offset starts here; leave as zeros for patching */
    if (tmp.used > SRNX_PAYLOAD_SIZE)
    {
        fail_and_exit("SRNX payload overflow");
    }
    memcpy(payload, tmp.data, tmp.used);

    /* Build FOURCC + ULEB128(16) header. */
    memcpy(hdr, "SRNX", 4);
    hdr[4] = (char)SRNX_PAYLOAD_SIZE; /* ULEB128(16) is a single byte 0x10 */
    hdr_len = 5;

    chunk_start = mm->used;
    mm_append(mm, hdr, hdr_len);
    /* sdir_field_offset points to where the sdir_offset ULEB128 will go:
     * the byte immediately after major/minor/chunk_digest/file_digest. */
    sdir_field_offset = chunk_start + hdr_len + tmp.used;
    mm_append(mm, payload, SRNX_PAYLOAD_SIZE);
    write_chunk_digest(mm, chunk_start);

    wbuf_free(&tmp);
    return sdir_field_offset;
}

/* ---- Write SDIR chunk ---- */

/* ---- Write EVTF chunks ---- */

/** Write one EVTF chunk per special event.
 * Returns the offset of the first EVTF chunk, or 0 if there are none.
 */
static size_t write_evtf_chunks(struct mmbuf *mm, const struct rinex_data *data)
{
    size_t first_offset = 0;
    int ii;

    for (ii = 0; ii < data->event_used; ++ii)
    {
        struct wbuf payload;
        size_t offset;

        wbuf_init(&payload);
        wbuf_uleb128(&payload, (uint64_t)data->event[ii].epoch_index);
        wbuf_append(&payload, data->event[ii].text, data->event[ii].text_len);

        offset = mm->used;
        write_chunk(mm, "EVTF", payload.data, payload.used);
        wbuf_free(&payload);

        if (ii == 0)
            first_offset = offset;
    }

    return first_offset;
}

static size_t write_sdir_chunk(struct mmbuf *mm, size_t epoc_offset,
    size_t evtf_offset, const struct sdir_entry *entries, int n_entries)
{
    struct wbuf payload;
    size_t offset;
    int ii;

    wbuf_init(&payload);
    wbuf_uleb128(&payload, epoc_offset);
    wbuf_uleb128(&payload, evtf_offset);

    for (ii = 0; ii < n_entries; ++ii)
    {
        wbuf_append(&payload, entries[ii].name, 3);
        wbuf_uleb128(&payload, entries[ii].sate_offset);
    }

    offset = mm->used;
    write_chunk(mm, "SDIR", payload.data, payload.used);
    wbuf_free(&payload);
    return offset;
}

/* ---- Write auxiliary chunks ---- */

/** Writes auxiliary chunks, setting \a offset[ii] to the offset of each. */
static void write_aux_chunks(struct mmbuf *mm, const struct aux_chunk *aux,
    int n_aux, size_t *offset)
{
    int ii;

    for (ii = 0; ii < n_aux; ++ii)
    {
        offset[ii] = mm->used;
        if (aux[ii].whole)
            mm_append(mm, aux[ii].data, aux[ii].len);
        else
            write_chunk(mm, aux[ii].fourcc, aux[ii].data, aux[ii].len);
    }
}

/** Writes an ADIR chunk for the chunks from write_aux_chunks().
 * \returns The offset of the ADIR chunk, or 0 if there are no others.
 */
static size_t write_adir_chunk(struct mmbuf *mm, const struct aux_chunk *aux,
    int n_aux, const size_t *offset)
{
    struct wbuf payload;
    size_t adir_offset = mm->used;
    int ii;

    if (n_aux <= 0)
        return 0;
    wbuf_init(&payload);
    for (ii = 0; ii < n_aux; ++ii)
    {
        wbuf_append(&payload, aux[ii].fourcc, 4);
        wbuf_uleb128(&payload, aux[ii].key);
        wbuf_sleb128(&payload, (int64_t)offset[ii] - (int64_t)adir_offset);
    }
    write_chunk(mm, "ADIR", payload.data, payload.used);
    wbuf_free(&payload);
    return adir_offset;
}

/* ---- Patch SRNX header with SDIR and ADIR offsets ---- */

static void patch_srnx_offsets(struct mmbuf *mm, size_t sdir_field_offset,
    size_t sdir_offset, size_t adir_offset)
{
    struct wbuf buf;
    int dig_len;

    /* The ADIR field follows SDIR, so its position depends on SDIR's. */
    wbuf_init(&buf);
    wbuf_uleb128(&buf, sdir_offset);
    wbuf_uleb128(&buf, adir_offset);
    if (sdir_field_offset + buf.used > 5 + SRNX_PAYLOAD_SIZE)
        fail_and_exit("Output too large for the offsets in the SRNX chunk");
    memcpy(mm->data + sdir_field_offset, buf.data, buf.used);
    wbuf_free(&buf);

    /* Recompute the SRNX chunk digest over FOURCC + ULEB128(16) + payload.
     * The SRNX chunk always starts at file offset 0, with a 5-byte header
     * ("SRNX" + one-byte 0x10 for ULEB128(16)) followed by a 16-byte
     * payload, so the digest bytes sit at file offset 21.
     */
    dig_len = rnx_digest_length(g_chunk_digest_id);
    if (dig_len > 0)
    {
        if (rnx_digest(g_chunk_digest_id,
                mm->data, 5 + SRNX_PAYLOAD_SIZE,
                mm->data + 5 + SRNX_PAYLOAD_SIZE) < 0)
        {
            fail_and_exit("Unsupported chunk digest id=%d",
                g_chunk_digest_id);
        }
    }
}

/* ---- Append file-level digest ---- */

/** Computes the file-level digest over bytes [start_offset, mm->used)
 * and appends the digest to \a mm.  Does nothing if the file-digest id
 * is null.
 */
static void append_file_digest(struct mmbuf *mm)
{
    int dig_len;

    dig_len = rnx_digest_length(g_file_digest_id);
    if (dig_len <= 0)
        return;
    mm_require(mm, (size_t)dig_len);
    if (rnx_digest(g_file_digest_id, mm->data, mm->used, mm->data + mm->used) < 0)
    {
        fail_and_exit("Unsupported file digest id=%d", g_file_digest_id);
    }
    mm->used += (size_t)dig_len;
}

/* ---- Main converter ---- */

/** Returns nonzero if any signal in \a data has a column to write. */
static int has_columns(const struct rinex_data *data)
{
    int sys, ii, jj;

    for (sys = 0; sys < 32; ++sys)
    {
        const struct rinex_system_data *p_sys = &data->sys[sys];
        for (ii = p_sys->sv.start; ii < p_sys->sv.end; ++ii)
        {
            const struct rinex_satellite_data *sv = data->sv[ii];
            for (jj = 0; sv && sv->obs_used > 0 && jj < p_sys->n_obs; ++jj)
                if (sv->start[jj] >= 0)
                    return 1;
        }
    }
    return 0;
}

#if !defined(RNX2SRNX_ENCODER)
/** Decides whether to re-encode an SRNX input of version \a major.\a minor,
 * going by its version alone (but see has_old_restarts()).
 * Version 1.2 is how files with EPO2 were marked before that became
 * version 2.0, so it is always older than what this program writes.
 * Version 2.0 may still have SOC2 or SOCD chunks, which
 * load_input() checks for.
 * Version 1.0 without observations is current for SOC2 too, which
 * load_input() also checks for.
 *
 * \returns Non-zero if the input is already at least the version this run
 *   would write and --recompress was not given.
 */
static int srnx_already_current(int major, int minor)
{
    int out_minor = g_format == FORMAT_SOCD ? 0 : 1;

    if (g_recompress || major < 1 || (major == 1
        && (g_format == FORMAT_SOC3 || minor < out_minor || minor == 2)))
        return 0;
    return 1;
}

/** aux_list owns a list of auxiliary chunks and their data. */
struct aux_list
{
    struct aux_chunk *chunk;
    int used;
};

static void free_aux_list(struct aux_list *aux)
{
    int ii;

    for (ii = 0; ii < aux->used; ++ii)
        free((char *)aux->chunk[ii].data);
    free(aux->chunk);
    aux->chunk = NULL;
    aux->used = 0;
}

/** Copies the auxiliary chunks of an SRNX input into \a list.
 *
 * A chunk keeps its digest, and so is copied whole, unless the output
 * uses a different digest.  Then only a chunk whose format this program
 * knows can be copied.
 *
 * \param[in] input_name Input name, or "-" for stdin.
 * \param[in] input Stream with the (decompressed) input.
 * \param[in] decompressed Nonzero if the named file is compressed.
 * \param[out] list Receives the chunks, if the input is SRNX.
 * \returns Zero on success.  If the input has something that would be
 *   lost, returns -1 after reporting it.
 */
static int load_aux_chunks(const char input_name[],
    const struct rinex_stream *input, int decompressed, struct aux_list *list)
{
    struct srnx_reader *srnx = NULL;
    struct srnx_aux aux;
    const char *err = NULL;
    int major, minor, res;

    if (srnx_peek_version(input->buffer, input->size, &major, &minor))
        return 0;
    res = open_srnx_input(input_name, input, decompressed, &srnx);
    if (!res)
        err = srnx_unaccounted(srnx);

    while (!res && !err && !(res = srnx_get_aux(srnx, list->used, &aux)))
    {
        struct aux_chunk *chunk;
        char *data;

        chunk = realloc(list->chunk, (size_t)(list->used + 1) * sizeof *chunk);
        if (!chunk)
            fail_and_exit("Out of memory");
        list->chunk = chunk;
        chunk += list->used;
        memcpy(chunk->fourcc, aux.fourcc, sizeof chunk->fourcc);
        chunk->key = aux.key;
        chunk->whole = aux.digest == g_chunk_digest_id;
        chunk->len = chunk->whole ? aux.chunk_len : aux.payload_len;
        if (!chunk->whole && strcmp(aux.fourcc, "NAVM") != 0)
        {
            fprintf(stderr, "%s: unable to change the digest of a %s chunk;"
                " use --chunk-digest=%d\n", input_name, aux.fourcc,
                aux.digest);
            srnx_close(srnx);
            return -1;
        }
        data = malloc(chunk->len ? chunk->len : 1);
        if (!data)
            fail_and_exit("Out of memory");
        memcpy(data, chunk->whole ? aux.chunk : aux.payload, chunk->len);
        chunk->data = data;
        ++list->used;
    }
    if (!err && res != SRNX_NO_CHUNK)
    {
        err = srnx ? srnx_error(srnx) : NULL;
        if (!err)
            err = "bad auxiliary chunk";
    }
    if (err)
        fprintf(stderr, "%s: not re-encoding, because this would lose data:"
            " %s\n", input_name, err);
    srnx_close(srnx);
    return err ? -1 : 0;
}

/** Reports that SRNX input is current, and returns the exit status. */
static int report_current(const char input_name[], int major, int minor)
{
    fprintf(stderr, "%s is already SRNX %d.%d; use --recompress to"
        " re-encode it\n", strcmp(input_name, "-") ? input_name : "stdin",
        major, minor);
    return EXIT_ALREADY_CURRENT;
}

/** Loads \a input_name ("-" for stdin) into \a data, and any auxiliary
 * chunks into \a aux, unless it is SRNX that should not be re-encoded.
 * The SRNX version is read from the start of the (decompressed) input,
 * before decoding, so versions that this library cannot decode are
 * recognized too.  See load_epochs() about flag-1 epochs.
 *
 * \returns Zero on success, EXIT_ALREADY_CURRENT if the input is SRNX
 *   that should not be re-encoded, or EXIT_FAILURE on error.
 */
static int load_input(const char input_name[], struct rinex_data *data,
    struct aux_list *aux)
{
    struct input_file in;
    const char *err;
    int current, old_restarts, old_columns, keep_events, status = 0;

    err = open_input(&in, input_name);
    if (!in.stream)
    {
        fprintf(stderr, "Unable to open %s\n", input_name);
        return EXIT_FAILURE;
    }
    if (err)
        goto out;
    current = in.is_srnx && srnx_already_current(in.major, in.minor);
    old_restarts = input_has_old_restarts(&in, &old_columns);
    if (old_restarts || (old_columns && g_format == FORMAT_SOC3))
        current = 0;
    if (current && in.major > SRNX_MAX_MAJOR)
    {
        status = report_current(input_name, in.major, in.minor);
        goto out;
    }

    /* Load even a current file: one that this cannot read is not done. */
    err = load_epochs(&in, old_restarts, data, &keep_events);
    if (err)
        goto out;
    if (current)
    {
        free_rinex_data(data);
        status = report_current(input_name, in.major, in.minor);
        goto out;
    }
    if (!rnx_epoch_ps_span_ok(data->epoch, (size_t)data->epoch_used))
    {
        /* This must be version 1.x, which the input may be already. */
        if (g_format == FORMAT_SOC3)
            g_format = FORMAT_SOC2;
        if (in.is_srnx && srnx_already_current(in.major, in.minor))
        {
            free_rinex_data(data);
            status = report_current(input_name, in.major, in.minor);
            goto out;
        }
        if (epochs_have_ps(data))
        {
            fprintf(stderr, "%s: epochs span too long for EPO2\n", input_name);
            free_rinex_data(data);
            status = EXIT_FAILURE;
            goto out;
        }
    }
    if (rinex_settle_restarts(data, keep_events))
    {
        free_rinex_data(data);
        err = "allocation failed";
        goto out;
    }
    if (in.is_srnx && in.major == 1 && in.minor == 0 && !g_recompress
        && g_format == FORMAT_SOC2 && !has_columns(data)
        && !epochs_need_epo2(data))
    {
        /* The output would be 1.0 again, because it has no SOC2 chunks. */
        free_rinex_data(data);
        status = report_current(input_name, in.major, in.minor);
        goto out;
    }
    if (load_aux_chunks(input_name, in.input, in.decomp != NULL, aux))
    {
        free_rinex_data(data);
        status = EXIT_FAILURE;
        goto out;
    }

out:
    if (err)
    {
        fprintf(stderr, "Unable to load %s: %s\n", input_name, err);
        status = EXIT_FAILURE;
    }
    close_input(&in);
    return status;
}

#endif /* !defined(RNX2SRNX_ENCODER) */

/** Returns the index of the first epoch in \a data at a time that SRNX does
 * not allow: 23:59:61 or later, except for exactly 24:00:00.  Returns -1 if
 * there is none. */
static int find_late_epoch(const struct rinex_data *data)
{
    int ii;

    for (ii = 0; ii < data->epoch_used; ++ii)
    {
        const struct rinex_epoch *ep = &data->epoch[ii];

        if (ep->hh_mm < 2359 || (ep->hh_mm == 2359
                && ep->sec_e7 < 61 * RNX_TICKS_PER_SEC_E7)
            || (ep->hh_mm == 2400 && !ep->sec_e7 && !ep->sec_ps))
            continue;
        return ii;
    }
    return -1;
}

/** Reports each observation code that the header of \a data lists more than
 * once for a satellite system.  SRNX readers find signals by code, so they
 * would give one signal's values for the other.
 * Returns the number of codes reported. */
static int report_repeated_codes(const char input_name[],
    const struct rinex_data *data)
{
    int sys_idx, ii, jj, count = 0;

    for (sys_idx = 0; sys_idx < 32; ++sys_idx)
    {
        const struct rinex_system_data *p_sys = &data->sys[sys_idx];

        /* RINEX 2 has one list, for every system. */
        if (sys_idx && p_sys->obs == data->sys[0].obs)
            continue;
        for (ii = 0; ii < p_sys->n_obs; ++ii)
        {
            int times = 1, seen = 0;

            for (jj = 0; jj < p_sys->n_obs; ++jj)
            {
                if (jj == ii || memcmp(p_sys->obs[ii], p_sys->obs[jj], 4))
                    continue;
                seen |= jj < ii;
                times++;
            }
            if (times == 1 || seen)
                continue;
            if (sys_idx)
                fprintf(stderr, "%s: header lists observation code '%.4s'"
                    " %d times for %c\n", input_name, p_sys->obs[ii], times,
                    sys_idx + '@');
            else
                fprintf(stderr, "%s: header lists observation code '%.4s'"
                    " %d times\n", input_name, p_sys->obs[ii], times);
            count++;
        }
    }
    return count;
}

/* Doc comment in rnx2srnx.h. */
int rnx2srnx(const char input_name[], struct rinex_data *p_data,
    const char output_name[], const struct aux_chunk *aux, int n_aux)
{
    struct rinex_data data = *p_data;
    struct mmbuf mm = { NULL, 0, 0 };
    struct rnx2srnx_scratch scratch;
    int fd;
    size_t sdir_field_offset, epoc_offset, evtf_offset, sdir_offset;
    size_t adir_offset, *aux_offset = NULL;
    struct sdir_entry *sdir_entries = NULL;
    struct sv_plan *sv_plans = NULL;
    signed char glo_chan[100];
    int n_sdir = 0, sdir_alloc = 0, n_plans = 0, plan_idx = 0;
    int sys_idx, res, status = 0, epo2, ii;

    scratch_init(&scratch);

    /* Create the output file now, before the work of encoding.  Only a
     * file created here may be unlinked if something fails. */
    fd = open(output_name, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0)
    {
        fprintf(stderr, "Unable to create %s: %s\n", output_name,
            strerror(errno));
        status = 1; goto done;
    }
    g_output_name = output_name;

    /* GLONASS frequency channels for SOC2 predictors. */
    soc2_parse_glo_chan(data.file_header, data.file_header_len, glo_chan);

    ii = find_late_epoch(&data);
    if (ii >= 0)
    {
        char when[64];
        fprintf(stderr, "%s: epoch %s is past the end of the day\n",
            input_name, rnx_format_epoch(when, &data.epoch[ii]));
        status = 1; goto done;
    }

    if (report_repeated_codes(input_name, &data))
    {
        fprintf(stderr, "%s: not converted, because SRNX cannot tell"
            " observations with the same code apart\n", input_name);
        status = 1; goto done;
    }

    /* SRNX 2.0 always uses EPO2, and SRNX 1.x never does. */
    epo2 = epochs_need_epo2(&data);
    if (!rnx_epoch_ps_span_ok(data.epoch, (size_t)data.epoch_used))
    {
        if (epo2)
        {
            fprintf(stderr, "%s: epochs span too long for EPO2\n", input_name);
            status = 1; goto done;
        }
        if (g_format == FORMAT_SOC3)
            g_format = FORMAT_SOC2;
    }
    epo2 |= g_format == FORMAT_SOC3;

    /* 1. Write SRNX header (with placeholder SDIR offset).  Only SOC2 chunks
     * make a file 1.1. */
    sdir_field_offset = write_srnx_header(&mm, epo2 ? 2 : 1,
        !epo2 && g_format == FORMAT_SOC2 && has_columns(&data));

    /* 2. Write RHDR chunk (RINEX header only; skip any CRX preamble). */
    {
        const char *rhdr_start = rinex_header_start(data.file_header,
                                                     data.file_header_len);
        int rhdr_len = data.file_header_len
                       - (int)(rhdr_start - data.file_header);
        write_chunk(&mm, "RHDR", rhdr_start, (size_t)rhdr_len);
    }

    /* 3. Write EPOC or EPO2 chunk. */
    epoc_offset = write_epoc_chunk(&mm, &data, epo2);

    /* 4. Plan predictors, and write the receiver clock, if it helps.  An
     * RCLK chunk must come just after the epochs. */
    if (g_format != FORMAT_SOCD)
    {
        sv_plans = plan_satellites(&data, glo_chan, epo2, &n_plans);
        if (!sv_plans)
        {
            fprintf(stderr, "Out of memory\n");
            status = 1; goto done;
        }
        if (g_format == FORMAT_SOC3)
            write_rclk_chunk(&mm, &scratch, &data, sv_plans, n_plans);
    }

    /* 5. Write EVTF chunks (special event records), if any. */
    evtf_offset = write_evtf_chunks(&mm, &data);

    /* 6. For each satellite, write SOCD chunks then SATE chunk. */
    for (sys_idx = 0; sys_idx < 32; ++sys_idx)
    {
        struct rinex_system_data *p_sys = &data.sys[sys_idx];
        int sv_idx, n_obs;

        if (p_sys->n_obs <= 0)
            continue;
        n_obs = p_sys->n_obs;

        for (sv_idx = p_sys->sv.start; sv_idx < p_sys->sv.end; ++sv_idx)
        {
            struct rinex_satellite_data *p_sv = data.sv[sv_idx];
            size_t *socd_offsets;
            size_t sate_pos, sate_offset;
            int jj;

            if (!p_sv || p_sv->obs_used <= 0)
                continue;

            /* Write SOCD chunks for each signal. */
            socd_offsets = calloc(n_obs, sizeof *socd_offsets);
            if (!socd_offsets)
            {
                fprintf(stderr, "Out of memory\n");
                status = 1; goto done;
            }
            if (g_format == FORMAT_SOCD)
            {
                for (jj = 0; jj < n_obs; ++jj)
                    socd_offsets[jj] = write_socd_chunk(&mm, &scratch, &data,
                        p_sv, jj, p_sys, input_name);
            }
            else
            {
                const struct soc2_plan *plans = sv_plans[plan_idx].plans;
                const int64_t *t7 = sv_plans[plan_idx].t7;
                int pass;

                plan_idx++;
                /* Write referenced chunks first: unpredicted signals (the
                 * reference phases), then predicted carrier phases, then
                 * everything predicted from carrier phase. */
                for (pass = 0; pass < 3; ++pass)
                {
                    for (jj = 0; jj < n_obs; ++jj)
                    {
                        int kind = plans[jj].pred.kind;
                        int phase = p_sys->obs[jj][0] == 'L';
                        if ((pass == 0) != (kind == SRNX_PRED_NONE
                                || kind == SRNX_PRED_CLOCK)
                            || (pass == 1 && !phase) || (pass == 2 && phase))
                            continue;
                        socd_offsets[jj] = write_soc_chunk(&mm, &scratch,
                            &data, p_sv, jj, p_sys, &plans[jj], t7, input_name);
                    }
                }
            }

            /* Write SATE chunk. */
            sate_pos = mm.used;
            sate_offset = write_sate_chunk(&mm, p_sv, n_obs,
                socd_offsets, sate_pos);
            free(socd_offsets);

            /* Record for SDIR. */
            if (n_sdir >= sdir_alloc)
            {
                sdir_alloc = sdir_alloc ? sdir_alloc * 2 : 64;
                sdir_entries = realloc(sdir_entries,
                    sdir_alloc * sizeof *sdir_entries);
                if (!sdir_entries)
                {
                    fprintf(stderr, "Out of memory\n");
                    status = 1; goto done;
                }
            }
            memcpy(sdir_entries[n_sdir].name, p_sv->id, 4);
            sdir_entries[n_sdir].sate_offset = sate_offset;
            n_sdir++;
        }
    }

    /* 7. Write auxiliary chunks, if any. */
    aux_offset = calloc((size_t)n_aux + 1, sizeof *aux_offset);
    if (!aux_offset)
    {
        fprintf(stderr, "Out of memory\n");
        status = 1; goto done;
    }
    write_aux_chunks(&mm, aux, n_aux, aux_offset);

    /* 8. Write SDIR chunk, then ADIR chunk, if needed. */
    sdir_offset = write_sdir_chunk(&mm, epoc_offset, evtf_offset,
        sdir_entries, n_sdir);

    adir_offset = write_adir_chunk(&mm, aux, n_aux, aux_offset);

    /* 9. Patch SRNX header with SDIR and ADIR offsets. */
    patch_srnx_offsets(&mm, sdir_field_offset, sdir_offset, adir_offset);

    /* 10. Compute and append the file-level digest, if enabled. */
    append_file_digest(&mm);

done:
    g_output_name = NULL;
    if (fd >= 0)
    {
        if (status == 0 && (res = mm_write(&mm, fd)) != 0)
        {
            fprintf(stderr, "Unable to write %s: %s\n", output_name,
                strerror(res));
            status = 1;
        }
        if (close(fd) != 0 && status == 0)
        {
            fprintf(stderr, "Unable to close %s: %s\n", output_name,
                strerror(errno));
            status = 1;
        }
        if (status != 0)
            unlink(output_name);
    }
    free(mm.data);
    free(aux_offset);
    free(sdir_entries);
    free_sv_plans(sv_plans, n_plans);
    scratch_free(&scratch);
    free_rinex_data(&data);
    return status;
}

#if !defined(RNX2SRNX_ENCODER)
/* ---- Filename helpers ---- */

static int is_rinex_file_name(const char name[], size_t len)
{
    const char *end_name;

    if (len < 5)
        return 0;
    end_name = name + len;
    if (end_name[-4] != '.')
        return 0;
    if (!memcmp(end_name - 3, "rnx", 3))
        return 3;
    if (!memcmp(end_name - 3, "crx", 3))
        return 3;
    return 0;
}

static int is_srnx_file_name(const char name[], size_t len)
{
    return len >= 6 && !memcmp(name + len - 5, ".srnx", 5);
}

/** Runs `rnxcmp <input> <output>` as a subprocess to verify that \a output
 * (the just-written SRNX file) round-trips to the same observations as
 * \a input.  rnxcmp's stdout/stderr are inherited so its output (if any)
 * is visible directly.
 *
 * \returns Zero if rnxcmp reports the files match, -1 otherwise.
 */
static int run_check(const char *input, const char *output)
{
    pid_t pid;
    int status;

    pid = fork();
    if (pid < 0)
    {
        fprintf(stderr, "rnx2srnx: fork failed: %s\n", strerror(errno));
        return -1;
    }
    if (pid == 0)
    {
        execlp("rnxcmp", "rnxcmp", input, output, (char *)NULL);
        fprintf(stderr, "rnx2srnx: exec rnxcmp failed: %s\n", strerror(errno));
        _exit(127);
    }

    if (waitpid(pid, &status, 0) < 0)
    {
        fprintf(stderr, "rnx2srnx: waitpid failed: %s\n", strerror(errno));
        return -1;
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;

    fprintf(stderr, "rnx2srnx: round-trip check failed\n");
    return -1;
}

static void usage(FILE *out, const char *argv0)
{
    fprintf(out, "Usage: %s [--chunk-digest=<id>] [--file-digest=<id>]\n"
        "          [--max-sleb-run=<N>] [--soc2|--socd] [--order-search=scan|guess]\n"
        "          [--order-margin=<percent|off>] [--pred-margin=<percent|off>] [--check]\n"
        "          [--recompress]\n"
        "          [--] <input.rnx|input.srnx|-> [output.srnx]\n"
        "'-' as input reads from stdin and requires an explicit output name.\n"
        "An existing output file is never overwritten.\n"
        "SRNX input requires an explicit output name.  If it is already the\n"
        "  version that would be written (or newer), nothing is written and\n"
        "  the exit status is %d, unless --recompress is given.\n"
        "The output is SRNX 2.0, for which readers need to support SOC3 chunks.\n"
        "--soc2 writes revision 1.1 SOC2 chunks instead, and --socd writes\n"
        "  revision 1.0 SOCD chunks.  Files with picoseconds or flag-1 epochs are\n"
        "  still marked as 2.0.  Files that 2.0 cannot hold always use one of these.\n"
        "--order-search chooses how delta orders are searched for SOC2 and SOCD\n"
        "  (default: guess).\n"
        "--order-margin=<percent|off> (for SOC2) and --pred-margin=<percent|off>\n"
        "  (default: 5) skip delta orders, or codings with or without a predictor,\n"
        "  whose estimates are worse by more than that margin; off codes them all.\n",
        argv0, EXIT_ALREADY_CURRENT);
}

int main(int argc, char *argv[])
{
    const char *input_name = NULL;
    const char *output_arg = NULL;
    char *output_name;
    struct rinex_data data;
    struct aux_list aux = { NULL, 0 };
    struct stat out_st;
    size_t name_len;
    int ii, res, do_check = 0, opts_done = 0;

    for (ii = 1; ii < argc; ++ii)
    {
        const char *arg = argv[ii];
        if (opts_done || arg[0] != '-' || arg[1] == '\0')
        {
            if (!input_name)
                input_name = arg;
            else if (!output_arg)
                output_arg = arg;
            else
            {
                fprintf(stderr, "Too many positional arguments\n");
                return EXIT_FAILURE;
            }
            continue;
        }
        if (parse_digest_flag(arg, "--chunk-digest=", &g_chunk_digest_id))
            continue;
        if (parse_digest_flag(arg, "--file-digest=", &g_file_digest_id))
            continue;
        if (!strncmp(arg, "--max-sleb-run=", 15))
        {
            char *end;
            long v = strtol(arg + 15, &end, 10);
            if (*end != '\0' || v < 1 || v > INT_MAX)
            {
                fprintf(stderr, "Invalid --max-sleb-run value '%s'\n", arg + 15);
                return EXIT_FAILURE;
            }
            g_max_sleb_run = (int)v;
            continue;
        }
        if (!strcmp(arg, "--check"))
        {
            do_check = 1;
            continue;
        }
        if (!strcmp(arg, "--soc2") || !strcmp(arg, "--socd"))
        {
            int format = arg[5] == '2' ? FORMAT_SOC2 : FORMAT_SOCD;
            if (g_format != FORMAT_SOC3 && (int)g_format != format)
            {
                fprintf(stderr, "--soc2 and --socd cannot be used together\n");
                return EXIT_FAILURE;
            }
            g_format = format;
            continue;
        }
        if (!strcmp(arg, "--recompress"))
        {
            g_recompress = 1;
            continue;
        }
        if (parse_order_search(arg)
            || parse_margin(arg, "--order-margin=", &g_order_margin)
            || parse_margin(arg, "--pred-margin=", &g_pred_margin))
            continue;
        if (!strcmp(arg, "--help"))
        {
            usage(stdout, argv[0]);
            return EXIT_SUCCESS;
        }
        if (!strcmp(arg, "--"))
        {
            /* "--" ends option parsing. */
            opts_done = 1;
            continue;
        }
        fprintf(stderr, "Unknown option '%s'\n", arg);
        return EXIT_FAILURE;
    }

    if (!input_name)
    {
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }

    output_name = output_arg ? strdup(output_arg) : NULL;
    if (!strcmp(input_name, "-") && !output_name)
    {
        fprintf(stderr, "Output file name required when reading from stdin\n");
        return EXIT_FAILURE;
    }
    name_len = strlen(input_name);
    if (output_name)
        ; /* Explicit output name. */
    else if (is_srnx_file_name(input_name, name_len))
    {
        fprintf(stderr, "Output file name required for SRNX input\n");
        return EXIT_FAILURE;
    }
    else if (is_rinex_file_name(input_name, name_len))
    {
        output_name = malloc(name_len + 2);
        memcpy(output_name, input_name, name_len - 4);
        strcpy(output_name + name_len - 4, ".srnx");
    }
    else
    {
        output_name = malloc(name_len + 6);
        memcpy(output_name, input_name, name_len);
        strcpy(output_name + name_len, ".srnx");
    }

    /* Check for an existing output before loading the input, which may be
     * slow.  (Creating the output checks again.) */
    if (!lstat(output_name, &out_st))
    {
        fprintf(stderr, "%s already exists; not overwriting it\n",
            output_name);
        free(output_name);
        return EXIT_FAILURE;
    }

    /* Load the input before creating the output, so that SRNX input that
     * is already current is skipped without creating anything. */
    res = load_input(input_name, &data, &aux);
    if (res)
    {
        free_aux_list(&aux);
        free(output_name);
        return res;
    }

    res = rnx2srnx(input_name, &data, output_name, aux.chunk, aux.used);
    free_aux_list(&aux);
    if (res == 0 && do_check && strcmp(input_name, "-") != 0
        && run_check(input_name, output_name))
        res = EXIT_FAILURE;

    free(output_name);
    return res ? EXIT_FAILURE : EXIT_SUCCESS;
}
#endif /* !defined(RNX2SRNX_ENCODER) */

#else /* defined(RNX2SRNX_SEARCH) */
/* ============================================================
 * rnx2srnx_search: byte-cost estimator.  Writes no SRNX bytes.
 * ============================================================
 */

/* Runtime block-size tuple used by the DP and the byte-cost accounting.
 * MUST be sorted ascending, all multiples of 8, all in [8, g_max_block].
 * Caller is expected to include 8 (the DP relies on at least one small
 * size for fallback runs of len 1..7).  The format's header byte allows
 * only RNX_N_BLOCK_SIZES sizes; longer tuples are for lower bounds and
 * for backward elimination from a large candidate set. */
#define MAX_TUPLE_LEN  64
static int g_cand[MAX_TUPLE_LEN];
static int g_n_cand;

/* Nonzero (--fixed-order) to choose each column's delta order once,
 * under the first tuple evaluated, and reuse it for later tuples. */
static int g_fixed_order;

/* Nonzero (--soc2) to cost SOC2 chunks (cross-signal prediction, SSI
 * references and split-Rice blocks) instead of SOCD chunks. */
static int g_soc2;

/* Upper bound on candidate block sizes, set via --max-block=N.  Must be
 * a power of 2, >= 8.  Bounds the sparse-table levels computed below. */
static int g_max_block = 512;

/* Number of sparse-table levels needed to cover windows up to
 * g_max_block; computed once from g_max_block after argument parsing. */
static int g_max_levels = 10;

static int compute_max_levels(int max_block)
{
    int levels = 1;
    while ((1 << levels) < max_block)
        levels++;
    return levels + 1;  /* +1 for safety margin */
}

/* ---- Counting-only buffer ----
 *
 * The encoder paths below all funnel through one of these.  We do not
 * actually emit byte values; we only sum byte counts.  This lets us
 * support arbitrary 8*N block sizes without worrying about transpose
 * buffers, header byte slot indices, etc.
 */

struct cbuf
{
    size_t used;
};

static void cbuf_init(struct cbuf *wb) { wb->used = 0; }

static void cbuf_byte(struct cbuf *wb)
{
    wb->used++;
}

static void cbuf_skip(struct cbuf *wb, size_t len)
{
    wb->used += len;
}

static void cbuf_uleb128(struct cbuf *wb, uint64_t val)
{
    wb->used += uleb128_len(val);
}

static void cbuf_sleb128(struct cbuf *wb, int64_t val)
{
    wb->used += sleb128_len(val);
}

/* ---- DP machinery ---- */

/* Scratch carries scratch buffers plus a sparse table of window-maxes
 * over the per-order bit-width arrays.  Each call to dp_core() builds
 * the sparse table for the bw[] array it receives. */
struct scratch
{
    size_t   cap;            /**< capacity in elements */
    int64_t *delta_matrix;   /**< 8 * cap */
    int64_t *full_scaled;    /**< cap */
    int64_t *present_scaled; /**< cap */
    int64_t *dp;             /**< cap + 1 */
    uint8_t *spt;            /**< g_max_levels * cap : window-max sparse table */
    uint8_t *all_bw;         /**< 8 * cap : bw for all 8 delta orders */
    uint32_t *psum_arr;      /**< cap + 1 : prefix sums of sleb[] within dp_core */
    struct block_choice *choices_a;
    struct block_choice *choices_b;
    uint32_t *rice_q;        /**< (RNX_RICE_MAX_R + 1) * (cap + 1), --soc2 only : prefix sums of q+1 per Rice parameter */
    uint64_t *usum;          /**< cap + 1, --soc2 only : prefix sums of capped zigzag values */
};

static void *xrealloc(void *p, size_t bytes)
{
    void *q = realloc(p, bytes);
    if (!q)
    {
        fprintf(stderr, "Out of memory\n");
        exit(EXIT_FAILURE);
    }
    return q;
}

static void scratch_init(struct scratch *s) { memset(s, 0, sizeof *s); }

static void scratch_free(struct scratch *s)
{
    free(s->delta_matrix);
    free(s->full_scaled);
    free(s->present_scaled);
    free(s->dp);
    free(s->spt);
    free(s->all_bw);
    free(s->psum_arr);
    free(s->choices_a);
    free(s->choices_b);
    free(s->rice_q);
    free(s->usum);
    memset(s, 0, sizeof *s);
}

static void scratch_reserve(struct scratch *s, size_t need)
{
    size_t cap;
    if (need <= s->cap)
        return;
    cap = s->cap ? s->cap : 2880;
    while (cap < need)
        cap *= 2;
    s->delta_matrix   = xrealloc(s->delta_matrix, 8 * cap * sizeof *s->delta_matrix);
    s->full_scaled    = xrealloc(s->full_scaled,      cap * sizeof *s->full_scaled);
    s->present_scaled = xrealloc(s->present_scaled,   cap * sizeof *s->present_scaled);
    s->dp             = xrealloc(s->dp,         (cap + 1) * sizeof *s->dp);
    s->spt            = xrealloc(s->spt, (size_t)g_max_levels * cap * sizeof *s->spt);
    s->all_bw         = xrealloc(s->all_bw,       8 * cap * sizeof *s->all_bw);
    s->psum_arr       = xrealloc(s->psum_arr,   (cap + 1) * sizeof *s->psum_arr);
    s->choices_a      = xrealloc(s->choices_a,        cap * sizeof *s->choices_a);
    s->choices_b      = xrealloc(s->choices_b,        cap * sizeof *s->choices_b);
    if (g_soc2)
    {
        s->rice_q = xrealloc(s->rice_q,
            (size_t)(RNX_RICE_MAX_R + 1) * (cap + 1) * sizeof *s->rice_q);
        s->usum   = xrealloc(s->usum, (cap + 1) * sizeof *s->usum);
    }
    s->cap = cap;
}

/* Build sparse table from bw[0..count-1] into scratch->spt.
 * spt[k * cap + ii] = max(bw[ii], bw[ii+1], ..., bw[ii + (1<<k) - 1]).
 * Built for k in [0, levels), where levels covers up to the largest m
 * in g_cand[]. */
static int build_spt(struct scratch *scratch, const uint8_t *bw, int count)
{
    uint8_t *spt = scratch->spt;
    size_t cap = scratch->cap;
    int k, max_m = g_cand[g_n_cand - 1];
    int levels;

    /* Lowest power-of-2 >= max_m's log; we always query at k where
     * (1<<k) <= max_m, so log2_floor(max_m) levels are enough plus 1.
     * Always build at least k=0. */
    levels = 1;
    while ((1 << levels) <= max_m)
        ++levels;
    if (levels > g_max_levels)
        levels = g_max_levels;

    /* k = 0: single-element windows */
    memcpy(spt, bw, (size_t)count);
    for (k = 1; k < levels; ++k)
    {
        int half = 1 << (k - 1);
        int win = 1 << k;
        uint8_t *prev = spt + (size_t)(k - 1) * cap;
        uint8_t *cur  = spt + (size_t)k * cap;
        int ii;
        if (count < win)
        {
            /* Window of size win does not fit anywhere; skip; later
             * levels cannot be queried either. */
            return levels;
        }
        for (ii = 0; ii + win <= count; ++ii)
        {
            uint8_t a = prev[ii];
            uint8_t b = prev[ii + half];
            cur[ii] = a > b ? a : b;
        }
    }
    return levels;
}

/* Query window-max from sparse table for window [ii, ii+m). m must be > 0
 * and ii+m must be <= count.  k is the largest power of 2 with (1<<k) <= m. */
static inline uint8_t spt_query(const uint8_t *spt, size_t cap, int ii, int m)
{
    int k = 31 - __builtin_clz((unsigned int)m);
    const uint8_t *level = spt + (size_t)k * cap;
    uint8_t a = level[ii];
    uint8_t b = level[ii + m - (1 << k)];
    return a > b ? a : b;
}

/** Core DP: walk right-to-left choosing the best block edge per position.
 *
 * \a bw is the precomputed bit-width array for the delta order under test.
 * \a vals is needed only for zero-run detection.  \a choices, when non-NULL,
 * is populated with the optimal edge at each position. */
static int64_t dp_core(struct scratch *scratch,
    const int64_t *vals, const uint8_t *bw, int count, struct block_choice *choices)
{
    uint32_t *psum;
    int64_t *dp;
    int64_t cost;
    int ii, ci, zlen_here, zlen_next, max_L;
    int n_cand = g_n_cand;
    const int *cand = g_cand;
    int last_fit;

    dp = scratch->dp;
    psum = scratch->psum_arr;

    build_spt(scratch, bw, count);

    /* Prefix sums of SLEB128 byte lengths for the SLEB128-run fallback. */
    psum[0] = 0;
    for (ii = 0; ii < count; ++ii)
        psum[ii + 1] = psum[ii] + sleb128_len_from_bw[bw[ii] > 64 ? 64 : bw[ii]];

    dp[count] = 0;
    zlen_next = 0;

    for (ii = count - 1; ii >= 0; --ii)
    {
        int remaining = count - ii, sleb_min_L;
        int64_t best = INT64_MAX, sleb_min;
        struct block_choice best_choice = {BK_SLEB, 0, 1};

        /* Zero-run transition. */
        zlen_here = (vals[ii] == 0) ? zlen_next + 1 : 0;
        zlen_next = zlen_here;
        if (zlen_here > 0)
        {
            cost = 1 + uleb128_len((uint64_t)(zlen_here - 1)) + dp[ii + zlen_here];
            if (cost < best)
            {
                best = cost;
                best_choice.kind = BK_ZERO;
                best_choice.bw = 0;
                best_choice.len = zlen_here;
            }
        }

        /* Block transitions for each candidate size. */
        last_fit = -1;
        for (ci = 0; ci < n_cand; ++ci)
        {
            int m = cand[ci];
            int max_bw;

            if (remaining < m)
                break;
            last_fit = ci;
            max_bw = spt_query(scratch->spt, scratch->cap, ii, m);
            if (max_bw > 32)
                continue;
            cost = 1 + (int64_t)max_bw * m / 8 + dp[ii + m];
            if (cost < best)
            {
                best = cost;
                best_choice.kind = BK_BLOCK;
                best_choice.bw = (short)max_bw;
                best_choice.len = m;
            }
        }
        (void)last_fit;

        /* SLEB128-run transition. */
        max_L = remaining < g_max_sleb_run ? remaining : g_max_sleb_run;
        sleb_min = sleb_run_best(dp, psum, ii, max_L, &sleb_min_L);
        if (sleb_min < best)
        {
            best = sleb_min;
            best_choice.kind = BK_SLEB;
            best_choice.bw = 0;
            best_choice.len = sleb_min_L;
        }

        dp[ii] = best;
        if (choices)
            choices[ii] = best_choice;
    }

    return dp[0];
}

/** SOC2 split-Rice DP over the runtime tuple; see rice_dp().  Requires
 * scratch reserved for at least \a count values. */
static int64_t dp_core_rice(struct scratch *scratch, const int64_t *vals,
    int count)
{
    struct rice_scratch rs;

    rs.dp = scratch->dp;
    rs.psum = scratch->psum_arr;
    rs.usum = scratch->usum;
    rs.rice_q = scratch->rice_q;
    return rice_dp(&rs, vals, count, g_cand, g_n_cand, NULL);
}

/* Context for select_delta_order_rice()'s order evaluations. */
struct rice_order_ctx
{
    struct scratch *scratch;
    const int64_t *delta_matrix;
    int count;
};

static int64_t rice_order_eval(void *ctx, int ord)
{
    struct rice_order_ctx *oc = ctx;
    return dp_core_rice(oc->scratch, oc->delta_matrix + (size_t)ord * oc->count,
        oc->count);
}

/** Select the delta order for the split-Rice coding of the whole
 * \a count-value sequence whose delta matrix (stride \a count) is
 * \a delta_matrix, per --order-search.  \a *out_best_dp_cost receives the
 * DP-only cost for the chosen order. */
static int select_delta_order_rice(struct scratch *scratch,
    const int64_t *delta_matrix, int count, int64_t *out_best_dp_cost)
{
    struct rice_order_ctx oc = { scratch, delta_matrix, count };
    int64_t cost;
    int order = rice_select_order(delta_matrix, count, rice_order_eval, NULL,
        &oc, &cost);
    if (out_best_dp_cost)
        *out_best_dp_cost = cost;
    return order;
}

/* Precompute bit-widths for all 8 delta orders into scratch->all_bw
 * (stride = scratch->cap). */
static void precompute_all_bw(struct scratch *scratch,
    const int64_t *delta_matrix, int count)
{
    int ord, ii;
    for (ord = 0; ord < 8; ++ord)
    {
        const int64_t *vals = delta_matrix + (size_t)ord * count;
        uint8_t *bw = scratch->all_bw + (size_t)ord * scratch->cap;
        for (ii = 0; ii < count; ++ii)
            bw[ii] = twos_comp_bw(vals[ii]);
    }
}

/** Run dp_core for one delta order over a (sub)range, return optimal cost. */
static int64_t dp_for_order_range(struct scratch *scratch,
    const int64_t *delta_matrix, int present_count, int order,
    int start, int run_len)
{
    const int64_t *vals;
    uint8_t *bw;

    if (run_len <= 0)
        return 0;
    vals = delta_matrix + (size_t)order * present_count + start;
    bw   = scratch->all_bw + (size_t)order * scratch->cap + start;
    return dp_core(scratch, vals, bw, run_len, NULL);
}

/** Select the delta order minimizing total cost over the *whole* present
 * sequence; same logic as rnx2srnx's select_delta_order.
 *
 * \a *out_best_dp_cost receives the dp_core-only byte cost for the chosen
 * order (i.e. excluding the `ord` init bytes); callers add those separately. */
static int select_delta_order(struct scratch *scratch,
    const int64_t *delta_matrix, int count, int64_t *out_best_dp_cost)
{
    int best_order = 0;
    int64_t best_dp;
    int64_t best_total;
    int ord, no_improve;

    best_dp = dp_for_order_range(scratch, delta_matrix, count, 0, 0, count);
    best_total = best_dp; /* order 0: no init bytes */
    no_improve = 0;

    for (ord = 1; ord <= 7 && ord < count; ++ord)
    {
        int64_t dp_cost = dp_for_order_range(scratch, delta_matrix, count,
            ord, 0, count);
        int64_t total = (int64_t)ord + dp_cost;

        if (total < best_total)
        {
            best_total = total;
            best_dp = dp_cost;
            best_order = ord;
            no_improve = 0;
        }
        else if (++no_improve >= 2)
        {
            break;
        }
    }

    if (out_best_dp_cost)
        *out_best_dp_cost = best_dp;
    return best_order;
}

/* ---- Indicator RLE byte count ---- */

static size_t rle_indicator_bytes(const char *ind, int count)
{
    int ii;
    size_t rle_used = 0;

    while (count > 0 && ind[count - 1] == ' ')
        count--;

    ii = 0;
    while (ii < count)
    {
        char cur = ind[ii];
        int run_start = ii;
        int idx = indicator_idx((unsigned char)cur);
        while (ii < count && ind[ii] == cur)
            ii++;
        /* Packed encoding: single ULEB128 = (count-1)*11 + idx, matching
         * rle_encode_indicators() in rnx2srnx.c. */
        rle_used += (size_t)uleb128_len(
            (uint64_t)(ii - run_start - 1) * 11 + (uint64_t)idx);
    }

    /* The outer wbuf prepends ULEB128(rle_used) before the RLE bytes. */
    return (size_t)uleb128_len((uint64_t)rle_used) + rle_used;
}

/* ---- Per-(satellite, signal) SOCD payload cost ----
 *
 * Computes the byte length of the SOCD payload (the content after
 * FOURCC + ULEB128(payload_len)) for one (satellite, signal) pair under
 * the current g_cand tuple. */
static size_t compute_socd_payload_bytes(struct scratch *scratch,
    const struct rinex_data *data,
    const struct rinex_satellite_data *sv, int sig_idx,
    const struct rinex_system_data *p_sys)
{
    const int64_t *obs_arr;
    const char *lli_arr, *ssi_arr;
    int obs_count, ii;
    int64_t obs_gcd;
    size_t payload_bytes = 0;
    size_t packed_bytes = 0;

    if (sv->start[sig_idx] < 0)
        return 0; /* signal never observed */

    obs_arr = data->obs + sv->start[sig_idx];
    lli_arr = data->lli + sv->start[sig_idx];
    ssi_arr = data->ssi + sv->start[sig_idx];
    obs_count = sv->obs_used;

    /* obs_name: 8 bytes (3 + NUL + 3 + NUL implicit; written as 8 raw). */
    payload_bytes += 8;
    /* count-minus-1 */
    payload_bytes += (size_t)uleb128_len((uint64_t)(obs_count - 1));
    /* lli + ssi RLEs (each is ULEB128(len) + bytes). */
    payload_bytes += rle_indicator_bytes(lli_arr, obs_count);
    payload_bytes += rle_indicator_bytes(ssi_arr, obs_count);

    /* GCD of non-missing observation values. */
    obs_gcd = 0;
    for (ii = 0; ii < obs_count; ++ii)
        if (obs_arr[ii] != INT64_MIN)
            obs_gcd = gcd(obs_gcd, obs_arr[ii]);
    if (obs_gcd <= 0 || obs_gcd > 1000000)
        obs_gcd = 1;

    {
        int64_t *full_scaled;
        int64_t *present_scaled;
        int64_t *delta_matrix;
        int present_count = 0;
        int order = 0;
        int64_t whole_run_cost = 0;
        int single_run; /* 1 iff every obs is present (no INT64_MIN gaps) */

        scratch_reserve(scratch, (size_t)obs_count);
        full_scaled    = scratch->full_scaled;
        present_scaled = scratch->present_scaled;
        delta_matrix   = scratch->delta_matrix;

        for (ii = 0; ii < obs_count; ++ii)
        {
            if (obs_arr[ii] == INT64_MIN)
            {
                full_scaled[ii] = INT64_MIN;
            }
            else
            {
                full_scaled[ii] = obs_arr[ii] / obs_gcd;
                present_scaled[present_count++] = full_scaled[ii];
            }
        }

        single_run = (present_count == obs_count);

        if (present_count > 0)
        {
            compute_delta_matrix(delta_matrix, present_scaled, present_count);
            precompute_all_bw(scratch, delta_matrix, present_count);
            order = select_delta_order(scratch, delta_matrix, present_count,
                &whole_run_cost);
        }

        /* Order byte (ULEB128 of order or order+8 when gcd > 1). */
        if (obs_gcd > 1)
        {
            packed_bytes += (size_t)uleb128_len((uint64_t)(order + 8));
            packed_bytes += (size_t)uleb128_len((uint64_t)obs_gcd);
        }
        else
        {
            packed_bytes += (size_t)uleb128_len((uint64_t)order);
        }
        /* SLEB128(0) init values: 1 byte each. */
        packed_bytes += (size_t)order;

        /* Walk full_scaled, interleaving absent runs (0xFD) and present
         * delta runs whose cost is the DP result on that slice. */
        if (present_count == 0)
        {
            /* All absent: one 0xFD run covers everything. */
            packed_bytes += 1 + (size_t)uleb128_len((uint64_t)(obs_count - 1));
        }
        else if (single_run)
        {
            /* Optimization: the whole-stream DP cost is exact. */
            packed_bytes += (size_t)whole_run_cost;
        }
        else
        {
            int pi = 0;
            ii = 0;
            while (ii < obs_count)
            {
                if (full_scaled[ii] == INT64_MIN)
                {
                    int absent_len = 0;
                    while (ii + absent_len < obs_count
                        && full_scaled[ii + absent_len] == INT64_MIN)
                        absent_len++;
                    packed_bytes += 1 + (size_t)uleb128_len(
                        (uint64_t)(absent_len - 1));
                    ii += absent_len;
                }
                else
                {
                    int run_end = ii;
                    int run_len;
                    int64_t run_cost;
                    while (run_end < obs_count
                        && full_scaled[run_end] != INT64_MIN)
                        run_end++;
                    run_len = run_end - ii;
                    run_cost = dp_for_order_range(scratch, delta_matrix,
                        present_count, order, pi, run_len);
                    packed_bytes += (size_t)run_cost;
                    pi += run_len;
                    ii = run_end;
                }
            }
        }
    }

    /* packed[] is prefixed by ULEB128(packed_bytes) before being appended
     * to payload[]. */
    payload_bytes += (size_t)uleb128_len((uint64_t)packed_bytes);
    payload_bytes += packed_bytes;
    return payload_bytes;
}

/* ---- Tuple-independent chunk sizes ----
 *
 * SRNX header, RHDR, EPOC, EVTF, and each SATE / SDIR depend on data
 * layout that is independent of g_cand once SOCD sizes are known.  Below
 * we precompute the parts that don't change across tuples (per-(sv, sig)
 * presence info, EPOC payload size, EVTF payload sizes, file header) and
 * keep them in a context struct. */

/* RHDR payload byte count: strip any CRX preamble. */
static size_t rhdr_payload_bytes(const struct rinex_data *data)
{
    const char *hdr = data->file_header;
    int len = data->file_header_len;
    const char *start = hdr;
    const char *p;

    if (len >= 80 && !memcmp(hdr + 60, "RINEX VERSION / TYPE", 20))
        return (size_t)len;

    for (p = memchr(hdr, '\n', (size_t)len); p != NULL; )
    {
        ++p;
        if (hdr + len - p >= 80 && !memcmp(p + 60, "RINEX VERSION / TYPE", 20))
        {
            start = p;
            break;
        }
        p = memchr(p, '\n', (size_t)(hdr + len - p));
    }
    return (size_t)(len - (int)(start - hdr));
}

/* Replicate EPOC/EPO2 byte accounting from rnx2srnx, ignoring tuple choice. */
static size_t epoc_payload_bytes(const struct rinex_data *data, int epo2)
{
    struct cbuf wb;
    struct epoch_span span;
    int ii, span_start;

    cbuf_init(&wb);
    cbuf_uleb128(&wb, (uint64_t)data->epoch_used);

    if (data->epoch_used == 0)
        return wb.used;

    for (span_start = 0; span_start < data->epoch_used; span_start += span.count)
    {
        next_epoch_span(data, span_start, epo2, &span);
        cbuf_sleb128(&wb, span.interval);
        cbuf_uleb128(&wb, (uint64_t)(span.count - 1));
        cbuf_uleb128(&wb, span.date);
        cbuf_uleb128(&wb, span.time);
    }

    {
        int last_nonzero = data->epoch_used;
        int restart = next_restart(data, 0);
        while (restart == data->epoch_used && last_nonzero > 0
            && data->epoch[last_nonzero - 1].clock_offset == 0)
            last_nonzero--;
        ii = 0;
        while (ii < last_nonzero)
        {
            int64_t val = data->epoch[ii].clock_offset;
            int run = 1;
            while (ii + run < last_nonzero
                && data->epoch[ii + run].clock_offset == val)
                run++;
            cbuf_sleb128(&wb, val);
            cbuf_uleb128(&wb, (uint64_t)(run - 1));
            ii += run;
        }
        for (ii = 0; restart < data->epoch_used; ii = restart + 1,
            restart = next_restart(data, ii))
        {
            cbuf_uleb128(&wb, (uint64_t)(restart - ii));
        }
    }
    return wb.used;
}

/* Chunk overhead: FOURCC(4) + ULEB128(payload_len) + payload_len + digest. */
static size_t chunk_on_disk(size_t payload_len, int chunk_digest_len)
{
    size_t n = 4;
    n += (size_t)uleb128_len((uint64_t)payload_len);
    n += payload_len;
    if (chunk_digest_len > 0)
        n += (size_t)chunk_digest_len;
    return n;
}

/* ---- SATE payload byte count ----
 *
 * Given the SATE chunk's file position and the array of SOCD chunk start
 * offsets (or 0 for never-observed signals), compute the SATE payload's
 * byte length. */
static size_t sate_payload_bytes(const struct rinex_satellite_data *sv,
    int n_obs, const size_t *socd_offsets, size_t sate_file_pos)
{
    struct cbuf wb;
    int ii, prev_end;

    cbuf_init(&wb);
    cbuf_skip(&wb, 4); /* satellite name + '\0' */

    for (ii = 0; ii < n_obs; ++ii)
    {
        if (socd_offsets[ii] == 0)
            cbuf_sleb128(&wb, 0);
        else
            cbuf_sleb128(&wb,
                (int64_t)socd_offsets[ii] - (int64_t)sate_file_pos);
    }

    cbuf_uleb128(&wb, (uint64_t)(sv->when_used - 1));
    prev_end = 0;
    for (ii = 0; ii < sv->when_used; ++ii)
    {
        int absent = sv->when[ii].start - prev_end;
        int present = sv->when[ii].end - sv->when[ii].start;
        cbuf_uleb128(&wb, (uint64_t)absent);
        cbuf_uleb128(&wb, (uint64_t)(present - 1));
        prev_end = sv->when[ii].end;
    }
    return wb.used;
}

/* ---- SDIR payload byte count ---- */

static size_t sdir_payload_bytes(size_t epoc_offset, size_t evtf_offset,
    const struct sdir_entry *entries, int n_entries)
{
    struct cbuf wb;
    int ii;
    cbuf_init(&wb);
    cbuf_uleb128(&wb, (uint64_t)epoc_offset);
    cbuf_uleb128(&wb, (uint64_t)evtf_offset);
    for (ii = 0; ii < n_entries; ++ii)
    {
        cbuf_skip(&wb, 3); /* name */
        cbuf_uleb128(&wb, (uint64_t)entries[ii].sate_offset);
    }
    return wb.used;
}

/* ---- Per-file context: parse-once data ---- */

/* One way to code a SOC2 chunk's observations: without a predictor, or
 * with one.  Everything here is independent of the block-size tuple. */
struct soc2_cand
{
    int64_t *seq;          /* obs_count entries: scaled residual, or a marker */
    int      coded_count;  /* entries of seq[] that are not markers */
    size_t   pred_bytes;   /* predictor description */
    size_t   marker_bytes; /* absent-value and unpredicted-value blocks */
};

/* Per-signal cache: tuple-independent data for one (sv, sig) pair. */
struct sig_cache
{
    /* Owned, freed by ctx_free. */
    int64_t *full_scaled;    /* obs_count entries */
    int64_t *present_scaled; /* present_count entries (we don't actually need this after delta) */
    int64_t *delta_matrix;   /* 8 * present_count entries; NULL if present_count == 0 */
    uint8_t *all_bw;         /* 8 * present_count entries; NULL if present_count == 0 */
    int      obs_count;
    int      present_count;
    int64_t  obs_gcd;
    int      single_run;
    int      sig_idx;

    /* Tuple-independent payload prefix (before the packed bytes): obs_name +
     * count-minus-1 + lli RLE + ssi RLE. */
    size_t fixed_payload_bytes;

    /* If single_run, packed_bytes prefix (order header + init values)
     * is added in compute_socd_payload_size_cached() since order varies
     * with tuple. */

    /* --soc2 only: SOC2 payload prefix before the predictor fields
     * (obs_name + count-minus-1 + LLI RLE + mode + SSI RLE), and the
     * candidate codings (cand[0] has no predictor). */
    size_t soc2_prefix_bytes;
    struct soc2_cand soc2[2];
    int n_soc2;

    /* --fixed-order only: delta order plus one, once chosen ([0] for
     * SOCD, [1 + cc] for SOC2 candidate cc); zero until then. */
    unsigned char order_plus1[3];
};

struct sv_cache
{
    const struct rinex_satellite_data *sv;
    int n_obs;
    int n_sigs_observed; /* sigs with start >= 0 */
    int sys_idx;
    struct sig_cache *sigs; /* n_obs entries; entries with start<0 are zeroed */
};

struct file_ctx
{
    char *filename;
    struct rinex_data data;
    int loaded;
    int total_svs;
    struct sv_cache *svs;  /* total_svs entries */
    size_t rhdr_bytes;
    size_t epoc_bytes;
    size_t evtf_total_bytes;
    size_t fixed_pre_first_socd; /* SRNX + RHDR + EPOC + EVTFs on disk */
    int epo2;              /* nonzero to write EPO2 rather than EPOC */
    int chunk_digest_len;
    int file_digest_len;
    /* --soc2 only: GLONASS frequency channel by slot (index 1..99), from
     * the GLONASS SLOT / FRQ # header record, or GLO_CHAN_UNKNOWN. */
    signed char glo_chan[100];
};


static void sig_cache_free(struct sig_cache *sc)
{
    int ii;
    free(sc->full_scaled);
    free(sc->present_scaled);
    free(sc->delta_matrix);
    free(sc->all_bw);
    for (ii = 0; ii < sc->n_soc2; ++ii)
        free(sc->soc2[ii].seq);
    memset(sc, 0, sizeof *sc);
}

static void ctx_free(struct file_ctx *ctx)
{
    int ss;
    if (!ctx) return;
    if (ctx->loaded)
        free_rinex_data(&ctx->data);
    if (ctx->svs)
    {
        for (ss = 0; ss < ctx->total_svs; ++ss)
        {
            int jj;
            if (ctx->svs[ss].sigs)
            {
                for (jj = 0; jj < ctx->svs[ss].n_obs; ++jj)
                    sig_cache_free(&ctx->svs[ss].sigs[jj]);
                free(ctx->svs[ss].sigs);
            }
        }
        free(ctx->svs);
    }
    free(ctx->filename);
    memset(ctx, 0, sizeof *ctx);
}

/* ---- SOC2 preparation (--soc2) ---- */

/** Prepare SOC2 candidates and SSI coding for every signal of \a svc,
 * using the shared soc2_plan_sv(). */
static int soc2_prepare_sv(struct file_ctx *ctx, struct sv_cache *svc,
    const struct rinex_system_data *p_sys)
{
    const struct rinex_data *data = &ctx->data;
    const struct rinex_satellite_data *sv = svc->sv;
    int count = sv->obs_used, n_obs = svc->n_obs;
    struct soc2_plan *plans;
    int64_t *t7;
    unsigned char *sym;
    int jj;

    t7 = malloc((size_t)count * sizeof *t7);
    plans = malloc((size_t)n_obs * sizeof *plans);
    sym = malloc((size_t)count);
    if (!t7 || !plans || !sym
        || soc2_plan_sv(data, sv, p_sys, ctx->glo_chan, ctx->epo2, t7, plans) != 0)
    {
        fprintf(stderr, "Out of memory\n");
        free(t7); free(plans); free(sym);
        return -1;
    }

    for (jj = 0; jj < n_obs; ++jj)
    {
        struct sig_cache *sc = &svc->sigs[jj];
        const struct soc2_plan *plan = &plans[jj];
        const int64_t *obs;
        const char *ssi_arr;
        struct soc2_pred none = {0, 0, 0, 1, 0, 0};
        size_t ssi_plain, ssi_pred;
        int cc;

        if (sv->start[jj] < 0)
            continue;
        obs = data->obs + sv->start[jj];
        ssi_arr = data->ssi + sv->start[jj];

        /* Mode value plus SSIs: a plain eleven-symbol RLE, or a
         * twelve-symbol RLE against an S observation on the same band.
         * The predictor kind occupies the mode's low two bits, so it never
         * changes the mode's ULEB128 length. */
        soc2_ssi_symbols(sym, ssi_arr, NULL, count);
        ssi_plain = 1 + rle_symbols_bytes(sym, count, 11);
        ssi_pred = ssi_plain;
        if (plan->s_ref >= 0)
        {
            soc2_ssi_symbols(sym, ssi_arr, data->obs + sv->start[plan->s_ref], count);
            ssi_pred = (size_t)uleb128_len(((uint64_t)plan->s_ref + 1) << 2)
                + rle_symbols_bytes(sym, count, 12);
        }
        sc->soc2_prefix_bytes = 8 + (size_t)uleb128_len((uint64_t)(count - 1))
            + rle_indicator_bytes(data->lli + sv->start[jj], count)
            + (ssi_pred < ssi_plain ? ssi_pred : ssi_plain);

        sc->n_soc2 = plan->pred.kind != SRNX_PRED_NONE ? 2 : 1;
        for (cc = 0; cc < sc->n_soc2; ++cc)
        {
            struct soc2_cand *cand = &sc->soc2[cc];
            const struct soc2_pred *pr = cc ? &plan->pred : &none;
            cand->seq = malloc((size_t)count * sizeof *cand->seq);
            if (!cand->seq)
            {
                fprintf(stderr, "Out of memory\n");
                free(t7); free(plans); free(sym);
                return -1;
            }
            cand->coded_count = soc2_build_seq(cand->seq, obs, count,
                sc->obs_gcd, pr, cc ? data->obs + sv->start[pr->ref] : NULL, t7);
            cand->pred_bytes = soc2_pred_bytes(pr);
            cand->marker_bytes = soc2_marker_bytes(cand->seq, obs, count,
                sc->obs_gcd);
        }
    }

    free(t7);
    free(plans);
    free(sym);
    return 0;
}

/** Load a RINEX file and precompute everything that does not depend on
 * the block-size tuple: delta matrices, per-order bit-widths, RLE byte
 * counts, plus the (tuple-independent) byte sizes of SRNX/RHDR/EPOC/EVTF.
 * Returns 0 on success, -1 on error (message printed to stderr). */
static int ctx_load(struct file_ctx *ctx, const char *filename)
{
    struct input_file in;
    const char *err;
    int sys_idx, keep_events = 0;
    int sv_count = 0;

    memset(ctx, 0, sizeof *ctx);
    ctx->filename = strdup(filename);

    /* Store flag-1 epochs as rnx2srnx would. */
    err = open_input(&in, filename);
    if (!err)
        err = load_epochs(&in, input_has_old_restarts(&in, NULL), &ctx->data,
            &keep_events);
    close_input(&in);
    if (err)
    {
        fprintf(stderr, "Unable to load %s: %s\n", filename, err);
        return -1;
    }
    ctx->loaded = 1;
    if (keep_events && epochs_have_ps(&ctx->data))
    {
        fprintf(stderr, "%s: epochs span too long for EPO2\n", filename);
        return -1;
    }
    if (rinex_settle_restarts(&ctx->data, keep_events))
    {
        fprintf(stderr, "Unable to load %s: allocation failed\n", filename);
        return -1;
    }

    ctx->chunk_digest_len = rnx_digest_length(g_chunk_digest_id);
    if (ctx->chunk_digest_len < 0) ctx->chunk_digest_len = 0;
    ctx->file_digest_len  = rnx_digest_length(g_file_digest_id);
    if (ctx->file_digest_len < 0)  ctx->file_digest_len = 0;
    if (g_soc2)
        soc2_parse_glo_chan(ctx->data.file_header,
            ctx->data.file_header_len, ctx->glo_chan);

    /* Count active satellites. */
    for (sys_idx = 0; sys_idx < 32; ++sys_idx)
    {
        const struct rinex_system_data *p_sys = &ctx->data.sys[sys_idx];
        int sv_idx;
        if (p_sys->n_obs <= 0)
            continue;
        for (sv_idx = p_sys->sv.start; sv_idx < p_sys->sv.end; ++sv_idx)
        {
            const struct rinex_satellite_data *p_sv = ctx->data.sv[sv_idx];
            if (!p_sv || p_sv->obs_used <= 0)
                continue;
            sv_count++;
        }
    }
    ctx->total_svs = sv_count;
    ctx->svs = calloc((size_t)(sv_count > 0 ? sv_count : 1), sizeof *ctx->svs);
    if (!ctx->svs) { fprintf(stderr, "Out of memory\n"); return -1; }

    /* Compute tuple-independent chunk sizes. */
    ctx->rhdr_bytes = rhdr_payload_bytes(&ctx->data);
    ctx->epo2 = epochs_need_epo2(&ctx->data);
    if (ctx->epo2 && !rnx_epoch_ps_span_ok(ctx->data.epoch, (size_t)ctx->data.epoch_used))
    {
        fprintf(stderr, "%s: epochs span too long for EPO2\n", ctx->filename);
        return -1;
    }
    ctx->epoc_bytes = epoc_payload_bytes(&ctx->data, ctx->epo2);

    {
        int ii;
        size_t total = 0;
        for (ii = 0; ii < ctx->data.event_used; ++ii)
        {
            size_t payload = (size_t)uleb128_len(
                (uint64_t)ctx->data.event[ii].epoch_index)
                + (size_t)ctx->data.event[ii].text_len;
            total += chunk_on_disk(payload, ctx->chunk_digest_len);
        }
        ctx->evtf_total_bytes = total;
    }

    {
        size_t srnx_bytes = 4 + 1 + SRNX_PAYLOAD_SIZE
            + (size_t)ctx->chunk_digest_len; /* "SRNX" + ULEB(0x10) + payload + digest */
        size_t rhdr_disk = chunk_on_disk(ctx->rhdr_bytes, ctx->chunk_digest_len);
        size_t epoc_disk = chunk_on_disk(ctx->epoc_bytes, ctx->chunk_digest_len);
        ctx->fixed_pre_first_socd = srnx_bytes + rhdr_disk + epoc_disk
            + ctx->evtf_total_bytes;
    }

    /* Per-(sv, sig) tuple-independent precomputation. */
    {
        int ss = 0;
        for (sys_idx = 0; sys_idx < 32; ++sys_idx)
        {
            struct rinex_system_data *p_sys = &ctx->data.sys[sys_idx];
            int n_obs, sv_idx, jj;
            if (p_sys->n_obs <= 0)
                continue;
            n_obs = p_sys->n_obs;
            for (sv_idx = p_sys->sv.start; sv_idx < p_sys->sv.end; ++sv_idx)
            {
                struct rinex_satellite_data *p_sv = ctx->data.sv[sv_idx];
                struct sv_cache *svc;
                if (!p_sv || p_sv->obs_used <= 0)
                    continue;
                svc = &ctx->svs[ss++];
                svc->sv = p_sv;
                svc->n_obs = n_obs;
                svc->sys_idx = sys_idx;
                svc->sigs = calloc((size_t)n_obs, sizeof *svc->sigs);
                if (!svc->sigs)
                {
                    fprintf(stderr, "Out of memory\n");
                    return -1;
                }
                for (jj = 0; jj < n_obs; ++jj)
                {
                    struct sig_cache *sc = &svc->sigs[jj];
                    sc->sig_idx = jj;
                    if (p_sv->start[jj] < 0)
                        continue;
                    svc->n_sigs_observed++;

                    {
                        const int64_t *obs_arr = ctx->data.obs + p_sv->start[jj];
                        const char *lli_arr  = ctx->data.lli + p_sv->start[jj];
                        const char *ssi_arr  = ctx->data.ssi + p_sv->start[jj];
                        int obs_count = p_sv->obs_used;
                        int ii, present_count = 0;
                        int64_t obs_gcd = 0;
                        int single_run;
                        size_t fixed = 0;

                        sc->obs_count = obs_count;
                        sc->full_scaled = malloc((size_t)obs_count
                            * sizeof *sc->full_scaled);
                        if (!sc->full_scaled)
                        { fprintf(stderr, "Out of memory\n"); return -1; }

                        for (ii = 0; ii < obs_count; ++ii)
                            if (obs_arr[ii] != INT64_MIN)
                                obs_gcd = gcd(obs_gcd, obs_arr[ii]);
                        if (obs_gcd <= 0 || obs_gcd > 1000000)
                            obs_gcd = 1;
                        sc->obs_gcd = obs_gcd;

                        for (ii = 0; ii < obs_count; ++ii)
                        {
                            if (obs_arr[ii] == INT64_MIN)
                                sc->full_scaled[ii] = INT64_MIN;
                            else
                            {
                                sc->full_scaled[ii] = obs_arr[ii] / obs_gcd;
                                present_count++;
                            }
                        }
                        sc->present_count = present_count;
                        sc->single_run = single_run =
                            (present_count == obs_count);

                        /* SOCD delta matrices (not needed with --soc2,
                         * whose candidates are built per satellite below). */
                        if (present_count > 0 && !g_soc2)
                        {
                            int64_t *present_scaled;
                            int64_t *dm;
                            uint8_t *abw;
                            int kk;
                            present_scaled = malloc((size_t)present_count
                                * sizeof *present_scaled);
                            dm = malloc(8 * (size_t)present_count
                                * sizeof *dm);
                            abw = malloc(8 * (size_t)present_count);
                            if (!present_scaled || !dm || !abw)
                            { fprintf(stderr, "Out of memory\n"); return -1; }
                            present_count = 0;
                            for (ii = 0; ii < obs_count; ++ii)
                                if (sc->full_scaled[ii] != INT64_MIN)
                                    present_scaled[present_count++] =
                                        sc->full_scaled[ii];
                            compute_delta_matrix(dm, present_scaled,
                                present_count);
                            /* per-order bit-widths. */
                            for (kk = 0; kk < 8; ++kk)
                            {
                                const int64_t *vals = dm
                                    + (size_t)kk * present_count;
                                uint8_t *bw = abw + (size_t)kk * present_count;
                                int qq;
                                for (qq = 0; qq < present_count; ++qq)
                                    bw[qq] = twos_comp_bw(vals[qq]);
                            }
                            sc->present_scaled = present_scaled;
                            sc->delta_matrix = dm;
                            sc->all_bw = abw;
                        }

                        /* Tuple-independent payload prefix bytes. */
                        fixed += 8; /* obs_name */
                        fixed += (size_t)uleb128_len((uint64_t)(obs_count - 1));
                        fixed += rle_indicator_bytes(lli_arr, obs_count);
                        fixed += rle_indicator_bytes(ssi_arr, obs_count);
                        sc->fixed_payload_bytes = fixed;
                        (void)single_run;
                    }
                }
                if (g_soc2 && soc2_prepare_sv(ctx, svc, p_sys) != 0)
                    return -1;
            }
        }
    }
    return 0;
}

/* Stride within cached delta_matrix / all_bw is the per-sig present_count,
 * so dp_core can be invoked with stride == cap by copying into scratch.
 * Simpler: copy the relevant order's bw/vals slice into scratch arrays
 * sized for the slice, since dp_core uses scratch->cap as the SPT stride. */
static int64_t dp_with_cache(struct scratch *scratch,
    const int64_t *delta_matrix, const uint8_t *all_bw, int present_count,
    int order, int start, int run_len)
{
    if (run_len <= 0)
        return 0;
    scratch_reserve(scratch, (size_t)run_len);
    return dp_core(scratch,
        delta_matrix + (size_t)order * present_count + start,
        all_bw + (size_t)order * present_count + start,
        run_len, NULL);
}

/* Same as select_delta_order but operating on a cached delta_matrix / all_bw
 * (stride = present_count rather than scratch->cap).
 *
 * \a *out_best_dp_cost receives the dp_core-only cost for the chosen order
 * (init bytes are added by the caller). */
static int select_delta_order_cached(struct scratch *scratch,
    const int64_t *delta_matrix, const uint8_t *all_bw, int present_count,
    int64_t *out_best_dp_cost)
{
    int best_order = 0;
    int64_t best_dp;
    int64_t best_total;
    int ord, no_improve;

    best_dp = dp_with_cache(scratch, delta_matrix, all_bw, present_count,
        0, 0, present_count);
    best_total = best_dp; /* order 0: no init bytes */
    no_improve = 0;
    for (ord = 1; ord <= 7 && ord < present_count; ++ord)
    {
        int64_t dp_cost = dp_with_cache(scratch, delta_matrix, all_bw,
            present_count, ord, 0, present_count);
        int64_t total = (int64_t)ord + dp_cost;
        if (total < best_total)
        {
            best_total = total;
            best_dp = dp_cost;
            best_order = ord;
            no_improve = 0;
        }
        else if (++no_improve >= 2)
            break;
    }
    if (out_best_dp_cost)
        *out_best_dp_cost = best_dp;
    return best_order;
}

/** Compute SOCD payload bytes for one signal using cached per-signal data. */
static size_t socd_payload_bytes_cached(struct scratch *scratch,
    struct sig_cache *sc)
{
    size_t packed = 0;
    int order = 0;
    int64_t whole_cost = 0;

    if (sc->obs_count == 0)
        return 0;

    if (sc->present_count > 0 && g_fixed_order && sc->order_plus1[0])
    {
        order = sc->order_plus1[0] - 1;
        if (sc->single_run)
            whole_cost = dp_with_cache(scratch, sc->delta_matrix, sc->all_bw,
                sc->present_count, order, 0, sc->present_count);
    }
    else if (sc->present_count > 0)
    {
        order = select_delta_order_cached(scratch, sc->delta_matrix,
            sc->all_bw, sc->present_count, &whole_cost);
        sc->order_plus1[0] = (unsigned char)(order + 1);
    }

    if (sc->obs_gcd > 1)
    {
        packed += (size_t)uleb128_len((uint64_t)(order + 8));
        packed += (size_t)uleb128_len((uint64_t)sc->obs_gcd);
    }
    else
    {
        packed += (size_t)uleb128_len((uint64_t)order);
    }
    packed += (size_t)order;

    if (sc->present_count == 0)
    {
        packed += 1 + (size_t)uleb128_len((uint64_t)(sc->obs_count - 1));
    }
    else if (sc->single_run)
    {
        packed += (size_t)whole_cost;
    }
    else
    {
        int ii = 0, pi = 0;
        while (ii < sc->obs_count)
        {
            if (sc->full_scaled[ii] == INT64_MIN)
            {
                int absent_len = 0;
                while (ii + absent_len < sc->obs_count
                    && sc->full_scaled[ii + absent_len] == INT64_MIN)
                    absent_len++;
                packed += 1 + (size_t)uleb128_len((uint64_t)(absent_len - 1));
                ii += absent_len;
            }
            else
            {
                int run_end = ii;
                int run_len;
                int64_t cost;
                while (run_end < sc->obs_count
                    && sc->full_scaled[run_end] != INT64_MIN)
                    run_end++;
                run_len = run_end - ii;
                cost = dp_with_cache(scratch, sc->delta_matrix, sc->all_bw,
                    sc->present_count, order, pi, run_len);
                packed += (size_t)cost;
                pi += run_len;
                ii = run_end;
            }
        }
    }
    return sc->fixed_payload_bytes
        + (size_t)uleb128_len((uint64_t)packed) + packed;
}

/** Compute SOC2 payload bytes for one signal: the cheaper of its
 * candidate codings under the current tuple. */
static size_t soc2_payload_bytes_cached(struct scratch *scratch,
    struct sig_cache *sc)
{
    size_t best = SIZE_MAX;
    int cc;

    scratch_reserve(scratch, (size_t)sc->obs_count);
    for (cc = 0; cc < sc->n_soc2; ++cc)
    {
        const struct soc2_cand *cand = &sc->soc2[cc];
        int64_t *coded = scratch->present_scaled;
        int64_t *dm = scratch->delta_matrix;
        int64_t whole_cost = 0;
        size_t packed = 0, payload;
        int order = 0, n_coded = 0, ii;

        for (ii = 0; ii < sc->obs_count; ++ii)
            if (cand->seq[ii] > SOC2_UNPRED)
                coded[n_coded++] = cand->seq[ii];
        if (n_coded > 0)
        {
            compute_delta_matrix(dm, coded, n_coded);
            if (g_fixed_order && sc->order_plus1[1 + cc])
            {
                order = sc->order_plus1[1 + cc] - 1;
                if (n_coded == sc->obs_count)
                    whole_cost = dp_core_rice(scratch,
                        dm + (size_t)order * n_coded, n_coded);
            }
            else
            {
                order = select_delta_order_rice(scratch, dm, n_coded,
                    &whole_cost);
                sc->order_plus1[1 + cc] = (unsigned char)(order + 1);
            }
        }

        if (sc->obs_gcd > 1)
        {
            packed += (size_t)uleb128_len((uint64_t)(order + 8));
            packed += (size_t)uleb128_len((uint64_t)sc->obs_gcd);
        }
        else
            packed += (size_t)uleb128_len((uint64_t)order);
        packed += (size_t)order;
        packed += cand->marker_bytes;

        if (n_coded == sc->obs_count)
            packed += (size_t)whole_cost;
        else if (n_coded > 0)
        {
            /* Blocks cannot span an absent or unpredicted marker. */
            const int64_t *row = dm + (size_t)order * n_coded;
            int pi = 0;
            ii = 0;
            while (ii < sc->obs_count)
            {
                int run_end = ii;
                while (run_end < sc->obs_count && cand->seq[run_end] > SOC2_UNPRED)
                    run_end++;
                if (run_end > ii)
                {
                    packed += (size_t)dp_core_rice(scratch, row + pi, run_end - ii);
                    pi += run_end - ii;
                    ii = run_end;
                }
                else
                    ii++;
            }
        }

        payload = sc->soc2_prefix_bytes + cand->pred_bytes
            + (size_t)uleb128_len((uint64_t)packed) + packed;
        if (payload < best)
            best = payload;
    }
    return best;
}

/* ---- Per-tuple total file bytes ---- */

static size_t total_bytes_for_tuple(struct scratch *scratch,
    const struct file_ctx *ctx)
{
    size_t offset = ctx->fixed_pre_first_socd;
    int ss, jj;
    int n_sdir_entries = 0;
    struct sdir_entry *sdir_entries;

    sdir_entries = calloc((size_t)(ctx->total_svs > 0 ? ctx->total_svs : 1),
        sizeof *sdir_entries);
    if (!sdir_entries)
    {
        fprintf(stderr, "Out of memory\n");
        exit(EXIT_FAILURE);
    }

    for (ss = 0; ss < ctx->total_svs; ++ss)
    {
        struct sv_cache *svc = &ctx->svs[ss];
        size_t *socd_offsets;
        size_t sate_pos, sate_payload, sate_disk;

        socd_offsets = calloc((size_t)svc->n_obs, sizeof *socd_offsets);
        if (!socd_offsets)
        {
            fprintf(stderr, "Out of memory\n");
            exit(EXIT_FAILURE);
        }
        for (jj = 0; jj < svc->n_obs; ++jj)
        {
            struct sig_cache *sc = &svc->sigs[jj];
            size_t payload, disk;
            if (svc->sv->start[jj] < 0)
            {
                socd_offsets[jj] = 0;
                continue;
            }
            payload = g_soc2 ? soc2_payload_bytes_cached(scratch, sc)
                             : socd_payload_bytes_cached(scratch, sc);
            disk    = chunk_on_disk(payload, ctx->chunk_digest_len);
            socd_offsets[jj] = offset;
            offset += disk;
        }

        sate_pos = offset;
        sate_payload = sate_payload_bytes(svc->sv, svc->n_obs, socd_offsets, sate_pos);
        sate_disk = chunk_on_disk(sate_payload, ctx->chunk_digest_len);
        free(socd_offsets);

        memcpy(sdir_entries[n_sdir_entries].name, svc->sv->id, 4);
        sdir_entries[n_sdir_entries].sate_offset = sate_pos;
        n_sdir_entries++;
        offset += sate_disk;
    }

    {
        size_t epoc_offset = 4 + 1 + SRNX_PAYLOAD_SIZE
            + (size_t)ctx->chunk_digest_len /* SRNX */
            + chunk_on_disk(ctx->rhdr_bytes, ctx->chunk_digest_len);
        size_t evtf_offset = ctx->data.event_used > 0
            ? epoc_offset + chunk_on_disk(ctx->epoc_bytes, ctx->chunk_digest_len)
            : 0;
        size_t sdir_payload = sdir_payload_bytes(epoc_offset, evtf_offset,
            sdir_entries, n_sdir_entries);
        size_t sdir_disk = chunk_on_disk(sdir_payload, ctx->chunk_digest_len);
        offset += sdir_disk;
    }
    offset += (size_t)ctx->file_digest_len;

    free(sdir_entries);
    return offset;
}

/* ---- Tuple parsing ---- */

static int parse_tuple(const char *s, int out[MAX_TUPLE_LEN], int *out_n)
{
    int n = 0;
    const char *p = s;
    while (*p)
    {
        char *endp;
        long v;
        if (n >= MAX_TUPLE_LEN)
        {
            fprintf(stderr, "Tuple too long (max %d): %s\n", MAX_TUPLE_LEN, s);
            return -1;
        }
        v = strtol(p, &endp, 10);
        if (endp == p || v <= 0 || (v % 8) != 0 || v > 65536)
        {
            fprintf(stderr, "Bad tuple value at '%s' (must be 8*N, 8..65536)\n",
                p);
            return -1;
        }
        out[n++] = (int)v;
        p = endp;
        if (*p == ',') p++;
        else if (*p && !isspace((unsigned char)*p))
        {
            fprintf(stderr, "Unexpected character '%c' in tuple '%s'\n",
                *p, s);
            return -1;
        }
        else if (isspace((unsigned char)*p))
            break;
    }
    if (n == 0)
    {
        fprintf(stderr, "Empty tuple\n");
        return -1;
    }
    /* Verify ascending order. */
    {
        int ii;
        for (ii = 1; ii < n; ++ii)
            if (out[ii] <= out[ii - 1])
            {
                fprintf(stderr, "Tuple must be strictly ascending: %s\n", s);
                return -1;
            }
    }
    /* Must include 8 as the smallest member. */
    if (out[0] != 8)
    {
        fprintf(stderr, "Tuple must include 8 as smallest member: %s\n", s);
        return -1;
    }
    *out_n = n;
    return 0;
}

/* Tuple list storage. */
struct tuple_entry
{
    int  cand[MAX_TUPLE_LEN];
    int  n;
};

struct tuple_list
{
    struct tuple_entry *entries;
    int n;
    int cap;
};

static void tuple_list_init(struct tuple_list *tl)
{
    tl->entries = NULL;
    tl->n = 0;
    tl->cap = 0;
}

static void tuple_list_free(struct tuple_list *tl)
{
    free(tl->entries);
    tl->entries = NULL;
    tl->n = tl->cap = 0;
}

static void tuple_list_push(struct tuple_list *tl, const int cand[MAX_TUPLE_LEN], int n)
{
    if (tl->n == tl->cap)
    {
        tl->cap = tl->cap ? tl->cap * 2 : 16;
        tl->entries = xrealloc(tl->entries, (size_t)tl->cap * sizeof *tl->entries);
    }
    memcpy(tl->entries[tl->n].cand, cand, sizeof tl->entries[tl->n].cand);
    tl->entries[tl->n].n = n;
    tl->n++;
}

static int tuple_list_load_file(struct tuple_list *tl, const char *path)
{
    FILE *fp = fopen(path, "r");
    char line[1024];
    if (!fp)
    {
        fprintf(stderr, "Unable to open tuples file %s\n", path);
        return -1;
    }
    while (fgets(line, sizeof line, fp))
    {
        int cand[MAX_TUPLE_LEN];
        int n = 0;
        char *trim = line;
        /* skip leading whitespace */
        while (*trim && isspace((unsigned char)*trim)) trim++;
        if (*trim == '\0' || *trim == '#')
            continue;
        if (parse_tuple(trim, cand, &n) != 0)
        {
            fclose(fp);
            return -1;
        }
        tuple_list_push(tl, cand, n);
    }
    fclose(fp);
    return 0;
}

/* ---- Tuple display for output ---- */
static void format_tuple(char *buf, size_t buflen, const int cand[], int n)
{
    int ii;
    size_t pos = 0;
    for (ii = 0; ii < n; ++ii)
    {
        int written = snprintf(buf + pos, buflen - pos,
            ii == 0 ? "%d" : "-%d", cand[ii]);
        if (written <= 0 || (size_t)written >= buflen - pos)
            break;
        pos += (size_t)written;
    }
}

/* ---- main ---- */
static void usage(FILE *out, const char *argv0)
{
    fprintf(out,
        "Usage: %s [--chunk-digest=<id>] [--file-digest=<id>]\n"
        "          [--tuple=N1,N2,...] [--tuples-file=PATH] [--soc2] [--fixed-order]\n"
        "          [--order-search=scan|guess] [--order-margin=<percent|off>]\n"
        "          [--max-sleb-run=<N>] [--max-block=<N>] [--timing] [--help] <input> ...\n",
        argv0);
}

int main(int argc, char *argv[])
{
    int status = EXIT_SUCCESS;
    struct tuple_list tuples;
    struct scratch scratch;
    int ii;
    int first_pos_arg = -1;
    int verbose_timing = 0;

    tuple_list_init(&tuples);
    scratch_init(&scratch);

    for (ii = 1; ii < argc; ++ii)
    {
        const char *arg = argv[ii];
        if (parse_digest_flag(arg, "--chunk-digest=", &g_chunk_digest_id))
            continue;
        if (parse_digest_flag(arg, "--file-digest=", &g_file_digest_id))
            continue;
        if (!strcmp(arg, "--help"))
        {
            usage(stdout, argv[0]);
            return EXIT_SUCCESS;
        }
        if (!strncmp(arg, "--tuple=", 8))
        {
            int cand[MAX_TUPLE_LEN]; int n = 0;
            if (parse_tuple(arg + 8, cand, &n) != 0)
                return EXIT_FAILURE;
            tuple_list_push(&tuples, cand, n);
            continue;
        }
        if (!strncmp(arg, "--tuples-file=", 14))
        {
            if (tuple_list_load_file(&tuples, arg + 14) != 0)
                return EXIT_FAILURE;
            continue;
        }
        if (!strcmp(arg, "--timing"))
        {
            verbose_timing = 1;
            continue;
        }
        if (!strcmp(arg, "--soc2"))
        {
            g_soc2 = 1;
            continue;
        }
        if (!strcmp(arg, "--fixed-order"))
        {
            g_fixed_order = 1;
            continue;
        }
        if (parse_order_search(arg)
            || parse_margin(arg, "--order-margin=", &g_order_margin)
            || parse_margin(arg, "--pred-margin=", &g_pred_margin))
            continue;
        if (!strncmp(arg, "--max-sleb-run=", 15))
        {
            char *end;
            long v = strtol(arg + 15, &end, 10);
            if (*end != '\0' || v < 1 || v > INT_MAX)
            {
                fprintf(stderr, "Invalid --max-sleb-run value '%s'\n", arg + 15);
                return EXIT_FAILURE;
            }
            g_max_sleb_run = (int)v;
            continue;
        }
        if (!strncmp(arg, "--max-block=", 12))
        {
            char *end;
            long v = strtol(arg + 12, &end, 10);
            if (*end != '\0' || v < 8 || v > 65536)
            {
                fprintf(stderr, "Invalid --max-block value '%s' (must be 8..65536)\n",
                        arg + 12);
                return EXIT_FAILURE;
            }
            /* Must be a power of 2 for sparse table alignment. */
            if ((v & (v - 1)) != 0)
            {
                fprintf(stderr, "--max-block must be a power of 2\n");
                return EXIT_FAILURE;
            }
            g_max_block = (int)v;
            continue;
        }
        if (!strcmp(arg, "--"))
        {
            first_pos_arg = ii + 1;
            break;
        }
        if (arg[0] == '-' && arg[1] != '\0')
        {
            fprintf(stderr, "Unknown option '%s'\n", arg);
            return EXIT_FAILURE;
        }
        first_pos_arg = ii;
        break;
    }

    if (first_pos_arg < 0)
    {
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }
    if (tuples.n == 0)
    {
        fprintf(stderr,
            "No tuples specified; use --tuple= or --tuples-file=.\n");
        return EXIT_FAILURE;
    }

    /* Validate tuples against the final --max-block value now that all
     * arguments (which may specify --max-block after --tuple=) have
     * been parsed. */
    for (ii = 0; ii < tuples.n; ++ii)
    {
        int jj;
        for (jj = 0; jj < tuples.entries[ii].n; ++jj)
        {
            if (tuples.entries[ii].cand[jj] > g_max_block)
            {
                fprintf(stderr, "Block size %d exceeds --max-block=%d\n",
                    tuples.entries[ii].cand[jj], g_max_block);
                return EXIT_FAILURE;
            }
        }
    }
    g_max_levels = compute_max_levels(g_max_block);

    for (ii = first_pos_arg; ii < argc; ++ii)
    {
        struct file_ctx ctx;
        struct timespec t0, t1, t2;
        int tt;

        clock_gettime(CLOCK_MONOTONIC, &t0);
        if (ctx_load(&ctx, argv[ii]) != 0)
        {
            ctx_free(&ctx);
            status = EXIT_FAILURE;
            continue;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);

        for (tt = 0; tt < tuples.n; ++tt)
        {
            char tup_buf[MAX_TUPLE_LEN * 8];
            size_t total;
            int kk;
            for (kk = 0; kk < tuples.entries[tt].n; ++kk)
                g_cand[kk] = tuples.entries[tt].cand[kk];
            g_n_cand = tuples.entries[tt].n;

            total = total_bytes_for_tuple(&scratch, &ctx);
            format_tuple(tup_buf, sizeof tup_buf, g_cand, g_n_cand);
            printf("%s\t%s\t%zu\n", argv[ii], tup_buf, total);
        }
        clock_gettime(CLOCK_MONOTONIC, &t2);

        if (verbose_timing)
        {
            double parse_ms = (t1.tv_sec - t0.tv_sec) * 1000.0
                + (t1.tv_nsec - t0.tv_nsec) / 1e6;
            double dp_ms    = (t2.tv_sec - t1.tv_sec) * 1000.0
                + (t2.tv_nsec - t1.tv_nsec) / 1e6;
            fprintf(stderr,
                "# %s parse=%.1fms tuples=%d total_eval=%.1fms eval_per_tuple=%.1fms\n",
                argv[ii], parse_ms, tuples.n, dp_ms,
                tuples.n > 0 ? dp_ms / tuples.n : 0.0);
        }
        fflush(stdout);
        ctx_free(&ctx);
    }

    scratch_free(&scratch);
    tuple_list_free(&tuples);
    return status;
}

#endif /* defined(RNX2SRNX_SEARCH) */
