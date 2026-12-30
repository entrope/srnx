/** tans_plan.h - Chooses the blocks of table-coded (SOC3) values.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * This is shared by the encoder in rnx2srnx.c and by srnx_fit_tables,
 * which fits the token tables for the blocks that the encoder will choose.
 */

#if !defined(TANS_PLAN_H_2f0c7be1_4b0e_4c55_9d6e_7a1f3c5e8d20)
#define TANS_PLAN_H_2f0c7be1_4b0e_4c55_9d6e_7a1f3c5e8d20

#include "rinex/rnx_priv.h"

/* Blocks start at multiples of this many values. */
#define TANS_GRID 8

/* Most tables that a block's header can select. */
#define TANS_MAX_TABLES 256

/* Bits before a block's low bits: its size and shift, and its table. */
#define TANS_HEADER_BITS 16

/** A block that tans_plan() chose. */
struct tans_choice
{
    unsigned char size, shift, table;
};

/** Splits \a vv into a token and, in \a *raw, its place in its range. */
static inline int tans_token(uint64_t vv, uint32_t *raw)
{
    int bits;

    *raw = 0;
    if (vv < RNX_TANS_DIRECT)
        return (int)vv;
    if (vv >= RNX_TANS_ESCAPED)
        return RNX_TANS_ESCAPE;
    vv -= RNX_TANS_DIRECT - 1;
    bits = 31 - __builtin_clz((unsigned)vv);
    *raw = (uint32_t)vv - (1u << bits);
    return RNX_TANS_DIRECT + bits;
}

/** Returns the number of values in a block with size code \a size, if
 * \a left values are not yet in a block. */
static inline int tans_block_len(int size, int left)
{
    return size == RNX_TANS_REST ? left : rnx_rice_block_sizes[size];
}

/** Computes the cost of every token with each of \a n_tables tables, in
 * 256ths of a bit, into costs[token * n_tables + table].  A token that a
 * table lacks costs more than any real block.  This uses only integers, so
 * that all builds choose the same blocks. */
void tans_costs(int32_t *costs, const uint16_t (*freq)[RNX_TANS_TOKENS],
    int n_tables);

/** Chooses blocks for the \a count (at least 1) ZigZag values \a uu[], given
 * \a costs from tans_costs().
 *
 * \param[out] choices Has an entry for each multiple of TANS_GRID; those
 *   where a block starts are meaningful.
 * \returns The approximate size in 256ths of a bit, or -1 if out of memory.
 */
int64_t tans_plan(const uint64_t *uu, int count, const int32_t *costs,
    int n_tables, struct tans_choice *choices);

/** Quickly estimates the size of the \a count values \a vals[] in blocks, in
 * 256ths of a bit, without choosing any.  This assumes that each run of 56
 * values has a geometric distribution (in ZigZag form), except that a few
 * outliers do not make it look much larger. */
uint64_t tans_estimate(const int64_t *vals, int count);

#endif /* !defined(TANS_PLAN_H_2f0c7be1_4b0e_4c55_9d6e_7a1f3c5e8d20) */
