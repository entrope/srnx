/** srnx_fit_tables.c - Fits the token tables of SOC3 chunks to a set of files.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * The token tables are part of the SRNX format, so this is only for work on
 * the format itself.  Its input is files from rnx2srnx.  Which
 * tables wrote them does not matter, because the encoder does not consider
 * the tables until it has chosen the values to be coded.
 *
 * Each pass chooses blocks for every column as the encoder would, and then
 * fits the tables to those blocks: it repeatedly assigns each block to its
 * cheapest table and sets each table to the average of its blocks.  To get
 * out of poor local minima, it also tries to replace the table that is
 * missed the least with half of the one that gains the most from being
 * split.
 */

#include "bin/tans_plan.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_THREADS 256
#define MAX_INTERVALS 16

/* Larger than the cost of any real block. */
#define NO_COST 1e30f

/** The coded values of one satellite and signal. */
struct column
{
    /** ZigZag values. */
    uint64_t *vals;
    int count;

    /** Seconds between epochs, and its index in fit.interval[]. */
    int seconds, interval;

    /** How many values in the input files each of these stands for. */
    double weight;

    /** Approximate size in 256ths of a bit, by the last plan_column(). */
    int64_t size;
};

/** A block that tans_plan() chose. */
struct block
{
    /** How often each token occurs in it, and the sum of those. */
    uint16_t tokens[RNX_TANS_TOKENS];
    uint16_t count;

    /** Cheapest table, and its cost and that of the second-cheapest in
     * bits, by assign_blocks(). */
    uint16_t table;
    float weight, cost, second;
};

/** A list of blocks made by one thread. */
struct block_list
{
    struct block *blocks;
    size_t len, alloc;
};

static struct
{
    char **files;
    int n_files, n_threads, n_tables, verbose;
    int64_t max_values;

    pthread_mutex_t lock;
    struct column *columns;
    size_t n_columns, alloc_columns;
    int interval[MAX_INTERVALS], n_intervals;

    uint16_t freq[TANS_MAX_TABLES][RNX_TANS_TOKENS];
    int32_t costs[RNX_TANS_TOKENS * TANS_MAX_TABLES];
    int keep_blocks;
    struct block_list lists[MAX_THREADS];
    struct block *blocks;
    size_t n_blocks;
} fit;

/** Statistics about each table, by assign_blocks(). */
struct table_stats
{
    double tokens[TANS_MAX_TABLES][RNX_TANS_TOKENS];

    /** How many bits its blocks take, and how many more they would take
     * without this table. */
    double bits[TANS_MAX_TABLES], loss[TANS_MAX_TABLES];
    double total;
};

static void die(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
    exit(EXIT_FAILURE);
}

static void *grow(void *ptr, size_t count, size_t size)
{
    void *res = realloc(ptr, (count ? count : 1) * size);
    if (!res)
        die("Out of memory");
    return res;
}

/* ---- Threads ---- */

/** Does item \a index of a job in thread number \a thread. */
typedef void (*job_func_t)(size_t index, int thread);

static struct
{
    job_func_t func;
    size_t count;
    atomic_size_t next;
} job;

static void *job_thread(void *arg)
{
    size_t index;

    while ((index = atomic_fetch_add(&job.next, 1)) < job.count)
        job.func(index, (int)(intptr_t)arg);
    return NULL;
}

/** Calls \a func for each index below \a count. */
static void run_job(job_func_t func, size_t count)
{
    pthread_t threads[MAX_THREADS];
    int ii;

    job.func = func;
    job.count = count;
    atomic_store(&job.next, 0);
    for (ii = 0; ii < fit.n_threads; ++ii)
        if (pthread_create(&threads[ii], NULL, job_thread, (void *)(intptr_t)ii))
            die("Unable to create a thread");
    for (ii = 0; ii < fit.n_threads; ++ii)
        pthread_join(threads[ii], NULL);
}

/* ---- Input ---- */

