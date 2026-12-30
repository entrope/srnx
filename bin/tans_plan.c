/** tans_plan.c - Chooses the blocks of table-coded (SOC3) values.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "bin/tans_plan.h"

#include <stdlib.h>
#include <string.h>

/* Cost of a token that a table lacks: more than any real block's. */
#define TANS_NO (1 << 24)

/* Values this large count as this in averages, which then cannot overflow. */
#define TANS_U_CAP ((uint64_t)1 << 40)

/* Longest block, in units of TANS_GRID values. */
#define TANS_WINDOW (RNX_MAX_RICE_BLOCK / TANS_GRID)

/** Bytes that \a val takes as a ULEB128. */
static int escape_len(uint64_t val)
{
    return (63 - __builtin_clzll(val | 1)) / 7 + 1;
}

/** log2(\a val), for \a val > 0, in units of 2^-24.  This finds its fraction
 * one bit at a time, by squaring a number from 1 to 2 in units of 2^-31. */
static int64_t fixed_log2(uint64_t val)
{
    int whole = 63 - __builtin_clzll(val), ii;
    uint64_t mant = whole > 31 ? val >> (whole - 31) : val << (31 - whole);
    int64_t log = whole;

    for (ii = 0; ii < 24; ++ii)
    {
        mant = mant * mant >> 31;
        log = log << 1 | (int64_t)(mant >> 32);
        mant >>= mant >> 32;
    }
    return log;
}

/* Doc comment in tans_plan.h. */
void tans_costs(int32_t *costs, const uint16_t (*freq)[RNX_TANS_TOKENS],
    int n_tables)
{
    int table, token;

    for (table = 0; table < n_tables; ++table)
    {
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
        {
            unsigned states = freq[table][token];
            int32_t cost = TANS_NO;

            if (states)
                cost = ((RNX_TANS_LOG << 24) - (int32_t)fixed_log2(states)
                    + (1 << 15)) >> 16;
            costs[token * n_tables + table] = cost;
        }
    }
}

/* Values per part in useful_shifts(). */
#define SHIFT_PART 24

/** Fills \a shifts[] with the shifts that suit the \a count values \a uu[] in
 * some part, in increasing order, and returns the number of them.  Medians say
 * this better than means, which are high wherever there is an outlier.  Any
 * block may use any of these, because a block with an outlier may still need a
 * low shift. */
static int useful_shifts(int shifts[32], const uint64_t *uu, int count)
{
    uint32_t used = 0;
    int ii, jj, n_shift = 0;

    for (ii = 0; ii < count; ii += SHIFT_PART)
    {
        int end = count - ii < SHIFT_PART ? count : ii + SHIFT_PART;
        int hist[65] = { 0 }, below, bits = 0, first, last;

        for (jj = ii; jj < end; ++jj)
            hist[uu[jj] ? 64 - __builtin_clzll(uu[jj]) : 0]++;
        for (below = hist[0]; below <= (end - ii) / 2; )
            below += hist[++bits];
        /* These leave the median with 1 to 5 bits. */
        first = bits > 5 ? bits - 5 : 0;
        last = bits > 1 ? bits - 1 : 0;
        for (jj = first; jj <= last && jj < 32; ++jj)
            used |= (uint32_t)1 << jj;
    }
    if (!used)
        used = (uint32_t)1 << 31;
    for (jj = 0; jj < 32; ++jj)
        if (used >> jj & 1)
            shifts[n_shift++] = jj;
    return n_shift;
}

