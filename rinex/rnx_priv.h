/* rnx_priv.h - Private definitions for RINEX observation parsing.
 * Copyright 2020 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#if !defined(RNX_PRIV_H_a03d7227_442c_4822_a2d2_04bd8c5ff3e4)
#define RNX_PRIV_H_a03d7227_442c_4822_a2d2_04bd8c5ff3e4

#include <fcntl.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "rinex/rinex.h"
#include "rinex/rinex_load.h"
#include "rinex/srnx.h"

/** RINEX_EXTRA is the extra length of stream buffers to ease vectorization. */
#define RINEX_EXTRA 80

/** BLOCK_SIZE is how much data we normally try to read into a buffer. */
#define BLOCK_SIZE (1024 * 1024 - RINEX_EXTRA)

/** RNX_META_FLAG is used to flag special values in rinex_parser.obs[]. */
#define RNX_META_FLAG INT64_MIN

/* Bit-matrix block sizes selected by the high 3 bits of a SOCD
 * block-header byte (indexes 0..6; index 7 selects the special
 * codes 0xE0-0xFF).  All values are multiples of 8. */
#define RNX_N_BLOCK_SIZES 7
static const int rnx_block_sizes[RNX_N_BLOCK_SIZES] = {
    8, 16, 24, 32, 40, 48, 112
};

/* Split-Rice block sizes selected by the high 3 bits of a SOC2
 * block-header byte; the low 5 bits are the Rice parameter. */
static const int rnx_rice_block_sizes[RNX_N_BLOCK_SIZES] = {
    8, 24, 56, 144, 240, 640, 2048
};
#define RNX_MAX_RICE_BLOCK 2048
#define RNX_RICE_MAX_R 31

/* SOC2 block codes beyond the SOCD set. */
#define SRNX_BLOCK_RESET   0xFB
#define SRNX_BLOCK_UNPRED  0xFC

/* SOC2 and SOC3 predictor kinds and Doppler stencils. */
#define SRNX_PRED_NONE  0
#define SRNX_PRED_VALUE 1
#define SRNX_PRED_RATE  2
/* SOC3 kinds that use a receiver clock column from the RCLK chunk. */
#define SRNX_PRED_CLOCK 3
#define SRNX_PRED_RATE_CLOCK 4

/** Most columns that an RCLK chunk may have. */
#define SRNX_MAX_CLOCKS 16

/** Exact floor(\a un / \a ud).  Most SOC2 predictions fit 64-bit hardware
 * division; the rest use a double-precision estimate corrected by an
 * exact remainder, falling back to 128-bit division (a slow library call
 * on most targets) only if the estimate is far off. */
static inline uint64_t rnx_udiv128(unsigned __int128 un, unsigned __int128 ud)
{
    if ((un >> 64) == 0 && (ud >> 64) == 0)
        return (uint64_t)un / (uint64_t)ud;
    if ((ud >> 64) == 0 && (uint64_t)(un >> 64) < (uint64_t)ud)
    {
        double est = ((double)(uint64_t)(un >> 64) * 18446744073709551616.0
            + (double)(uint64_t)un) / (double)(uint64_t)ud;
        if (est < 1.8e19)
        {
            uint64_t qq = (uint64_t)est;
            __int128 rem = (__int128)un - (__int128)qq * (__int128)ud;
            int iter;
            for (iter = 0; iter < 8 && rem < 0; ++iter)
            {
                qq--;
                rem += (__int128)ud;
            }
            for (; iter < 8 && rem >= (__int128)ud; ++iter)
            {
                qq++;
                rem -= (__int128)ud;
            }
            if (rem >= 0 && rem < (__int128)ud)
                return qq;
        }
    }
    return (uint64_t)(un / ud);
}

/** Divide, rounding to the nearest integer with ties away from zero,
 * as SOC2 predictions require.  \a den must be nonzero. */
static inline int64_t rnx_rdiv128(__int128 num, __int128 den)
{
    unsigned __int128 un, ud;
    uint64_t qq;
    int neg;

    if (den < 0)
    {
        num = -num;
        den = -den;
    }
    neg = num < 0;
    un = (unsigned __int128)(neg ? -num : num);
    ud = (unsigned __int128)den;
    qq = rnx_udiv128(un + ud / 2, ud);
    return (int64_t)(neg ? -qq : qq);
}

/** Bits of a SOC3 encoding schema above the delta order. */
#define SOC3_SCHEMA_SCALE   8
#define SOC3_SCHEMA_FILTER 16
#define SOC3_SCHEMA_LIMIT  32

/* SOC3 blocks and tokens.
 *
 * A block has a shift s and a table.  The low s bits of each ZigZag value u
 * are stored as in split-Rice blocks, and v = u >> s as a token: v itself if
 * it is less than RNX_TANS_DIRECT, else one of RNX_TANS_BUCKETS ranges that
 * double in size, with v's place in the range in as many raw bits, else
 * RNX_TANS_ESCAPE, with v - RNX_TANS_ESCAPED as a ULEB128 after the block's
 * low bits.  Tokens are coded by tANS, whose states carry over from block to
 * block, with RNX_TANS_LANES(n) interleaved states for n values. */
#define RNX_TANS_LOG 9
#define RNX_TANS_SIZE (1 << RNX_TANS_LOG)
#define RNX_TANS_STEP (RNX_TANS_SIZE / 2 + RNX_TANS_SIZE / 8 + 3)
#define RNX_TANS_TABLES 32
#define RNX_TANS_DIRECT 12
#define RNX_TANS_BUCKETS 6
#define RNX_TANS_ESCAPE (RNX_TANS_DIRECT + RNX_TANS_BUCKETS)
#define RNX_TANS_TOKENS (RNX_TANS_ESCAPE + 1)
#define RNX_TANS_ESCAPED (RNX_TANS_DIRECT - 1 + (1 << RNX_TANS_BUCKETS))
#define RNX_TANS_LANES(n) ((n) < 4096 ? 2 : 4)

/* A block's size code, in the high 3 bits of its first byte, is an index in
 * rnx_rice_block_sizes[] or this, for all of the values that are left (at
 * most RNX_MAX_RICE_BLOCK).  The low 5 bits are the shift.  The second byte
 * is the table. */