/** Returns a pseudorandom number that depends only on \a seed. */
static uint64_t mix(uint64_t seed)
{
    seed += 0x9E3779B97F4A7C15u;
    seed = (seed ^ seed >> 30) * 0xBF58476D1CE4E5B9u;
    seed = (seed ^ seed >> 27) * 0x94D049BB133111EBu;
    return seed ^ seed >> 31;
}

/** Returns the usual number of seconds between epochs, rounded. */
static int find_interval(struct srnx_reader *srnx, const char *name)
{
    struct rinex_epoch *epochs = NULL;
    size_t n_epochs, ii;
    int64_t least = INT64_MAX;

    if (srnx_get_epochs(srnx, &epochs, &n_epochs))
        die("%s: %s", name, srnx_error(srnx));
    /* Few files have even two epochs that are too close together. */
    for (ii = 2; ii < n_epochs && ii < 1000; ++ii)
    {
        int64_t gap = rnx_epoch_time_e7(&epochs[ii])
            - rnx_epoch_time_e7(&epochs[ii - 2]);
        if (gap > 0 && gap < least)
            least = gap;
    }
    free(epochs);
    return least == INT64_MAX ? 0 : (int)((least + 10000000) / 20000000);
}

/** Reads a sample of the columns of file \a index. */
static void read_file(size_t index, int thread)
{
    const char *filename = fit.files[index];
    struct srnx_reader *srnx = NULL;
    struct srnx_satellite_name *names = NULL;
    struct { uint64_t key; int sat, code; } *order = NULL, swap;
    struct column *cols = NULL;
    uint64_t n_names, ii, jj, n_order = 0, count;
    size_t n_cols = 0;
    int64_t *vals = NULL, total = 0, kept = 0;
    unsigned char n_obs[32];
    int interval, res, kk;

    (void)thread;
    if (srnx_open(&srnx, filename, 0)
        || srnx_get_satellites(srnx, &names, &n_names))
        die("%s: %s", filename, srnx ? srnx_error(srnx) : "unable to open");
    interval = find_interval(srnx, filename);
    srnx_fill_n_obs(srnx, n_obs);

    /* Read the columns in a random order, and keep the first ones. */
    for (ii = 0; ii < n_names; ++ii)
        n_order += n_obs[names[ii].name[0] & 31];
    order = grow(NULL, n_order, sizeof *order);
    for (ii = n_order = 0; ii < n_names; ++ii)
    {
        for (kk = 0; kk < n_obs[names[ii].name[0] & 31]; ++kk)
        {
            order[n_order].sat = (int)ii;
            order[n_order++].code = kk;
        }
    }
    for (ii = n_order; ii > 1; --ii)
    {
        jj = mix((uint64_t)index << 32 | ii) % ii;
        swap = order[ii - 1];
        order[ii - 1] = order[jj];
        order[jj] = swap;
    }

    for (ii = 0; ii < n_order; ++ii)
    {
        struct column *col;

        res = srnx_get_coded_values(srnx, names[order[ii].sat],
            order[ii].code, &vals, &count);
        /* The satellite may lack this signal, or have it in an old chunk. */
        if (res && res != SRNX_UNKNOWN_CODE)
            die("%s: %s", filename, srnx_error(srnx));
        if (res || !count)
            continue;
        total += (int64_t)count;
        if (fit.max_values && kept >= fit.max_values)
            continue;
        kept += (int64_t)count;
        cols = grow(cols, n_cols + 1, sizeof *cols);
        col = &cols[n_cols++];
        col->count = (int)count;
        col->vals = grow(NULL, count, sizeof *col->vals);
        for (jj = 0; jj < count; ++jj)
            col->vals[jj] = (uint64_t)vals[jj] << 1 ^ (uint64_t)(vals[jj] >> 63);
    }
    free(vals);
    free(order);
    free(names);
    srnx_close(srnx);
    if (!n_cols)
    {
        fprintf(stderr, "%s has no SOC3 values\n", filename);
        return;
    }

    pthread_mutex_lock(&fit.lock);
    if (fit.n_columns + n_cols > fit.alloc_columns)
    {
        fit.alloc_columns = 2 * (fit.n_columns + n_cols);
        fit.columns = grow(fit.columns, fit.alloc_columns, sizeof *cols);
    }
    for (ii = 0; ii < n_cols; ++ii)
    {
        cols[ii].seconds = interval;
        cols[ii].weight = (double)total / (double)kept;
        fit.columns[fit.n_columns++] = cols[ii];
    }
    pthread_mutex_unlock(&fit.lock);
    free(cols);
}