/* Doc comment in tans_plan.h.  This works backwards, like rice_dp(). */
int64_t tans_plan(const uint64_t *uu, int count, const int32_t *costs,
    int n_tables, struct tans_choice *choices)
{
    const int n_grid = (count + TANS_GRID - 1) / TANS_GRID;
    /* No block is longer than TANS_WINDOW grid positions, so this only keeps
     * that many costs at a time. */
    const int n_rows = (n_grid < TANS_WINDOW ? n_grid : TANS_WINDOW) + 1;
    int64_t *dp = malloc(((size_t)n_grid + 1) * sizeof *dp);
    int64_t *acc = NULL, result = -1;
    int shifts[32], gg, ii, ss, tt, n_shift;
    size_t stride;

    if (!dp)
        goto out;

    n_shift = useful_shifts(shifts, uu, count);

    /* acc[(gg % n_rows) * stride + ss * n_tables + tt] is the cost of the
     * values from grid position gg on with shift shifts[ss] and table tt. */
    stride = (size_t)n_shift * n_tables;
    acc = malloc((size_t)n_rows * stride * sizeof *acc);
    if (!acc)
        goto out;
    memset(acc + (size_t)(n_grid % n_rows) * stride, 0, stride * sizeof *acc);
    dp[n_grid] = 0;
    for (gg = n_grid - 1; gg >= 0; --gg)
    {
        const int64_t *after = acc + (size_t)((gg + 1) % n_rows) * stride;
        int64_t *from = acc + (size_t)(gg % n_rows) * stride;
        int64_t best = INT64_MAX;
        int size;
        int end = (gg + 1) * TANS_GRID < count ? (gg + 1) * TANS_GRID : count;
        for (ss = 0; ss < n_shift; ++ss)
        {
            const int shift = shifts[ss];
            const int32_t *add;
            int32_t cost[TANS_MAX_TABLES] = { 0 };
            int64_t raw_bits = 0;
            for (ii = gg * TANS_GRID; ii < end; ++ii)
            {
                uint64_t vv = uu[ii] >> shift;
                uint32_t raw;
                int token = tans_token(vv, &raw);
                if (token == RNX_TANS_ESCAPE)
                    raw_bits += 8 * escape_len(vv - RNX_TANS_ESCAPED);
                else if (token >= RNX_TANS_DIRECT)
                    raw_bits += token - RNX_TANS_DIRECT;
                add = costs + token * n_tables;
                for (tt = 0; tt < n_tables; ++tt)
                    cost[tt] += add[tt];
            }
            raw_bits += (int64_t)shift * (end - gg * TANS_GRID);
            for (tt = 0; tt < n_tables; ++tt)
                from[ss * n_tables + tt] = after[ss * n_tables + tt]
                    + cost[tt] + raw_bits * 256;
        }

        for (size = 0; size <= RNX_TANS_REST; ++size)
        {
            const int64_t *to;
            int len = size == RNX_TANS_REST ? n_grid - gg
                : rnx_rice_block_sizes[size] / TANS_GRID;
            int64_t base;

            if (size == RNX_TANS_REST ? len > TANS_WINDOW
                : (gg + len) * TANS_GRID > count)
                continue;
            to = acc + (size_t)((gg + len) % n_rows) * stride;
            base = TANS_HEADER_BITS * 256 + dp[gg + len];
            for (ss = 0; ss < n_shift * n_tables; ++ss)
            {
                int64_t cost = base + from[ss] - to[ss];
                if (cost < best)
                {
                    best = cost;
                    choices[gg].size = (unsigned char)size;
                    choices[gg].shift = (unsigned char)shifts[ss / n_tables];
                    choices[gg].table = (unsigned char)(ss % n_tables);
                }
            }
        }
        dp[gg] = best;
    }
    result = dp[0];

out:
    free(acc);
    free(dp);
    return result;
}

/* Values per part in tans_estimate(). */
#define EST_PART 56

/* In 256ths of a bit, how much more than its own length in bits a value
 * takes, at most.  For a geometric distribution, this is about 1.8 bits. */
#define EST_EXTRA 480

/* Means, in 16ths, that have an entry in the table in tans_estimate(). */
#define EST_MEANS 1024

/** Bits for each value of a geometric distribution of integers from zero,
 * with a mean of \a mean / 16, in units of 2^-24. */
static int64_t geometric_bits(uint64_t mean)
{
    /* (m + 1) log2(m + 1) - m log2(m), but the logarithms are of 16 times
     * those numbers. */
    return ((int64_t)(mean + 16) * fixed_log2(mean + 16)
        - (mean ? (int64_t)mean * fixed_log2(mean) : 0)) / 16 - (4 << 24);
}

/* Doc comment in tans_plan.h. */
uint64_t tans_estimate(const int64_t *vals, int count)
{
    static uint32_t by_mean[EST_MEANS];
    uint64_t total = 0;
    int ii, jj;

    if (!by_mean[EST_MEANS - 1])
        for (ii = 0; ii < EST_MEANS; ++ii)
            by_mean[ii] = (uint32_t)(geometric_bits((uint64_t)ii) >> 16);

    for (ii = 0; ii < count; ii += EST_PART)
    {
        int len = count - ii < EST_PART ? count - ii : EST_PART;
        uint64_t sum = 0, bits = (uint64_t)len * EST_EXTRA, mean, cost;

        for (jj = ii; jj < ii + len; ++jj)
        {
            uint64_t uu = ((uint64_t)vals[jj] << 1) ^ (uint64_t)(vals[jj] >> 63);
            sum += uu < TANS_U_CAP ? uu : TANS_U_CAP;
            bits += uu ? 256 * (64 - (uint64_t)__builtin_clzll(uu)) : 0;
        }
        mean = 16 * sum / (uint64_t)len;
        if (mean < EST_MEANS)
            cost = (uint64_t)len * by_mean[mean];
        else /* log2(m + 1/2) + log2(e), where 369 / 256 is log2(e) */
            cost = (uint64_t)len * (uint64_t)((fixed_log2(mean + 8) >> 16) - 4 * 256 + 369);
        total += cost < bits ? cost : bits;
    }
    return total;
}