#define RNX_TANS_REST 7

/* A decoding table's entry for a state: the least v for its token, how many
 * raw bits to add to that, how many bits to add to the next state, the sum
 * of these two, and the least next state. */
#define RNX_TANS_ENTRY(next, bits, raw, base) \
    ((uint32_t)(next) << 21 | (uint32_t)((bits) + (raw)) << 16 \
        | (uint32_t)(bits) << 12 | (uint32_t)(raw) << 8 | (uint32_t)(base))
#define RNX_TANS_BASE(ee) ((ee) & 0xFF)
#define RNX_TANS_RAW(ee) ((ee) >> 8 & 0xF)
#define RNX_TANS_BITS(ee) ((ee) >> 12 & 0xF)
#define RNX_TANS_TOTAL(ee) ((ee) >> 16 & 0x1F)
#define RNX_TANS_NEXT(ee) ((ee) >> 21)

extern const uint16_t rnx_tans_freq[RNX_TANS_TABLES][RNX_TANS_TOKENS];

/** Returns the decoding tables, building them on the first call. */
const uint32_t (*rnx_tans_tables(void))[RNX_TANS_SIZE];

/** Largest numerator and denominator of a SOC3 scale. */
#define SOC3_SCALE_MAX_NUM 1000000000
#define SOC3_SCALE_MAX_DEN 1000000

/** A SOC3 scale: scaled value k stands for k * num / den, rounded
 * to the nearest integer. */
struct rnx_rational
{
    int64_t num;
    int64_t den;
    int     even; /**< ties go to the even integer, not away from zero */
};

/** Limits for the weights and #bits of struct rnx_filter, so that its sums
 * fit in 64 bits. */
#define RNX_FILTER_MAX_WEIGHT 4096
#define RNX_FILTER_MAX_BITS   40

/** A SOC3 filter, which predicts each last-level delta from the three
 * before it. */
struct rnx_filter
{
    int64_t weight[3]; /**< in units of 1/64, latest delta first */
    int64_t past[3];   /**< latest first; zero for those out of range */
    int     bits;      /**< deltas of magnitude 2^bits or more are ignored */
};

/** Returns the prediction for the next delta. */
static inline int64_t rnx_filter_predict(const struct rnx_filter *filter)
{
    return (filter->weight[0] * filter->past[0]
        + filter->weight[1] * filter->past[1]
        + filter->weight[2] * filter->past[2] + 32) >> 6;
}

/** Records \a delta as the latest one. */
static inline void rnx_filter_update(struct rnx_filter *filter, int64_t delta)
{
    int64_t limit = (int64_t)1 << filter->bits;

    filter->past[2] = filter->past[1];
    filter->past[1] = filter->past[0];
    filter->past[0] = delta < limit && delta > -limit ? delta : 0;
}

/** Returns the value that scaled value \a val stands for with \a rs. */
static inline int64_t rnx_rational_value(const struct rnx_rational *rs, int64_t val)
{
    __int128 prod = (__int128)val * rs->num;
    int64_t res = rnx_rdiv128(prod, rs->den);

    /* rnx_rdiv128() moved a tie to an odd value away from zero. */
    if (rs->even && (res & 1)
        && (prod < 0 ? -prod : prod) % rs->den * 2 == rs->den)
        res += prod < 0 ? 1 : -1;
    return res;
}

/** Largest denominator that struct rnx_ratio supports. */
#define RNX_RATIO_MAX_DEN ((uint64_t)1 << 62)

/** A ratio prepared by rnx_ratio_init() so that rnx_ratio_apply() can
 * multiply many values by it without dividing. */
struct rnx_ratio
{
    /** Integer part of the ratio's magnitude, modulo 2^64. */
    uint64_t whole;

    /** Fractional part, in units of 2^-128, rounded up. */
    uint64_t frac_hi, frac_lo;

    /** Rounding term, in units of 2^-64. */
    uint64_t round;

    /** All one bits if the ratio is negative, else zero. */
    uint64_t neg;
};

/** Prepares \a rt to multiply by \a num / \a den, or by its negative if
 * \a neg is nonzero.  \a den must be from 1 to RNX_RATIO_MAX_DEN.
 */
static inline void rnx_ratio_init(struct rnx_ratio *rt,
    unsigned __int128 num, uint64_t den, int neg)
{
    unsigned __int128 part;

    rt->whole = (uint64_t)(num / den);
    part = (num % den) << 64;
    rt->frac_hi = (uint64_t)(part / den);
    part = (part % den) << 64;
    rt->frac_lo = (uint64_t)(part / den);
    if (part % den && ++rt->frac_lo == 0)
        rt->frac_hi++;
    part = (unsigned __int128)(den / 2) << 64;
    rt->round = (uint64_t)((part + den - 1) / den) + 1;
    rt->neg = neg ? UINT64_MAX : 0;
}

/** Computes \a val times a ratio, exactly as rnx_rdiv128() would: rounded
 * to the nearest integer, with ties away from zero, modulo 2^64.
 *
 * The exact magnitude before rounding down is x = (|val| * num + den / 2)
 * / den, a multiple of 1 / den.  What this rounds down instead is at
 * least x, but by less than 2.5 * 2^-64: rounding the fraction up adds
 * less than |val| * 2^-128 <= 2^-65, dropping the low product's low half
 * subtracts less than 2^-64, and #round is from 1 to 2 units of 2^-64
 * more than (den / 2) / den.  That is less than 1 / den, so it cannot
 * reach the next integer.
 */
static inline int64_t rnx_ratio_apply(const struct rnx_ratio *rt, int64_t val)
{
    uint64_t neg = val < 0 ? UINT64_MAX : 0;
    uint64_t mag = ((uint64_t)val ^ neg) - neg;
    unsigned __int128 sum = (unsigned __int128)mag * rt->frac_hi
        + (uint64_t)((unsigned __int128)mag * rt->frac_lo >> 64) + rt->round;
    uint64_t res = mag * rt->whole + (uint64_t)(sum >> 64);

    neg ^= rt->neg;
    return (int64_t)((res ^ neg) - neg);
}