/** Orders columns by their contents, so that the result does not depend on
 * how the threads were scheduled. */
static int cmp_column(const void *v_a, const void *v_b)
{
    const struct column *aa = v_a, *bb = v_b;

    if (aa->count != bb->count)
        return aa->count > bb->count ? -1 : 1;
    if (aa->weight != bb->weight)
        return aa->weight > bb->weight ? -1 : 1;
    return memcmp(aa->vals, bb->vals, (size_t)aa->count * sizeof *aa->vals);
}

static int cmp_int(const void *v_a, const void *v_b)
{
    const int aa = *(const int *)v_a, bb = *(const int *)v_b;

    return (aa > bb) - (aa < bb);
}

/** Lists the columns' intervals in increasing order, whatever order the
 * files were read in.  If there are too many, the last stands for all
 * longer ones too. */
static void find_intervals(void)
{
    int *sorted = grow(NULL, fit.n_columns, sizeof *sorted), kk;
    size_t ii;

    for (ii = 0; ii < fit.n_columns; ++ii)
        sorted[ii] = fit.columns[ii].seconds;
    qsort(sorted, fit.n_columns, sizeof *sorted, cmp_int);
    for (ii = 0; ii < fit.n_columns && fit.n_intervals < MAX_INTERVALS; ++ii)
        if (!ii || sorted[ii] != sorted[ii - 1])
            fit.interval[fit.n_intervals++] = sorted[ii];
    free(sorted);
    for (ii = 0; ii < fit.n_columns; ++ii)
    {
        for (kk = 0; kk < fit.n_intervals - 1
            && fit.interval[kk] < fit.columns[ii].seconds; )
            ++kk;
        fit.columns[ii].interval = kk;
    }
}

/* ---- Choosing blocks ---- */

/** Chooses the blocks of column \a index, and lists them if
 * fit.keep_blocks is set. */
static void plan_column(size_t index, int thread)
{
    struct column *col = &fit.columns[index];
    struct block_list *list = &fit.lists[thread];
    struct tans_choice *choices = grow(NULL,
        (size_t)col->count / TANS_GRID + 1, sizeof *choices);
    int ii, jj, len;

    col->size = tans_plan(col->vals, col->count, fit.costs, fit.n_tables,
        choices);
    if (col->size < 0)
        die("Out of memory");
    for (ii = 0; fit.keep_blocks && ii < col->count; ii += len)
    {
        const struct tans_choice *cc = &choices[ii / TANS_GRID];
        struct block *block;
        uint32_t raw;

        len = tans_block_len(cc->size, col->count - ii);
        if (list->len == list->alloc)
        {
            list->alloc = 2 * list->alloc + 1024;
            list->blocks = grow(list->blocks, list->alloc, sizeof *list->blocks);
        }
        block = &list->blocks[list->len++];
        memset(block, 0, sizeof *block);
        block->count = (uint16_t)len;
        block->table = cc->table;
        block->weight = (float)col->weight;
        for (jj = 0; jj < len; ++jj)
            block->tokens[tans_token(col->vals[ii + jj] >> cc->shift, &raw)]++;
    }
    free(choices);
}

static int cmp_block(const void *v_a, const void *v_b)
{
    return memcmp(v_a, v_b, sizeof(struct block));
}

/** Chooses the blocks of every column.  Returns the average number of bits
 * per value. */
