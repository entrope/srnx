/** test_tans.c - Token tables of SOC3 chunks (SRNX 2.0).
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rnx_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tap.h>

/** Reads up to \a max rows of tables, in the format of Succinct_RINEX.md.
 * Returns the number of rows. */
static int read_rows(const char *path, uint16_t (*freq)[RNX_TANS_TOKENS],
    int max)
{
    FILE *file = fopen(path, "r");
    char line[1024];
    int n_rows = 0;

    if (!file)
        return -1;
    while (n_rows < max && fgets(line, sizeof line, file))
    {
        char *pos = strtok(line, "|"), *end;
        int count = 0;

        if (!pos || strtol(pos, &end, 10) != n_rows || end == pos)
            continue;
        pos = strtok(NULL, "|");
        for (; pos && count < RNX_TANS_TOKENS; pos = strtok(NULL, "|"))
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

int main(void)
{
    static uint16_t rows[RNX_TANS_TABLES + 1][RNX_TANS_TOKENS];
    int count;

    ok(valid_tables(rnx_tans_freq, RNX_TANS_TABLES),
        "tables have the right number of states, and one has every token");
    count = read_rows(SPEC_PATH, rows, RNX_TANS_TABLES + 1);
    ok(count == RNX_TANS_TABLES && !memcmp(rows, rnx_tans_freq,
        sizeof rnx_tans_freq), "Succinct_RINEX.md has the same tables");

    done_testing();
    return exit_status();
}
