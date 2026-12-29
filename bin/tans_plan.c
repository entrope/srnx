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

/* Doc comment in tans_plan.h. */
void tans_costs(int32_t *costs, const uint16_t (*freq)[RNX_TANS_TOKENS],
    int n_tables)
{
    int table, token, ii;

    for (table = 0; table < n_tables; ++table)
    {
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
        {
            unsigned states = freq[table][token];
            int32_t cost = TANS_NO;

            if (states)
            {
                /* Find log2(states) to 24 fractional bits, one at a time, by
                 * squaring a number from 1 to 2 in units of 2^-31. */
                int log = 31 - __builtin_clz(states);
                uint64_t mant = (uint64_t)states << (31 - log);
                for (ii = 0; ii < 24; ++ii)
                {
                    mant = mant * mant >> 31;
                    log = log << 1 | (int)(mant >> 32);
                    mant >>= mant >> 32;
                }
                cost = ((RNX_TANS_LOG << 24) - log + (1 << 15)) >> 16;
            }
            costs[token * n_tables + table] = cost;
        }
    }
}

/* Doc comment in tans_plan.h.  This works backwards, like rice_dp(). */
int64_t tans_plan(const uint64_t *uu, int count, const int32_t *costs,
    int n_tables, struct tans_choice *choices)
{
    const int n_grid = (count + TANS_GRID - 1) / TANS_GRID;
    /* No block is longer than TANS_WINDOW grid positions, so this only keeps
     * that many costs at a time. */
    const int n_rows = (n_grid < TANS_WINDOW ? n_grid : TANS_WINDOW) + 1;
    uint64_t *mean = malloc(((size_t)n_grid + 1) * sizeof *mean);
    int64_t *dp = malloc(((size_t)n_grid + 1) * sizeof *dp);
    int64_t *acc = NULL, result = -1;
    int gg, ii, ss, tt, lo = 31, hi = 0, n_shift;
    size_t stride;

    if (!mean || !dp)
        goto out;

    /* Prefix sums, to find the likely shifts for any block.  Shifts that
     * put the mean near 2 to 16 suit these tables. */
    mean[0] = 0;
    for (gg = 0; gg < n_grid; ++gg)
    {
        uint64_t sum = 0;
        int end = (gg + 1) * TANS_GRID < count ? (gg + 1) * TANS_GRID : count;
        int bits;
        for (ii = gg * TANS_GRID; ii < end; ++ii)
            sum += uu[ii] < TANS_U_CAP ? uu[ii] : TANS_U_CAP;
        mean[gg + 1] = mean[gg] + sum;
        sum /= TANS_GRID;
        bits = sum ? 63 - __builtin_clzll(sum) : 0;
        if (bits < lo)
            lo = bits;
        if (bits > hi)
            hi = bits;
    }
    lo = lo > 4 ? lo - 4 : 0;
    hi = hi > 31 ? 31 : hi;
    n_shift = hi - lo + 1;

    /* acc[(gg % n_rows) * stride + ss * n_tables + tt] is the cost of the
     * values from grid position gg on with shift lo + ss and table tt. */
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
            const int32_t *add;
            int32_t cost[TANS_MAX_TABLES] = { 0 };
            int64_t raw_bits = 0;
            for (ii = gg * TANS_GRID; ii < end; ++ii)
            {
                uint64_t vv = uu[ii] >> (lo + ss);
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
            raw_bits += (int64_t)(lo + ss) * (end - gg * TANS_GRID);
            for (tt = 0; tt < n_tables; ++tt)
                from[ss * n_tables + tt] = after[ss * n_tables + tt]
                    + cost[tt] + raw_bits * 256;
        }

        for (size = 0; size <= RNX_TANS_REST; ++size)
        {
            const int64_t *to;
            int len = size == RNX_TANS_REST ? n_grid - gg
                : rnx_rice_block_sizes[size] / TANS_GRID;
            int first, last;
            uint64_t avg;
            int64_t base;

            if (size == RNX_TANS_REST ? len > TANS_WINDOW
                : (gg + len) * TANS_GRID > count)
                continue;
            avg = (mean[gg + len] - mean[gg]) / ((uint64_t)len * TANS_GRID);
            last = avg ? 63 - __builtin_clzll(avg) : 0;
            first = last > 4 ? last - 4 : 0;
            last = first + 4;
            if (last > hi)
                last = hi;
            if (first > last)
                first = last;
            to = acc + (size_t)((gg + len) % n_rows) * stride;
            base = TANS_HEADER_BITS * 256 + dp[gg + len];
            for (ss = (first - lo) * n_tables;
                ss < (last - lo + 1) * n_tables; ++ss)
            {
                int64_t cost = base + from[ss] - to[ss];
                if (cost < best)
                {
                    best = cost;
                    choices[gg].size = (unsigned char)size;
                    choices[gg].shift = (unsigned char)(lo + ss / n_tables);
                    choices[gg].table = (unsigned char)(ss % n_tables);
                }
            }
        }
        dp[gg] = best;
    }
    result = dp[0];

out:
    free(acc);
    free(mean);
    free(dp);
    return result;
}