static double plan_all(int keep_blocks)
{
    double bits = 0, count = 0;
    size_t ii;
    int tt;

    tans_costs(fit.costs, (const uint16_t (*)[RNX_TANS_TOKENS])fit.freq,
        fit.n_tables);
    fit.keep_blocks = keep_blocks;
    for (tt = 0; tt < fit.n_threads; ++tt)
        fit.lists[tt].len = 0;
    run_job(plan_column, fit.n_columns);
    for (ii = 0; ii < fit.n_columns; ++ii)
    {
        bits += fit.columns[ii].weight * (double)fit.columns[ii].size / 256;
        count += fit.columns[ii].weight * fit.columns[ii].count;
    }
    if (keep_blocks)
    {
        for (tt = 0, ii = 0; tt < fit.n_threads; ++tt)
            ii += fit.lists[tt].len;
        fit.blocks = grow(fit.blocks, ii, sizeof *fit.blocks);
        for (tt = 0, ii = 0; tt < fit.n_threads; ii += fit.lists[tt++].len)
            if (fit.lists[tt].len)
                memcpy(fit.blocks + ii, fit.lists[tt].blocks,
                    fit.lists[tt].len * sizeof *fit.blocks);
        fit.n_blocks = ii;
        qsort(fit.blocks, fit.n_blocks, sizeof *fit.blocks, cmp_block);
    }
    return bits / count;
}

/* ---- Fitting tables ---- */

/** Sets \a freq to the RNX_TANS_SIZE states that suit \a tokens best.  A
 * rare token gets none, unless \a complete is set: then every token has a
 * state, so that any value can be coded. */
static void set_table(uint16_t freq[RNX_TANS_TOKENS],
    const double tokens[RNX_TANS_TOKENS], int complete)
{
    double sum = 0;
    int total = 0, token;

    for (token = 0; token < RNX_TANS_TOKENS; ++token)
        sum += tokens[token];
    for (token = 0; token < RNX_TANS_TOKENS; ++token)
    {
        double want = sum > 0 ? tokens[token] * RNX_TANS_SIZE / sum : 0;
        int states = (int)(want + 0.5);
        if (!states && (complete || want > 0.3))
            states = 1;
        freq[token] = (uint16_t)states;
        total += states;
    }

    /* Rounding gave a few states too many or too few. */
    while (total != RNX_TANS_SIZE)
    {
        int step = total < RNX_TANS_SIZE ? 1 : -1, best = -1;
        double best_cost = 0;
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
        {
            double cost;
            if (!freq[token] || freq[token] + step < 1)
                continue;
            cost = tokens[token] * log2((double)freq[token] / (freq[token] + step));
            if (best < 0 || cost < best_cost)
            {
                best = token;
                best_cost = cost;
            }
        }
        if (best < 0)
            best = 0; /* no block uses this table */
        freq[best] = (uint16_t)(freq[best] + step);
        total += step;
    }
}

/** A job for assign_blocks(). */
#define BLOCKS_PER_JOB 16384
static struct
{
    float costs[RNX_TANS_TOKENS][TANS_MAX_TABLES];
    struct table_stats *stats;
} assign;

static void assign_some(size_t index, int thread)
{
    struct table_stats *stats = &assign.stats[index];
    size_t ii = index * BLOCKS_PER_JOB, end = ii + BLOCKS_PER_JOB;

    (void)thread;
    memset(stats, 0, sizeof *stats);
    for (end = end < fit.n_blocks ? end : fit.n_blocks; ii < end; ++ii)
    {
        struct block *block = &fit.blocks[ii];
        float cost[TANS_MAX_TABLES] = { 0 };
        int token, tt;

        for (token = 0; token < RNX_TANS_TOKENS; ++token)
        {
            const float *add = assign.costs[token];
            float count = block->tokens[token];
            if (block->tokens[token])
                for (tt = 0; tt < fit.n_tables; ++tt)
                    cost[tt] += count * add[tt];
        }
        block->cost = block->second = 2 * NO_COST;
        for (tt = 0; tt < fit.n_tables; ++tt)
        {
            if (cost[tt] < block->cost)
            {
                block->second = block->cost;
                block->cost = cost[tt];
                block->table = (uint16_t)tt;
            }
            else if (cost[tt] < block->second)
                block->second = cost[tt];
        }
        tt = block->table;
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
            stats->tokens[tt][token] += (double)block->weight * block->tokens[token];
        stats->bits[tt] += (double)block->weight * block->cost;
        stats->loss[tt] += (double)block->weight * (block->second - block->cost);
        stats->total += (double)block->weight * block->cost;
    }
}