/** Days since 1970-01-01 of a proleptic Gregorian date. */
static inline int64_t rnx_days_from_civil(int yy, int mm, int dd)
{
    int era, yoe, doy, doe;
    yy -= mm <= 2;
    era = (yy >= 0 ? yy : yy - 399) / 400;
    yoe = yy - era * 400;
    doy = (153 * (mm + (mm > 2 ? -3 : 9)) + 2) / 5 + dd - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + doe - 719468;
}

/** Timestamp of \a ep in units of 1e-7 s, continuous across days (two-digit
 * years are interpreted as in RINEX 2).  Rate predictors use differences of
 * these.  Every day counts as 86400 s, even if it had a leap second, as
 * Succinct_RINEX.md says: 23:59:60 is the same time as the next 00:00:00. */
static inline int64_t rnx_epoch_time_e7(const struct rinex_epoch *ep)
{
    int ymd = ep->yyyy_mm_dd;
    int yy = ymd / 10000;
    if (yy < 100)
        yy += yy < 80 ? 2000 : 1900;
    return (rnx_days_from_civil(yy, ymd / 100 % 100, ymd % 100) * 86400
        + (ep->hh_mm / 100) * 3600 + (ep->hh_mm % 100) * 60) * 10000000LL
        + ep->sec_e7;
}

/** SOC2 rate predictors count time in ticks of 1e-7 s in a file with an
 * EPOC chunk, or of 1e-12 s in a file with an EPO2 chunk. */
#define RNX_TICKS_PER_SEC_E7 10000000LL
#define RNX_TICKS_PER_SEC_E12 1000000000000LL

/** Exact timestamp of \a ep in picoseconds: like rnx_epoch_time_e7(), but
 * this does not fit in 64 bits. */
static inline __int128 rnx_epoch_time_ps(const struct rinex_epoch *ep)
{
    return (__int128)rnx_epoch_time_e7(ep) * 100000 + ep->sec_ps;
}

/** Timestamp of \a ep in rate-predictor ticks: rnx_epoch_time_e7() if
 * \a pico is zero, else picoseconds since \a t0_ps.  Only differences of
 * these matter.  With \a pico, rnx_epoch_ps_span_ok() must have accepted
 * the epochs, and \a t0_ps must be the exact rnx_epoch_time_ps() of one of
 * them, so that neither this nor a difference of two such ticks overflows.
 */
static inline int64_t rnx_epoch_ticks(const struct rinex_epoch *ep,
    int pico, __int128 t0_ps)
{
    return pico ? (int64_t)(rnx_epoch_time_ps(ep) - t0_ps)
        : rnx_epoch_time_e7(ep);
}

/** Whether the event record \a text is a flag-1 (receiver restart)
 * observation record in a file of RINEX major version \a version, as SRNX
 * files kept in EVTF before revision 2.0. */
static inline int rnx_event_is_restart(const char *text, size_t len, int version)
{
    size_t flag_pos = version == 2 ? 28 : 31;
    return len > flag_pos && text[flag_pos] == '1'
        && (version == 2 || text[0] == '>');
}

/** Checks that the \a n_epochs epochs at \a epochs span less than 2^63
 * picoseconds, as the epochs of an EPO2 chunk must.
 * \returns Nonzero if they do.
 */
static inline int rnx_epoch_ps_span_ok(const struct rinex_epoch *epochs,
    size_t n_epochs)
{
    __int128 t_min = 0, t_max = 0, tt;
    size_t ii;

    for (ii = 0; ii < n_epochs; ++ii)
    {
        tt = rnx_epoch_time_ps(&epochs[ii]);
        if (ii == 0 || tt < t_min)
            t_min = tt;
        if (ii == 0 || tt > t_max)
            t_max = tt;
    }
    return t_max - t_min <= INT64_MAX;
}

/** Computes a SOC2 rate prediction, `(rb - ra) * ticks_per_sec * num /
 * (dt * den)` rounded as rnx_rdiv128() does, into \a *p_pp.  \a dt and
 * \a den must be positive.
 * \returns Nonzero if the prediction is available, or zero if the
 *   numerator does not fit in 128 bits (a valid file never needs that).
 */
static inline int rnx_rate_predict(int64_t ra, int64_t rb, int64_t dt,
    int64_t ticks_per_sec, int64_t num, uint64_t den, int64_t *p_pp)
{
    __int128 prod;

    if (__builtin_mul_overflow((__int128)rb - ra, (__int128)ticks_per_sec, &prod)
        || __builtin_mul_overflow(prod, (__int128)num, &prod))
    {
        return 0;
    }
    *p_pp = rnx_rdiv128(prod, (__int128)dt * den);
    return 1;
}

/** Computes SOC2 predictions for one signal, preparing its ratios once.
 * Initialize with rnx_predictor_init(). */
struct rnx_predictor
{
    /** The predictor's ratio, from the SOC2 chunk; #den is positive. */
    int64_t num;
    uint64_t den;

    /** For rate predictors, ticks per second of the epoch times. */
    int64_t ticks;

    /** The observation scale. */
    int64_t scale;

    /** Is #value usable? */
    int fast_value;

    /** #num / #den, for value predictors. */
    struct rnx_ratio value;

    /** Largest distance between reference values that is safe for
     * rnx_predict_values() to multiply by a 64-bit fraction. */
    uint64_t max_distance;

    /** 1 / #scale. */
    struct rnx_ratio unscale;

    /** Time difference of the last rate prediction, or zero. */
    int64_t last_dt;

    /** Time difference for which #rate and #max_diff are set, or zero. */
    int64_t rate_dt;

    /** #ticks * #num / (#rate_dt * #den). */
    struct rnx_ratio rate;

    /** Largest magnitude of reference difference to multiply by #rate;
     * others might not fit in the format's 128-bit numerator. */
    uint64_t max_diff;
};

/** Initializes \a pp for the predictor ratio \a num / \a den, \a ticks
 * ticks per second (only used by rate predictors) and \a scale. */
