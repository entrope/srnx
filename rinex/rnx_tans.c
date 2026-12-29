/** rnx_tans.c - Table-coded tokens for SOC3 values (SRNX 2.0).
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rnx_priv.h"
#include <pthread.h>

/* These are part of the format (Appendix B of Succinct_RINEX.md).  Each row
 * is how many of the RNX_TANS_SIZE states yield each token.  srnx_fit_tables
 * fitted them to 4308 files from CORS stations, with sample intervals from 1
 * to 30 s, on six days of 2026. */
const uint16_t rnx_tans_freq[RNX_TANS_TABLES][RNX_TANS_TOKENS] = {
    { 489, 12, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 474, 0, 1, 0, 0, 7, 8, 4, 3, 0, 0, 1, 1, 6, 0, 5, 1, 1, 0 },
    { 413, 12, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 4, 5, 62 },
    { 396, 62, 53, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 341, 86, 85, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 334, 9, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 4, 12, 36, 64, 39 },
    { 321, 91, 97, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 300, 154, 49, 8, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 268, 2, 1, 1, 1, 2, 1, 36, 32, 29, 31, 12, 11, 10, 33, 27, 11, 3, 1 },
    { 264, 143, 83, 15, 6, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 233, 97, 138, 14, 24, 2, 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 211, 154, 84, 38, 14, 5, 2, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1 },
    { 210, 148, 97, 36, 16, 4, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 182, 126, 102, 42, 30, 10, 6, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 179, 130, 109, 46, 32, 9, 5, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 161, 124, 105, 53, 38, 14, 9, 3, 2, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 },
    { 141, 120, 99, 64, 44, 22, 12, 5, 3, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 139, 118, 96, 62, 42, 22, 13, 6, 3, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 124, 109, 93, 67, 49, 29, 19, 10, 6, 3, 1, 1, 1, 0, 0, 0, 0, 0, 0 },
    { 113, 100, 89, 66, 52, 33, 23, 13, 8, 4, 3, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 110, 79, 77, 45, 47, 26, 25, 14, 15, 9, 9, 6, 6, 9, 11, 11, 6, 3, 4 },
    { 96, 87, 82, 65, 57, 39, 32, 20, 14, 8, 5, 3, 2, 1, 1, 0, 0, 0, 0 },
    { 85, 77, 74, 61, 57, 41, 36, 24, 20, 12, 9, 5, 4, 4, 2, 1, 0, 0, 0 },
    { 76, 68, 69, 56, 57, 40, 40, 26, 25, 15, 14, 8, 6, 7, 4, 1, 0, 0, 0 },
    { 76, 68, 69, 55, 56, 39, 40, 25, 25, 15, 13, 8, 6, 7, 5, 2, 1, 1, 1 },
    { 65, 61, 60, 53, 51, 42, 39, 30, 28, 20, 18, 12, 10, 12, 9, 2, 0, 0, 0 },
    { 61, 57, 57, 50, 49, 40, 39, 30, 29, 21, 19, 13, 12, 15, 13, 4, 1, 1, 1 },
    { 52, 47, 49, 42, 46, 36, 38, 28, 32, 22, 24, 16, 17, 23, 25, 13, 2, 0, 0 },
    { 49, 46, 46, 41, 42, 36, 36, 29, 30, 23, 23, 17, 17, 24, 28, 18, 5, 1, 1 },
    { 38, 35, 36, 33, 36, 30, 32, 26, 30, 23, 25, 18, 21, 32, 45, 38, 12, 1, 1 },
    { 30, 28, 29, 26, 28, 25, 27, 22, 26, 21, 23, 18, 21, 34, 55, 62, 32, 4, 1 },
    { 22, 21, 21, 19, 21, 19, 20, 17, 20, 17, 19, 15, 18, 31, 55, 80, 72, 22, 3 },
};

static uint32_t tans_decode[RNX_TANS_TABLES][RNX_TANS_SIZE];
static pthread_once_t tans_once = PTHREAD_ONCE_INIT;

static void tans_build(void)
{
    int table, token, ii;

    for (table = 0; table < RNX_TANS_TABLES; ++table)
    {
        unsigned char tokens[RNX_TANS_SIZE];
        unsigned from[RNX_TANS_TOKENS], pos = 0;

        /* Spread each token's states over the table. */
        for (token = 0; token < RNX_TANS_TOKENS; ++token)
        {
            from[token] = rnx_tans_freq[table][token];
            for (ii = 0; ii < rnx_tans_freq[table][token]; ++ii)
            {
                tokens[pos] = (unsigned char)token;
                pos = (pos + RNX_TANS_STEP) & (RNX_TANS_SIZE - 1);
            }
        }

        /* Number each token's states in increasing order, which keeps the
         * code close to the entropy of the frequencies. */
        for (ii = 0; ii < RNX_TANS_SIZE; ++ii)
        {
            unsigned num = from[token = tokens[ii]]++;
            int bits = RNX_TANS_LOG - (31 - __builtin_clz(num));
            int raw = 0, base = token;

            if (token == RNX_TANS_ESCAPE)
                base = RNX_TANS_ESCAPED;
            else if (token >= RNX_TANS_DIRECT)
            {
                raw = token - RNX_TANS_DIRECT;
                base = RNX_TANS_DIRECT - 1 + (1 << raw);
            }
            tans_decode[table][ii] = RNX_TANS_ENTRY(
                (num << bits) - RNX_TANS_SIZE, bits, raw, base);
        }
    }
}

const uint32_t (*rnx_tans_tables(void))[RNX_TANS_SIZE]
{
    pthread_once(&tans_once, tans_build);
    return (const uint32_t (*)[RNX_TANS_SIZE])tans_decode;
}