/** Assigns every block to its cheapest table. */
static void assign_blocks(struct table_stats *stats)
{
    size_t n_jobs = (fit.n_blocks + BLOCKS_PER_JOB - 1) / BLOCKS_PER_JOB, ii;
    int token, tt;

    for (token = 0; token < RNX_TANS_TOKENS; ++token)
        for (tt = 0; tt < fit.n_tables; ++tt)
            assign.costs[token][tt] = fit.freq[tt][token]
                ? RNX_TANS_LOG - log2f(fit.freq[tt][token]) : NO_COST;
    assign.stats = grow(NULL, n_jobs, sizeof *assign.stats);
    run_job(assign_some, n_jobs);
    memset(stats, 0, sizeof *stats);
    for (ii = 0; ii < n_jobs; ++ii)
    {
        const struct table_stats *add = &assign.stats[ii];
        for (tt = 0; tt < fit.n_tables; ++tt)
        {
            for (token = 0; token < RNX_TANS_TOKENS; ++token)
                stats->tokens[tt][token] += add->tokens[tt][token];
            stats->bits[tt] += add->bits[tt];
            stats->loss[tt] += add->loss[tt];
        }
        stats->total += add->total;
    }
    free(assign.stats);
}

/** Sets every table from the blocks assigned to it.  The one with the most
 * escapes has every token. */
static void set_tables(const struct table_stats *stats)
{
    double most = -1;
    int complete = 0, tt;

    for (tt = 0; tt < fit.n_tables; ++tt)
    {
        if (stats->tokens[tt][RNX_TANS_ESCAPE] > most)
        {
            most = stats->tokens[tt][RNX_TANS_ESCAPE];
            complete = tt;
        }
    }
    for (tt = 0; tt < fit.n_tables; ++tt)
        if (stats->bits[tt] > 0 || tt == complete)
            set_table(fit.freq[tt], stats->tokens[tt], tt == complete);
}

/** Refines the tables for the present blocks up to \a rounds times.
 * Returns the number of bits, and fills in \a stats for the result. */
static double refine(struct table_stats *stats, int rounds)
{
    uint16_t saved[TANS_MAX_TABLES][RNX_TANS_TOKENS];
    double last;

    assign_blocks(stats);
    while (rounds-- > 0)
    {
        last = stats->total;
        memcpy(saved, fit.freq, sizeof saved);
        set_tables(stats);
        assign_blocks(stats);
        if (stats->total >= last * (1 - 1e-6))
        {
            /* Rounding can make things worse, at the end. */
            if (stats->total > last)
            {
                memcpy(fit.freq, saved, sizeof saved);
                assign_blocks(stats);
            }
            break;
        }
    }
    return stats->total;
}

/** How two tables would share the blocks of each table, by split_table(). */
static struct
{
    uint16_t freq[2][RNX_TANS_TOKENS];
    double gain;
} splits[TANS_MAX_TABLES];