static inline void rnx_predictor_init(struct rnx_predictor *pp,
    int64_t num, uint64_t den, int64_t ticks, int64_t scale)
{
    uint64_t mag = num < 0 ? -(uint64_t)num : (uint64_t)num;

    memset(pp, 0, sizeof *pp);
    pp->num = num;
    pp->den = den;
    pp->ticks = ticks;
    pp->scale = scale;
    pp->fast_value = den <= RNX_RATIO_MAX_DEN;
    if (pp->fast_value)
    {
        rnx_ratio_init(&pp->value, mag, den, num < 0);
        pp->max_distance = UINT64_MAX / den - 3;
    }
    rnx_ratio_init(&pp->unscale, 1, (uint64_t)scale, 0);
}

/** Reduces prediction \a val to the observation's scale. */
static inline int64_t rnx_predictor_unscale(const struct rnx_predictor *pp,
    int64_t val)
{
    return pp->scale == 1 ? val : rnx_ratio_apply(&pp->unscale, val);
}

/** Predicts a (scaled) value from the reference value \a ref. */
static inline int64_t rnx_predict_value(const struct rnx_predictor *pp,
    int64_t ref)
{
    return rnx_predictor_unscale(pp, pp->fast_value
        ? rnx_ratio_apply(&pp->value, ref)
        : rnx_rdiv128((__int128)ref * pp->num, (__int128)pp->den));
}

/** Adds to each of \a vals[] the prediction, as from rnx_predict_value(),
 * from the corresponding reference value in \a refs[].
 *
 * Reference values near each other are common, and then this multiplies
 * only the magnitude nearest zero by the whole ratio, and the others'
 * distances from it by the ratio with a 64-bit fraction.  The rounding
 * argument is as for rnx_ratio_apply(): the first product is too large by
 * less than 2.5 units of 2^-64, and a distance of D adds less than D
 * units, so the results are exact if D + 2.5 <= 2^64 / den.
 *
 * \returns \a count, or the index of the first missing reference value;
 *   \a vals[] is then only partly updated.
 */
static inline int rnx_predict_values(const struct rnx_predictor *pp,
    int64_t *vals, const int64_t *refs, int count)
{
    int64_t min = INT64_MAX, max = INT64_MIN;
    int ii;

    for (ii = 0; ii < count; ++ii)
    {
        min = refs[ii] < min ? refs[ii] : min;
        max = refs[ii] > max ? refs[ii] : max;
    }

    if (min != INT64_MIN && pp->scale == 1 && pp->num == 1 && pp->den == 1)
    {
        for (ii = 0; ii < count; ++ii)
            vals[ii] = (int64_t)((uint64_t)vals[ii] + (uint64_t)refs[ii]);
    }
    else if (min != INT64_MIN && pp->fast_value && (min >= 0 || max <= 0)
        && (uint64_t)max - (uint64_t)min <= pp->max_distance)
    {
        const struct rnx_ratio *rt = &pp->value;
        const uint64_t whole = rt->whole;
        const uint64_t frac = rt->frac_hi + (rt->frac_lo != 0);
        const uint64_t flip = min >= 0 ? 0 : UINT64_MAX;
        const uint64_t base = (uint64_t)(min >= 0 ? min : max) ^ flip;
        const uint64_t mag = base - flip, neg = flip ^ rt->neg;
        const unsigned __int128 sum = (unsigned __int128)mag * rt->frac_hi
            + (uint64_t)((unsigned __int128)mag * rt->frac_lo >> 64) + rt->round;
        const uint64_t first = mag * whole + (uint64_t)(sum >> 64);
        const uint64_t first_frac = (uint64_t)sum;

        for (ii = 0; ii < count; ++ii)
        {
            uint64_t dist = ((uint64_t)refs[ii] ^ flip) - base;
            unsigned __int128 part = (unsigned __int128)dist * frac + first_frac;
            uint64_t res = first + dist * whole + (uint64_t)(part >> 64);
            res = (res ^ neg) - neg;
            vals[ii] = (int64_t)((uint64_t)vals[ii]
                + (uint64_t)rnx_predictor_unscale(pp, (int64_t)res));
        }
    }
    else
    {
        for (ii = 0; ii < count; ++ii)
        {
            if (refs[ii] == INT64_MIN)
                return ii;
            vals[ii] = (int64_t)((uint64_t)vals[ii]
                + (uint64_t)rnx_predict_value(pp, refs[ii]));
        }
    }
    return count;
}

/** Prepares \a pp for rate predictions over \a dt ticks, if possible. */
static inline void rnx_predictor_set_dt(struct rnx_predictor *pp, int64_t dt)
{
    uint64_t aa = (uint64_t)dt, bb = (uint64_t)pp->ticks, den;
    uint64_t mag = pp->num < 0 ? -(uint64_t)pp->num : (uint64_t)pp->num;
    unsigned __int128 num = (unsigned __int128)mag * (uint64_t)pp->ticks, lim;

    /* Dividing by the greatest common divisor of the time difference and
     * the tick rate usually leaves a small denominator. */
    while (bb)
    {
        uint64_t rem = aa % bb;
        aa = bb;
        bb = rem;
    }
    if (__builtin_mul_overflow((uint64_t)dt / aa, pp->den, &den)
        || den > RNX_RATIO_MAX_DEN)
    {
        return;
    }
    lim = num ? (((unsigned __int128)1 << 127) - 1) / num : INT64_MAX;
    pp->max_diff = lim < INT64_MAX ? (uint64_t)lim : INT64_MAX;
    rnx_ratio_init(&pp->rate, num / aa, den, pp->num < 0);
    pp->rate_dt = dt;
}

/** Predicts a (scaled) value from the reference values \a ra and \a rb,
 * which are \a dt ticks apart, into \a *p_val.  \a dt must be positive.
 * \returns Nonzero if the prediction is available, or zero if the
 *   numerator does not fit in 128 bits.
 */
static inline int rnx_predict_rate(struct rnx_predictor *pp,
    int64_t ra, int64_t rb, int64_t dt, int64_t *p_val)
{
    int64_t diff, val;

    /* Preparing a ratio takes several divisions, so wait until the time
     * difference repeats. */
    if (dt != pp->rate_dt && dt == pp->last_dt)
        rnx_predictor_set_dt(pp, dt);
    pp->last_dt = dt;

    if (dt == pp->rate_dt && !__builtin_sub_overflow(rb, ra, &diff)
        && (diff < 0 ? -(uint64_t)diff : (uint64_t)diff) <= pp->max_diff)
    {
        val = rnx_ratio_apply(&pp->rate, diff);
    }
    else if (!rnx_rate_predict(ra, rb, dt, pp->ticks, pp->num, pp->den, &val))
    {
        return 0;
    }
    *p_val = rnx_predictor_unscale(pp, val);
    return 1;
}

