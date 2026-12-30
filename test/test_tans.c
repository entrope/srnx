/** test_tans.c - Token tables of SOC3 chunks (SRNX 2.0), and the
 * program that fits them.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "bin/tans_plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tap.h>

static const char *srnx_path = "test_tans.srnx";
static const char *tables_path = "test_tans.txt";
static const char *again_path = "test_tans_again.txt";

/** Reads up to \a max rows of tables, in the format of Succinct_RINEX.md if
 * \a markdown is set, else as in rnx_tans.c.  Returns the number of rows. */
static int read_rows(const char *path, int markdown,
    uint16_t (*freq)[RNX_TANS_TOKENS], int max)
{
    FILE *file = fopen(path, "r");
    char line[1024];
    int n_rows = 0;

    if (!file)
        return -1;
    while (n_rows < max && fgets(line, sizeof line, file))
    {
        const char *sep = markdown ? "|" : ",{ ";
        char *pos = strtok(line, sep), *end;
        int count = 0;

        if (markdown && (!pos || strtol(pos, &end, 10) != n_rows || end == pos))
            continue;
        if (markdown)
            pos = strtok(NULL, sep);
        for (; pos && count < RNX_TANS_TOKENS; pos = strtok(NULL, sep))
        {
            long val = strtol(pos, &end, 10);
            if (end == pos)
                break;
            freq[n_rows][count++] = (uint16_t)val;
        }
        n_rows += count == RNX_TANS_TOKENS;
    }
    fclose(file);
    return n_rows;
}

/** Are these valid tables, at least one of which has every token? */
static int valid_tables(const uint16_t (*freq)[RNX_TANS_TOKENS], int n_rows)
{
    int complete = 0, row, token;

    for (row = 0; row < n_rows; ++row)
    {
        int sum = 0, used = 0;
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
        {
            sum += freq[row][token];
            used += freq[row][token] > 0;
        }
        if (sum != RNX_TANS_SIZE)
            return 0;
        complete += used == RNX_TANS_TOKENS;
    }
    return complete > 0;
}

static int run(const char *command)
{
    int res = system(command);
    if (res)
        diag("%s: status %d", command, res);
    return res;
}

/** Changes the last byte before the digest of the second SOC3 chunk in
 * \a srnx_path, without a digest of the file to notice that. */
static void damage_chunk(void)
{
    static unsigned char buf[1 << 20];
    FILE *file = fopen(srnx_path, "r+b");
    size_t len = file ? fread(buf, 1, sizeof buf, file) : 0, ii, size;
    int found = 0, shift;

    for (ii = 0; ii + 16 < len; ++ii)
        if (!memcmp(buf + ii, "SOC3", 4) && ++found == 2)
            break;
    if (found < 2)
        BAIL_OUT("no SOC3 chunk to damage");
    for (ii += 4, size = 0, shift = 0; buf[ii] & 128; shift += 7)
        size |= (size_t)(buf[ii++] & 127) << shift;
    size |= (size_t)buf[ii++] << shift;
    fseek(file, (long)(ii + size - 1), SEEK_SET);
    fputc(buf[ii + size - 1] ^ 16, file);
    fclose(file);
}

/** Writes files with different intervals, and checks that the output of
 * --eval lists those in order whatever the threads do. */
static void test_intervals(void)
{
    static const int intervals[] = { 30, 2, 15, 1, 10, 5 };
    const int n_files = sizeof intervals / sizeof intervals[0];
    char cmd[1024], line[128];
    int ii, epoch, count = 0, sorted = 1, last = -1, seconds, res = 0;
    FILE *file;

    for (ii = 0; ii < n_files; ++ii)
    {
        file = fopen("test_tans.rnx", "w");
        if (!file)
            BAIL_OUT("cannot write test_tans.rnx");
        fprintf(file, "%-60sRINEX VERSION / TYPE\n%-60sSYS / # / OBS TYPES\n"
            "%-60sEND OF HEADER\n",
            "     3.04           OBSERVATION DATA    G", "G    1 C1C", "");
        /* Files of different sizes take different times. */
        for (epoch = 0; epoch < 20 + 100 * (ii % 3); ++epoch)
        {
            seconds = epoch * intervals[ii];
            fprintf(file, "> 2024 10 01 %02d %02d %2d.0000000  0  1\n"
                "G01%14.3f\n", seconds / 3600, seconds / 60 % 60, seconds % 60,
                2e7 + epoch * epoch % 97);
        }
        fclose(file);
        snprintf(cmd, sizeof cmd, "test_tans_%d.srnx", ii);
        remove(cmd);
        snprintf(cmd, sizeof cmd, RNX2SRNX_PATH
            " test_tans.rnx test_tans_%d.srnx", ii);
        res |= run(cmd);
    }
    ok(res == 0, "write files with various intervals");
    ok(run(FIT_TABLES_PATH " --eval --threads=6 test_tans_[0-9].srnx"
        " > test_tans.txt") == 0, "evaluate the tables for them");
    file = fopen(tables_path, "r");
    while (file && fgets(line, sizeof line, file))
    {
        if (sscanf(line, "%d s:", &seconds) != 1)
            continue;
        sorted &= seconds > last;
        last = seconds;
        count++;
    }
    if (file)
        fclose(file);
    ok(sorted && count == n_files, "it lists the %d intervals in order", count);
    for (ii = 0; ii < n_files; ++ii)
    {
        snprintf(cmd, sizeof cmd, "test_tans_%d.srnx", ii);
        remove(cmd);
    }
    remove("test_tans.rnx");
}