/** Finds two tables that are better than table \a index for its blocks. */
static void split_table(size_t index, int thread)
{
    double tokens[2][RNX_TANS_TOKENS] = { { 0 } }, before = 0, after = 0;
    float costs[2][RNX_TANS_TOKENS], mean = 0, weight = 0;
    int round, token, side;
    size_t ii;

    (void)thread;
    /* Start with the blocks that are more costly than average, and others. */
    for (ii = 0; ii < fit.n_blocks; ++ii)
    {
        const struct block *block = &fit.blocks[ii];
        if (block->table != index)
            continue;
        before += (double)block->weight * block->cost;
        mean += block->weight * block->cost;
        weight += block->weight * block->count;
    }
    splits[index].gain = 0;
    if (!(weight > 0))
        return;
    mean /= weight;
    for (round = 0; round < 8; ++round)
    {
        after = 0;
        for (ii = 0; ii < fit.n_blocks; ++ii)
        {
            const struct block *block = &fit.blocks[ii];
            float cost[2] = { 0, 0 };
            if (block->table != index)
                continue;
            if (round == 0)
                side = block->cost > mean * block->count;
            else
            {
                for (token = 0; token < RNX_TANS_TOKENS; ++token)
                {
                    if (!block->tokens[token])
                        continue;
                    cost[0] += block->tokens[token] * costs[0][token];
                    cost[1] += block->tokens[token] * costs[1][token];
                }
                side = cost[1] < cost[0];
                after += (double)block->weight * cost[side];
            }
            for (token = 0; token < RNX_TANS_TOKENS; ++token)
                tokens[side][token] += (double)block->weight * block->tokens[token];
        }
        for (side = 0; side < 2; ++side)
        {
            /* Any token may occur until the next assign_blocks(). */
            set_table(splits[index].freq[side], tokens[side], 1);
            for (token = 0; token < RNX_TANS_TOKENS; ++token)
            {
                costs[side][token] = RNX_TANS_LOG
                    - log2f(splits[index].freq[side][token]);
                tokens[side][token] = 0;
            }
        }
    }
    splits[index].gain = before - after;
}

/** Tries to move tables to where they are more useful.  Returns the number
 * that it moved. */
static int move_tables(struct table_stats *stats)
{
    static struct table_stats trial;
    uint16_t saved[TANS_MAX_TABLES][RNX_TANS_TOKENS];
    int moves = 0, from, to, tt;

    while (moves < 4 * fit.n_tables)
    {
        double last = stats->total;

        run_job(split_table, (size_t)fit.n_tables);
        for (;;)
        {
            for (tt = 1, to = 0; tt < fit.n_tables; ++tt)
                if (splits[tt].gain > splits[to].gain)
                    to = tt;
            for (tt = 0, from = -1; tt < fit.n_tables; ++tt)
                if (tt != to && (from < 0 || stats->loss[tt] < stats->loss[from]))
                    from = tt;
            if (stats->loss[from] >= splits[to].gain)
                return moves;

            memcpy(saved, fit.freq, sizeof saved);
            memcpy(fit.freq[to], splits[to].freq[0], sizeof fit.freq[to]);
            memcpy(fit.freq[from], splits[to].freq[1], sizeof fit.freq[from]);
            if (refine(&trial, 8) < last * (1 - 1e-5))
                break;
            memcpy(fit.freq, saved, sizeof saved);
            assign_blocks(stats);
            splits[to].gain = 0; /* try another table */
        }
        *stats = trial;
        ++moves;
    }
    return moves;
}

/** Fits the tables in up to \a passes passes over the columns, or until that
 * no longer helps. */
static void fit_tables(int passes)
{
    static struct table_stats stats;
    double last = INFINITY;
    int pass, moves;

    for (pass = 0; pass < passes; ++pass)
    {
        double bits = plan_all(1);
        if (fit.verbose)
            fprintf(stderr, "pass %d: %.5f bits per value, %zu blocks\n",
                pass + 1, bits, fit.n_blocks);
        if (bits > last * (1 - 1e-6))
            break;
        last = bits;
        refine(&stats, 20);
        moves = move_tables(&stats);
        refine(&stats, 20);
        if (fit.verbose && moves)
            fprintf(stderr, "moved %d tables\n", moves);
    }
}