/** Predicted SSI digit ('1'..'9') for a signal-strength value \a s in
 * milli-units (thousandths of dB-Hz), per the SOC2 SSI reference rule. */
static inline char rnx_ssi_from_strength(int64_t s)
{
    int64_t digit = s < 0 ? 1 : s / 6000;
    digit = digit < 1 ? 1 : digit > 9 ? 9 : digit;
    return (char)('0' + digit);
}

/* Negative SRNX error numbers, returned by srnx.c's functions (declared
 * in srnx.h) and by the internal helpers declared below.
 */
enum srnx_errno
{
    SRNX_NOT_SRNX = -1,
    SRNX_CORRUPT = -2,
    SRNX_BAD_MAJOR = -3,
    SRNX_BAD_STATE = -4,
    SRNX_NO_CHUNK = -5,
    SRNX_UNKNOWN_SYSTEM = -6,
    SRNX_UNKNOWN_CODE = -7,
    SRNX_UNKNOWN_SATELLITE = -8,
    SRNX_END_OF_DATA = -9,
    SRNX_IMPLEMENTATION_ERROR = -10,
    SRNX_BAD_DIGEST = -11
};

/** rnx_page_size is the value of sysconf(_SC_PAGE_SIZE).  It is set when the
 * library is loaded. */
extern long rnx_page_size;

/** rnx_version_type is the header text "RINEX VERSION / TYPE".
 * It should be treated as having length 20.
 */
extern const char rnx_version_type[];

/** rnx_v234_parser is a RINEX v2.xx, v3.xx or v4.xx parser. */
struct rnx_v234_parser
{
    /** base is the standard rinex_parser contents. */
    struct rinex_parser base;

    /** parse_ofs is the current read offset in base.stream->buffer. */
    uint64_t parse_ofs;

    /** buffer_alloc is the allocated length of #base.buffer. */
    int buffer_alloc;

    /** sats_alloc is the allocated length of #base.sats. */
    int sats_alloc;

    /** obs_alloc is the allocated length of #base.lli, #base.ssi and
     * #base.obs.
     */
    int obs_alloc;

    /** own_stream is a stream created by rinex_open() (for example, to
     * decompress the file or convert CR LF line endings), destroyed
     * along with this parser.
     */
    struct rinex_stream *own_stream;
};

/** obs_state holds the differential state and flags for a single observation. */
struct obs_state
{
    /** lli is the last LLI value for the observation. */
    char lli;
    /** ssi is the last SSI value for the observation. */
    char ssi;
    /** order is the nominal (final) order of differences for the observation. */
    unsigned char order;
    /** used is how many elements of #diff are currently used. */
    unsigned char used;
    /** diff holds the higher-order differences (old diff[1..5]). */
    int64_t diff[5];
    /** value is the current observation value (old diff[0]). */
    int64_t value;
};

/** crx_v23_parser is a CRX (Hatanaka compressed) v2.xx or v3.xx parser. */
struct crx_v23_parser
{
    /** base describes the uncompressed RINEX content. */
    struct rnx_v234_parser base;

    /** epoch_alloc is the allocated length of #epoch_text. */
    int epoch_alloc;

    /** epoch_text is the current uncompressed epoch header line, ending
     * with a line feed ('\n') character.
     */
    char *epoch_text;

    /** state holds the differential state and flags for each observation.
     * The allocated length is #base.obs_alloc.
     */
    struct obs_state *state;

    /** prev_state is the second buffer for double-buffered satellite
     * reordering.  On delta epochs, state and prev_state are swapped,
     * so the old state can be read from prev_state while writing into
     * state without any per-epoch allocation.
     * The allocated length is #base.obs_alloc.
     */
    struct obs_state *prev_state;

    /** clk_state holds the differential state for the receiver clock offset. */
    struct obs_state clk_state;

    /** picosec holds the text of the latest picosecond digits of the
     * epoch (CRINEX 3.1), or is empty if none have been seen yet.  Like
     * CRX2RNX, these persist until changed, even across initialization
     * of the epoch line.
     */
    char picosec[6];

    /** has_picosec is nonzero if clock offset lines may carry picosecond
     * digits (CRINEX 3.1).
     */
    char has_picosec;

    /** need_init is nonzero after a special event record (flags 2-6,
     * which CRINEX stores uncompressed), when the next epoch line must be
     * an initialization line, as CRX2RNX requires.
     */
    char need_init;

    /** sattab is a reusable satellite reorder table for v2 delta epochs.
     * sattab[i] is the index of the i-th new satellite in the old list,
     * or -1 if it is new.
     */
    int *sattab;

    /** sattab_alloc is the allocated length of #sattab. */
    int sattab_alloc;
};

/** Memory-maps a zero-padded block from \a fd for reading.
 *
 * \warning \a offset and \a tot_len must be aligned to multiples of #rnx_page_size.
 * \param[in] fd File descriptor to map from.
 * \param[in] offset Byte offset within file to map at.
 * \param[in] len Length of file region to map.
 * \param[in] tot_len Total length of region to memory-map.
 * \returns MAP_FAILED on failure (setting errno), otherwise a non-null
 *   pointer to the memory-mapped file contents.
 */
void *rnx_mmap_padded(int fd, off_t offset, size_t f_len, size_t tot_len);

/** Searches for \a needle in \a haystack.
 *
 * \param[in] haystack Data to search in.
 * \param[in] h_size Number of bytes in \a haystack.
 * \param[in] needle Data to search for.
 * \param[in] n_size Number of bytes in \a needle.
 * \returns A pointer to the first instance of \a needle within
 *   \a haystack, or NULL if \a haystack does not contain \a needle.
 */
void *rnx_memmem
(
    const char *haystack, size_t h_size,
    const char *needle, size_t n_size
);