/** Checks that outliers do not spoil the choice of blocks for the values around
 * them, and that quick estimates are close to the size of the chosen blocks. */
static void check_plan(void)
{
    enum { COUNT = 4096, SPACING = 256 };
    static int32_t costs[RNX_TANS_TOKENS * RNX_TANS_TABLES];
    static struct tans_choice choices[COUNT / TANS_GRID + 1];
    static uint64_t uu[COUNT];
    static int64_t vals[COUNT];
    int64_t plain, spiky, more = 0;
    uint64_t rng = 1;
    double ratio;
    int ii, jj, round;

    tans_costs(costs, rnx_tans_freq, RNX_TANS_TABLES);
    for (ii = 0; ii < COUNT; ++ii)
    {
        /* Sums of a few random numbers are more like noise than one is. */
        for (jj = 0; jj < 6; ++jj)
        {
            rng = rng * 6364136223846793005u + 1442695040888963407u;
            vals[ii] += (int64_t)(rng >> 54) - 512;
        }
    }
    for (round = 0; round < 2; ++round)
    {
        for (ii = 0; ii < COUNT; ++ii)
            uu[ii] = ((uint64_t)vals[ii] << 1) ^ (uint64_t)(vals[ii] >> 63);
        spiky = tans_plan(uu, COUNT, costs, RNX_TANS_TABLES, choices);
        ratio = (double)tans_estimate(vals, COUNT) / (double)spiky;
        ok(ratio > 0.95 && ratio < 1.1, "%s outliers, the estimate is close (%.3f)",
            round ? "with" : "without", ratio);
        if (round)
            break;
        plain = spiky;
        for (ii = SPACING / 2; ii < COUNT; ii += SPACING)
            vals[ii] += (int64_t)1 << 36;
    }
    more = (spiky - plain) / 256 / (COUNT / SPACING);
    ok(more > 0 && more < 64, "an outlier costs few bits (%d)", (int)more);
}

int main(void)
{
    static uint16_t rows[RNX_TANS_TABLES + 1][RNX_TANS_TOKENS];
    static uint16_t again[RNX_TANS_TABLES + 1][RNX_TANS_TOKENS];
    const uint16_t some[2][RNX_TANS_TOKENS] = { { 256, 184, 72 }, { 1, 511 } };
    int32_t costs[RNX_TANS_TOKENS * 2];
    int count;

    ok(valid_tables(rnx_tans_freq, RNX_TANS_TABLES),
        "tables have the right number of states, and one has every token");
    count = read_rows(SPEC_PATH, 1, rows, RNX_TANS_TABLES + 1);
    ok(count == RNX_TANS_TABLES && !memcmp(rows, rnx_tans_freq,
        sizeof rnx_tans_freq), "Succinct_RINEX.md has the same tables");

    /* 256 * log2(512 / 184) = 377.98, and for 72 it is 724.499. */
    tans_costs(costs, some, 2);
    ok(costs[0] == 256 && costs[1] == 2304 && costs[2] == 378
        && costs[3] == 1 && costs[4] == 724 && costs[5] > 1000000,
        "costs of tokens");
    check_plan();

    remove(srnx_path);
    ok(run(RNX2SRNX_PATH " " FIXTURE_PATH " test_tans.srnx >/dev/null") == 0,
        "write a file with SOC3 chunks");
    ok(run(FIT_TABLES_PATH " --passes=3 --values=0 --threads=3 test_tans.srnx"
        " > test_tans.txt") == 0, "fit tables to it");
    count = read_rows(tables_path, 0, rows, RNX_TANS_TABLES + 1);
    ok(count == RNX_TANS_TABLES && valid_tables(
        (const uint16_t (*)[RNX_TANS_TOKENS])rows, count), "they are valid");

    /* With no passes, this only reads and prints the tables. */
    ok(run(FIT_TABLES_PATH " --passes=0 --start=test_tans.txt --markdown"
        " test_tans.srnx > test_tans_again.txt") == 0
        && read_rows(again_path, 1, again, RNX_TANS_TABLES + 1) == count
        && !memcmp(rows, again, sizeof rows), "read them, and print as Markdown");
    ok(run(FIT_TABLES_PATH " --passes=0 --start=test_tans_again.txt"
        " test_tans.srnx > test_tans.txt") == 0
        && read_rows(tables_path, 0, again, RNX_TANS_TABLES + 1) == count
        && !memcmp(rows, again, sizeof rows), "read the Markdown");
    ok(run(FIT_TABLES_PATH " --eval test_tans.srnx > test_tans.txt") == 0,
        "evaluate the present tables");

    remove(srnx_path);
    if (run(RNX2SRNX_PATH " --file-digest=0 " FIXTURE_PATH
        " test_tans.srnx >/dev/null"))
        BAIL_OUT("cannot convert the fixture");
    damage_chunk();
    ok(run(FIT_TABLES_PATH " --eval --values=0 test_tans.srnx"
        " > test_tans.txt 2>/dev/null") != 0, "a bad chunk digest is an error");
    test_intervals();

    remove(srnx_path);
    remove(tables_path);
    remove(again_path);
    done_testing();
    return exit_status();
}