/** Starts from tables for exponential distributions with various means. */
static void start_tables(void)
{
    double tokens[RNX_TANS_TOKENS];
    int tt, token;

    for (tt = 0; tt < fit.n_tables; ++tt)
    {
        double mean = 0.02 * pow(1000, (tt + 1.0) / fit.n_tables);
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
        {
            int extra = token - RNX_TANS_DIRECT;
            double lo = extra < 0 ? token : RNX_TANS_DIRECT - 1 + (1 << extra);
            double hi = extra < 0 ? token + 1 : RNX_TANS_DIRECT - 1 + (2 << extra);
            tokens[token] = exp(-lo / mean) - exp(-hi / mean);
        }
        set_table(fit.freq[tt], tokens, tt >= fit.n_tables - 2);
    }
}

/* ---- Output ---- */

/** Puts tables that are likely to yield small values first. */
static int cmp_table(const void *v_a, const void *v_b)
{
    const uint16_t *aa = v_a, *bb = v_b;
    int ii;

    for (ii = 0; ii < RNX_TANS_TOKENS; ++ii)
        if (aa[ii] != bb[ii])
            return bb[ii] - aa[ii];
    return 0;
}

/** Reads tables, in either format of print_tables(). */
static void read_tables(const char *filename)
{
    char line[1024];
    FILE *file = fopen(filename, "r");

    if (!file)
        die("%s: %s", filename, strerror(errno));
    fit.n_tables = 0;
    while (fgets(line, sizeof line, file))
    {
        long num[RNX_TANS_TOKENS + 1];
        int count = 0, sum = 0, ii;
        char *pos = line;

        while (*pos && count <= RNX_TANS_TOKENS)
        {
            if (*pos >= '0' && *pos <= '9')
                num[count++] = strtol(pos, &pos, 10);
            else
                ++pos;
        }
        if (count < RNX_TANS_TOKENS)
            continue;
        if (fit.n_tables == TANS_MAX_TABLES)
            die("%s: too many tables", filename);
        /* Markdown rows start with the table number. */
        for (ii = 0; ii < RNX_TANS_TOKENS; ++ii)
        {
            long val = num[count - RNX_TANS_TOKENS + ii];
            if (val > RNX_TANS_SIZE)
                die("%s: too many states: %s", filename, line);
            fit.freq[fit.n_tables][ii] = (uint16_t)val;
            sum += (int)val;
        }
        if (sum != RNX_TANS_SIZE)
            die("%s: wrong number of states: %s", filename, line);
        ++fit.n_tables;
    }
    fclose(file);
    if (!fit.n_tables)
        die("%s has no tables", filename);
}

/** Prints the tables, for rnx_tans.c or for Succinct_RINEX.md. */
static void print_tables(int markdown)
{
    int tt, token;

    for (tt = 0; tt < fit.n_tables; ++tt)
    {
        if (markdown)
            printf("| %d", tt);
        else
            printf("    {");
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
            printf("%s%d", markdown ? " | " : token ? ", " : " ",
                fit.freq[tt][token]);
        puts(markdown ? " |" : " },");
    }
}

/** Prints how many bits a value takes, by sample interval. */
static void print_sizes(FILE *out)
{
    double bits[MAX_INTERVALS] = { 0 }, count[MAX_INTERVALS] = { 0 };
    double all_bits = 0, all_count = 0;
    size_t ii;
    int kk;

    plan_all(0);
    for (ii = 0; ii < fit.n_columns; ++ii)
    {
        const struct column *col = &fit.columns[ii];
        bits[col->interval] += col->weight * (double)col->size / 256;
        count[col->interval] += col->weight * col->count;
    }
    for (kk = 0; kk < fit.n_intervals; ++kk)
    {
        fprintf(out, "%3d s: %.4f bits per value\n", fit.interval[kk],
            bits[kk] / count[kk]);
        all_bits += bits[kk];
        all_count += count[kk];
    }
    fprintf(out, "  all: %.4f bits per value\n", all_bits / all_count);
}