/** Search for a RINEX header line.
 *
 * \param[in] in Buffer containing the entire plausible header.
 * \param[in] in_size Length of \a in.
 * \param[in] header Text of header to search for.
 * \param[in] sizeof_header sizeof(header), including trailing NULL.
 * \returns RINEX error code on failure, otherwise the offset of the
 *   start of the header line.
 */
int rnx_find_header
(
    const char in[],
    size_t in_size,
    const char header[],
    size_t sizeof_header
);

/** rnx_ensure_sats ensures that \a p has enough capacity to hold
 * \a p->base.epoch.n_sats satellites of data.
 */
rinex_error_t rnx_ensure_sats(struct rnx_v234_parser *p);

/** rnx_get_newlines tries to ensure multiple lines are in \a p->stream.
 *
 * \param[in,out] p Parser needing data to be copied.
 * \param[in] p_whence Offset at which to start counting.
 * \param[out] p_body_ofs Receives offset of body data within
 *   \a p->stream->buffer.
 * \param[in] n_header Number of "header" lines to fetch.
 * \param[in] n_body Number of "body" lines to fetch.
 * \returns Number of bytes in p->stream needed to get \a n_header +
 *   \a n_body newlines, or non-positive rinex_error_t value on failure.
 *   Either count may be zero; if both are, the result is \a *p_whence,
 *   which must then be positive.
 */
int rnx_get_newlines(
    struct rinex_parser *p,
    uint64_t *p_whence,
    int *p_body_ofs,
    int n_header,
    int n_body
);

/** rnx_errorf formats an error message into \a p->errmsg.
 *
 * \param[in,out] p Parser whose error message is set.
 * \param[in] fmt printf-style format string.
 * \return A pointer to \a p->errmsg.
 */
const char *rnx_errorf(struct rinex_parser *p, const char *fmt, ...);

/** rnx_copy_line copies text to \a p->base.buffer.
 *
 * This copies text in the range [ \a p->parse_ofs, \a eol_ofs ).
 *
 * \param[in,out] p Parser that has a line of text.
 * \param[in] eol_ofs One past the the end-of-line character,
 *   relative to \a p->base.stream->buffer.
 * \return RINEX_ERR_SYSTEM on memory allocation failure, or else
 *   RINEX_SUCCESS.
 */
int rnx_copy_text(
    struct rnx_v234_parser *p,
    int eol_ofs
);

/** Parses a RINEX v2-style header line from \a line into \a p.
 *
 * \param[out] p Receives parsed header information.
 * \param[in] line Header line.
 */
/** rnx_v34_parse_time parses the date and time fields of the RINEX 3/4
 * epoch line \a line (at least 35 characters, with the epoch flag in
 * column 32) into \a epoch.  For special events (flags 2-5) the date
 * and time may be entirely blank, which gives a zero date and time.
 * \returns 0 on success, RINEX_ERR_BAD_FORMAT if a field is malformed.
 */
int rnx_v34_parse_time(struct rinex_epoch *epoch, const char *line);

/** rnx_v34_parse_ps parses RINEX 4.02's optional picosecond digits of an
 * epoch's seconds (format 1X,I5.5, following the receiver clock offset)
 * from the \a len bytes at \a field into \a epoch.  \a len is zero when
 * the field is absent.
 * \returns 0 on success, RINEX_ERR_BAD_FORMAT if the field is malformed.
 */
int rnx_v34_parse_ps(struct rinex_epoch *epoch, const char *field, int len);

int rnx_v2_parse_time(
    struct rnx_v234_parser *p,
    const char *line
);

/** rnx_read_v2 reads an observation data record from \a p_. */
rinex_error_t rnx_read_v2(struct rinex_parser *p_);

/** rnx_v2_read_record reads the RINEX 2 data record whose epoch line
 * starts at \a p->parse_ofs and ends just before offset \a eol (one past
 * its newline).  Column 1 of the epoch line is not examined, so this also
 * reads a CRINEX 1.0 record that CRX2RNX passes through verbatim.
 */
rinex_error_t rnx_v2_read_record(struct rnx_v234_parser *p, int eol);

/** rnx_read_v34 reads an observation data record from \a p_. */
rinex_error_t rnx_read_v34(struct rinex_parser *p_);

/** rnx_v34_read_record reads the RINEX 3 or 4 data record whose epoch
 * line starts at \a p->parse_ofs and ends just before offset \a eol (one
 * past its newline).
 */
rinex_error_t rnx_v34_read_record(struct rnx_v234_parser *p, int eol);

/** rnx_event_obs_types applies any `# / TYPES OF OBSERV` or
 * `SYS / # / OBS TYPES` records in the special event record in
 * \a p->base.buffer to \a p->base.n_obs, as CRX2RNX does, so that later
 * observation records are read with the new observation counts.
 * \returns RINEX_SUCCESS, or RINEX_ERR_BAD_FORMAT for a bad count.
 */
rinex_error_t rnx_event_obs_types(struct rnx_v234_parser *p);

/** rnx_has_crlf checks whether the first line in \a stream's buffer
 * ends with CR LF.
 */
int rnx_has_crlf(const struct rinex_stream *stream);

/** rnx_crlf_stream creates a stream that reads from \a inner, dropping
 * the CR from each CR LF pair.  Destroying it also destroys \a inner
 * if \a own_inner is nonzero.  Returns NULL on allocation failure.
 */
struct rinex_stream *rnx_crlf_stream(struct rinex_stream *inner, int own_inner);

/** rnx_decompressor checks whether \a stream's buffer starts with the
 * signature of a compressed file format (gzip, compress, bzip2, bzip3,
 * zstd or xz), returning the name of the program that decompresses it
 * to standard output, or NULL if it does not.
 */
const char *rnx_decompressor(const struct rinex_stream *stream);

/** rnx_decomp_stream creates a stream that pipes the contents of
 * \a inner through \a program (searched for in $PATH), reading the
 * program's standard output.  Destroying it does not destroy \a inner.
 * The stream's advance function returns EIO once the program exits
 * with a failure status (the program reports why on standard error).
 *
 * \param[out] p_stream Receives the new stream on success.
 * \param[in] inner Stream with compressed data.
 * \param[in] program Name of the decompression program to run.
 * \returns NULL on success, else an explanation of the failure.
 */
const char *rnx_decomp_stream(
    struct rinex_stream **p_stream,
    struct rinex_stream *inner,
    const char *program
);

/** rnx_free_v23 deallocates \a p_, which must be a rnx_v234_parser. */
void rnx_free_v23(struct rinex_parser *p_);

/** crx_free_v23 deallocates \a p_, which must be a crx_v23_parser. */
void crx_free_v23(struct rinex_parser *p_);

const char *rnx_open_v23(
    struct rnx_v234_parser *p,
    struct rinex_stream *stream,
    int hdr_ofs
);

const char *crx_open_v23(
    struct crx_v23_parser *crx,
    struct rinex_stream *stream
);

/** (Re-)initializes \a *p_srnx for a new open attempt: allocates a new
 * srnx_reader if \a *p_srnx is NULL, else releases the previous reader's
 * mapped data and observation-code tables; either way, the result is
 * zeroed with \a sdir_offset, \a epoc_offset and \a evtf_offset set to
 * -1.  \a struct srnx_reader is opaque outside srnx.c, so this is the
 * only way for another translation unit (e.g. srnx_parse.c) to obtain
 * one.
 *
 * \param[in,out] p_srnx Pointer to SRNX reader object to (re-)initialize.
 * \returns The (possibly newly allocated) reader, or NULL on ENOMEM.
 */
struct srnx_reader *srnx_reset(struct srnx_reader **p_srnx);

/** Parses the SRNX/RHDR chunk headers from an in-memory buffer into an
 * already-reset \a srnx (see srnx_reset()).
 *
 * On success, \a srnx->data is set to \a data and \a srnx->data_mapped
 * is left at 0 (the buffer is borrowed, not owned); the caller decides
 * whether/how to release \a data.
 *
 * \param[in,out] srnx SRNX reader to populate; must already be reset.
 * \param[in] data Pointer to the whole SRNX file contents in memory.
 * \param[in] size Number of bytes at \a data.
 * \param[in] flags SRNX_OPEN_UNCHECKED to skip the file-level digest check.
 * \returns Zero on success, else a positive errno or negative srnx_errno.
 */
int srnx_open_buffer(
    struct srnx_reader *srnx,
    const char *data,
    size_t size,
    int flags
);

/** Decodes the payload of an EPOC or EPO2 chunk, without reading anything
 * outside it.
 *
 * \param[in,out] srnx Receives any error message.  It need not have a file
 *   open (see srnx_reset()).
 * \param[in] payload Start of the payload.
 * \param[in] end End of the payload.
 * \param[in] epo2 Nonzero for EPO2, zero for EPOC.
 * \param[in,out] p_epoch As for srnx_get_epochs().
 * \param[out] p_epochs_len As for srnx_get_epochs().
 * \returns Zero on success, else a positive errno or negative srnx_errno.
 */
int srnx_decode_epochs(
    struct srnx_reader *srnx,
    const char *payload,
    const char *end,
    int epo2,
    struct rinex_epoch **p_epoch,
    size_t *p_epochs_len
);

/** Parses the epoch-presence run-length encoding out of the SATE chunk
 * for satellite \a name, without allocating a rinex_satellite_data.
 *
 * \param[in] srnx SRNX reader to use.
 * \param[in] name Satellite name to look up.
 * \param[in] n_signals Number of SLEB128 signal offsets to skip in the
 *   SATE payload before the presence run-length data.
 * \param[in,out] p_runs Receives a (re)allocated array of presence runs;
 *   must be initialized to NULL for a fresh call.
 * \param[in,out] p_n_runs Receives the number of valid entries in
 *   \a *p_runs.
 * \param[in,out] p_alloc Receives the allocated length of \a *p_runs.
 * \param[out] p_obs_count Receives the total number of present epochs
 *   (the sum of each run's length).
 * \returns Zero on success, else a positive errno or negative srnx_errno.
 */
int srnx_get_presence_runs(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int n_signals,
    struct rinex_range **p_runs,
    int *p_n_runs,
    int *p_alloc,
    int *p_obs_count
);

/** Checks whether \a srnx has any SOC2 or SOCD chunks.  Problems with the
 * file count as "no". */
int srnx_has_old_columns(struct srnx_reader *srnx);

/** Reads the values that the tokens of a SOC3 chunk stand for: last-level
 * deltas or, with a filter, its residuals.  srnx_fit_tables fits the token
 * tables to them.
 *
 * \param[in] srnx SRNX reader to use.
 * \param[in] name Satellite to read from.
 * \param[in] obs_idx Index of the observation code to read.
 * \param[in,out] p_vals Receives a (re)allocated array of values; must be
 *   initialized to NULL for a fresh call.
 * \param[out] p_count Receives the number of values.
 * \returns Zero on success, SRNX_UNKNOWN_CODE if the satellite's values are
 *   in another kind of chunk, or another non-zero error number on error.
 */
int srnx_get_coded_values(struct srnx_reader *srnx,
    struct srnx_satellite_name name, int obs_idx, int64_t **p_vals,
    uint64_t *p_count);

/** Fills \a n_obs[32] (indexed the same way as rinex_parser.n_obs) from
 * \a srnx's already-parsed RHDR observation-code tables.
 *
 * \param[in] srnx SRNX reader to use.
 * \param[out] n_obs Receives the observation-code count per system.
 */
void srnx_fill_n_obs(struct srnx_reader *srnx, unsigned char n_obs[32]);

/** Creates a row-oriented rinex_parser backed by an SRNX file.
 *
 * \a stream must already have its entire contents available in
 * \a stream->buffer (SRNX requires random access).  As with the text
 * and CRX parsers, the created parser borrows \a stream but does not
 * own it: the caller of rinex_open() remains responsible for calling
 * \a stream->destroy() once it is no longer needed.
 *
 * \param[in,out] p_parser Receives a pointer to the created parser.
 * \param[in] stream Input stream with the whole SRNX file buffered.
 * \param[in] own_stream Stream created by rinex_open() (\a stream or one
 *   it reads from), or NULL.  If the parser is created, even if opening
 *   then fails, the parser owns it and destroys it along with itself.
 * \returns NULL on success, else an explanation of the failure.
 */