static void usage(FILE *out)
{
    fputs(
        "Usage: srnx_fit_tables [options] file.srnx...\n"
        "Fits the token tables of SOC3 chunks to files from rnx2srnx, and\n"
        "prints them.\n"
        "\n"
        "  --eval          Print only the sizes with the starting tables\n"
        "  --markdown      Print the tables as in Succinct_RINEX.md\n"
        "  --passes=N      Most passes over the files (default 20)\n"
        "  --start=FILE    Start from the tables that this program printed to\n"
        "                  FILE, or from the library's if FILE is \"-\"\n"
        "  --tables=N      Number of tables to fit (default 32)\n"
        "  --threads=N     Number of threads (default 4)\n"
        "  --values=N      Read about N values (default 200000) of each file,\n"
        "                  or 0 for all\n"
        "  -v, --verbose   Report progress\n", out);
}

static long number(const char *arg, long least, long most)
{
    char *end;
    long val = strtol(arg, &end, 10);

    if (end == arg || *end || val < least || val > most)
        die("Invalid number: %s", arg);
    return val;
}

int main(int argc, char *argv[])
{
    static const struct option options[] = {
        { "eval", no_argument, NULL, 'e' },
        { "help", no_argument, NULL, 'h' },
        { "markdown", no_argument, NULL, 'm' },
        { "passes", required_argument, NULL, 'p' },
        { "start", required_argument, NULL, 's' },
        { "tables", required_argument, NULL, 't' },
        { "threads", required_argument, NULL, 'j' },
        { "values", required_argument, NULL, 'n' },
        { "verbose", no_argument, NULL, 'v' },
        { NULL, 0, NULL, 0 }
    };
    const char *start = NULL;
    int opt, eval = 0, markdown = 0, passes = 20;
    size_t ii;

    fit.n_tables = RNX_TANS_TABLES;
    fit.n_threads = 4;
    fit.max_values = 200000;
    pthread_mutex_init(&fit.lock, NULL);
    while ((opt = getopt_long(argc, argv, "hv", options, NULL)) != -1)
    {
        switch (opt)
        {
        case 'e': eval = 1; break;
        case 'h': usage(stdout); return EXIT_SUCCESS;
        case 'j': fit.n_threads = (int)number(optarg, 1, MAX_THREADS); break;
        case 'm': markdown = 1; break;
        case 'n': fit.max_values = number(optarg, 0, LONG_MAX); break;
        case 'p': passes = (int)number(optarg, 0, 1000); break;
        case 's': start = optarg; break;
        case 't': fit.n_tables = (int)number(optarg, 2, TANS_MAX_TABLES); break;
        case 'v': fit.verbose = 1; break;
        default: usage(stderr); return EXIT_FAILURE;
        }
    }
    fit.files = argv + optind;
    fit.n_files = argc - optind;
    if (!fit.n_files)
    {
        usage(stderr);
        return EXIT_FAILURE;
    }

    if (start && strcmp(start, "-"))
        read_tables(start);
    else if (start || eval)
    {
        fit.n_tables = RNX_TANS_TABLES;
        memcpy(fit.freq, rnx_tans_freq, sizeof rnx_tans_freq);
    }
    else
        start_tables();

    run_job(read_file, (size_t)fit.n_files);
    if (!fit.n_columns)
        die("There are no values");
    qsort(fit.columns, fit.n_columns, sizeof *fit.columns, cmp_column);
    find_intervals();
    if (fit.verbose)
        fprintf(stderr, "%zu columns from %d files\n", fit.n_columns, fit.n_files);

    if (!eval)
    {
        fit_tables(passes);
        qsort(fit.freq, (size_t)fit.n_tables, sizeof fit.freq[0], cmp_table);
        print_tables(markdown);
    }
    if (eval || fit.verbose)
        print_sizes(eval ? stdout : stderr);

    for (ii = 0; ii < fit.n_columns; ++ii)
        free(fit.columns[ii].vals);
    for (ii = 0; ii < MAX_THREADS; ++ii)
        free(fit.lists[ii].blocks);
    free(fit.columns);
    free(fit.blocks);
    return EXIT_SUCCESS;
}