const char *srnx_open_parser(
    struct rinex_parser **p_parser,
    struct rinex_stream *stream,
    struct rinex_stream *own_stream
);

/** Parses a fixed-point decimal field.
 *
 * A valid field consists of \a width - \a frac - 1 characters as a
 * signed integer, a decimal point ('.'), and \a frac characters as a
 * fractional part.
 *
 * The signed integer is zero or more spaces, an optional minus sign
 * ('-'), and zero or more digits. The fractional part has zero or more
 * digits followed by zero or more spaces (or a newline).
 *
 * Some examples of valid fixed-point decimals from the RINEX 2.11 and
 * 3.04 specifications are (between the double quotes):
 * "  4375274.   " and "         -.120".
 *
 * \param[out] p_out Receives the parsed value, times \a 10**point.
 * \param[in] start Start of the text field to parse.
 * \param[in] width Width of the total field in characters.
 * \param[in] frac Width of the fractional part in characters.
 * \returns Zero on success, else EINVAL if the field was invalid.
 */
int parse_fixed(
    int64_t *p_out,
    const char *start,
    int width,
    int frac);

/** Parses an unsigned integer field of \a width bytes starting at
 * \a start.
 *
 * If the field is all spaces (' '), writes 0 to \a *p_out and returns 0.
 *
 * \param[out] p_out Receives the parsed integer.
 * \param[in] start Start of the text field to parse.
 * \param[in] width Width of field in characters.
 * \returns Zero on success, else EINVAL if the field had any characters
 *   except spaces and digits or if a space followed a digit.
 */
int parse_uint
(
    int *p_out,
    const char *start,
    int width
);

/** Validates a 3-character satellite ID.
 *
 * A valid satellite ID consists of a GNSS system letter followed by
 * two decimal digits. The valid system letters are ' ' (GPS-only RINEX v2),
 * 'G', 'R', 'S', 'E', 'C', 'J', 'I'.  The tens digit may be blank if the
 * other is not zero ("G 3" for "G03"), as some writers do; "G  ", "G 0"
 * and "G1 " are invalid.
 *
 * \param[out] p Pointer to the parser; used only to set p->errmsg on failure;
 * \param[out] p_sys Receives the system character.
 * \param[out] p_num Receives the satellite number (01..99).
 * \param[in] satid Pointer to the 3-character satellite ID.
 * \returns Zero on success, else EINVAL if the ID is invalid.
 */
int rnx_parse_satid
(
    struct rinex_parser *p,
    char *p_sys,
    unsigned char *p_num,
    const char satid[3]
);

/* The following macro-heavy code supports runtime selection of function
 * variants that use platform-specific instructions such as SIMD.
 */

#define CHECK_NIL(RETTYPE, SUFFIX, PROTOTYPE)

#define CHECK_std(RETTYPE, SUFFIX, PROTOTYPE) \
    if (!rnx_##SUFFIX || (simd && !strcmp(simd, "std"))) \
    { \
        extern RETTYPE rnx_std_##SUFFIX PROTOTYPE; \
        rnx_##SUFFIX = rnx_std_##SUFFIX; \
    }

#if defined(HAVE_AVX2)
# define CHECK_avx2(RETTYPE, SUFFIX, PROTOTYPE) \
    if (__builtin_cpu_supports("avx2") && (!simd || !strcmp(simd, "avx2"))) \
    { \
        extern RETTYPE rnx_avx2_##SUFFIX PROTOTYPE; \
        rnx_##SUFFIX = rnx_avx2_##SUFFIX; \
    }
#else
# define CHECK_avx2(RETTYPE, SUFFIX, PROTOTYPE) \
    CHECK_NIL(RETTYPE, SUFFIX, PROTOTYPE)
#endif

#if defined(HAVE_NEON)
/* NEON is mandatory for ARMv8-a and later, and not detectable from
 * user-space. The "standard" is looking at /proc/cpuinfo (under Linux)
 * or an equivalent declaration from the OS. Instead, we just assume
 * the build did a reasonable thing.
 */
# define CHECK_neon(RETTYPE, SUFFIX, PROTOTYPE) \
    if (!simd || !strcmp(simd, "neon")) \
    { \
        extern RETTYPE rnx_neon_##SUFFIX PROTOTYPE; \
        rnx_##SUFFIX = rnx_neon_##SUFFIX; \
    }
#else
# define CHECK_neon(RETTYPE, SUFFIX, PROTOTYPE) \
    CHECK_NIL(RETTYPE, SUFFIX, PROTOTYPE)
#endif

#define DO_CHECK(MACRO, RETTYPE, SUFFIX, PROTOTYPE) \
    MACRO(RETTYPE, SUFFIX, PROTOTYPE)

#define CHECK_MULTIPLE(RETTYPE, SUFFIX, PROTOTYPE, SIMD_0, SIMD_1, \
    SIMD_2, SIMD_3, SIMD_4, SIMD_5, SIMD_6, SIMD_7, SIMD_8, SIMD_9, ...) \
        CHECK_##SIMD_0(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_1(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_2(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_3(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_4(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_5(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_6(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_7(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_8(RETTYPE, SUFFIX, PROTOTYPE) \
        CHECK_##SIMD_9(RETTYPE, SUFFIX, PROTOTYPE)

/* Defines the function pointer rnx_<SUFFIX>, and chooses its target when the
 * library is loaded, before any threads can call it. */
#define RNX_RESOLVE(RETTYPE, SUFFIX, PROTOTYPE, ...) \
    RETTYPE (*rnx_##SUFFIX) PROTOTYPE; \
    __attribute__((constructor)) \
    static void rnx_resolve_##SUFFIX(void) \
    { \
        const char *simd = getenv("RINEX_SIMD"); \
        CHECK_MULTIPLE(RETTYPE, SUFFIX, PROTOTYPE, __VA_ARGS__, \
            std, NIL, NIL, NIL, NIL, NIL, NIL, NIL, NIL, NIL ) \
    }

#endif /* !defined(RNX_PRIV_H_a03d7227_442c_4822_a2d2_04bd8c5ff3e4) */
