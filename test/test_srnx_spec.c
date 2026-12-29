/** test_srnx_spec.c - SRNX files that rnx2srnx does not write.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * Builds small files by hand, as Succinct_RINEX.md describes them, to check
 * how the library and tools read: the leap second example for the rate
 * predictor, indicators of absent observations, the reserved value -2^63,
 * values near the limits of 64 bits, a chunk that is its own SSI reference,
 * files with both new and old observation chunks, files without an epoch
 * chunk, SDIR offsets that lead nowhere, and events and satellites at epochs
 * that the file does not have.
 */

#include "rinex/digest.h"
#include "rinex/rinex.h"
#include "rinex/rinex_load.h"
#include "rinex/rnx_priv.h"
#include "rinex/srnx.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <tap.h>
#include <unistd.h>

static const char header[] =
    "     3.04           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n"
    "G    2 L1C D1C                                              SYS / # / OBS TYPES\n"
    "                                                            END OF HEADER\n";

static const char *spec_path = "test_srnx_spec.srnx";
static const char *new_path = "test_srnx_spec_new.srnx";
static const char *text_path = "test_srnx_spec.rnx";

/** A chunk digest (CRC32C) that every build supports. */
#define TEST_DIGEST 2

/** A buffer that a file or part of one is built in. */
struct bytes
{
    unsigned char data[4096];
    size_t used;
};

static void put(struct bytes *out, const void *data, size_t len)
{
    if (len > sizeof out->data - out->used)
        BAIL_OUT("test file is too large");
    if (len)
        memcpy(out->data + out->used, data, len);
    out->used += len;
}

static void put_byte(struct bytes *out, int value)
{
    unsigned char byte = (unsigned char)value;
    put(out, &byte, 1);
}

static void put_uleb(struct bytes *out, uint64_t value)
{
    for (; value >= 128; value >>= 7)
        put_byte(out, (int)(value & 127) | 128);
    put_byte(out, (int)value);
}

static void put_sleb(struct bytes *out, int64_t value)
{
    put_uleb(out, (uint64_t)value << 1 ^ (uint64_t)(value >> 63));
}

/** Appends a chunk, returning its offset in the file. */
static size_t put_chunk(struct bytes *out, const char *fourcc,
    const struct bytes *payload)
{
    size_t offset = out->used;
    put(out, fourcc, 4);
    put_uleb(out, payload->used);
    put(out, payload->data, payload->used);
    return offset;
}

/** Starts a file of version 2.0, or 1.0, that has no digests or SDIR. */
static void start_file(struct bytes *out, int major)
{
    struct bytes payload = { .used = 0 };

    out->used = 0;
    put_uleb(&payload, (uint64_t)major);
    put(&payload, "\0\0\0\0", 4);
    put_chunk(out, "SRNX", &payload);
    payload.used = 0;
    put(&payload, header, sizeof header - 1);
    put_chunk(out, "RHDR", &payload);
}

/** Appends an EPO2 chunk with \a count epochs, one second apart. */
static void put_epochs(struct bytes *out, int count)
{
    struct bytes payload = { .used = 0 };

    put_uleb(&payload, (uint64_t)count);
    put_sleb(&payload, -1);
    put_uleb(&payload, (uint64_t)count - 1);
    put_uleb(&payload, 20240301);
    put_uleb(&payload, 0);
    put_chunk(out, "EPO2", &payload);
}

/** Appends a SATE chunk for G01, present at all \a count epochs, whose
 * signals are at offsets \a phase and \a doppler (or 0 if missing). */
static void put_satellite(struct bytes *out, int count, size_t phase,
    size_t doppler)
{
    struct bytes payload = { .used = 0 };

    put(&payload, "G01", 4);
    put_sleb(&payload, phase ? (int64_t)phase - (int64_t)out->used : 0);
    put_sleb(&payload, doppler ? (int64_t)doppler - (int64_t)out->used : 0);
    put_uleb(&payload, 0);
    put_uleb(&payload, 0);
    put_uleb(&payload, (uint64_t)count - 1);
    put_chunk(out, "SATE", &payload);
}

/** Appends one block and the tokens for the \a count values \a vals[].  Each
 * must be small, or all must be large in magnitude. */
static void put_coded(struct bytes *out, const int64_t *vals, int count)
{
    const uint32_t (*tables)[RNX_TANS_SIZE] = rnx_tans_tables();
    struct bytes block = { .used = 0 };
    unsigned char stream[256] = { 0 };
    uint64_t zigzag[16];
    int64_t move[16] = { 0 };
    int width[16] = { 0 }, state[2], shift = 0, table, ii, jj, st, pos = 0;

    if (count > 16)
        BAIL_OUT("too many values");
    for (ii = 0; ii < count; ++ii)
    {
        zigzag[ii] = (uint64_t)vals[ii] << 1 ^ (uint64_t)(vals[ii] >> 63);
        if (zigzag[ii] > RNX_TANS_DIRECT)
            shift = 31;
    }

    /* Work backwards from states of zero, with a table that allows it. */
    for (table = 0; table < RNX_TANS_TABLES; ++table)
    {
        state[0] = state[1] = 0;
        for (ii = count - 1; ii >= 0; --ii)
        {
            uint64_t base = zigzag[ii] >> shift;
            if (base > RNX_TANS_ESCAPED)
                base = RNX_TANS_ESCAPED;
            for (st = 0; st < RNX_TANS_SIZE; ++st)
            {
                uint32_t entry = tables[table][st];
                int next = (int)RNX_TANS_NEXT(entry);
                if (RNX_TANS_BASE(entry) == base && !RNX_TANS_RAW(entry)
                    && state[ii & 1] >= next
                    && state[ii & 1] - next < 1 << RNX_TANS_BITS(entry))
                    break;
            }
            if (st == RNX_TANS_SIZE)
                break;
            move[ii] = state[ii & 1] - (int)RNX_TANS_NEXT(tables[table][st]);
            width[ii] = (int)RNX_TANS_BITS(tables[table][st]);
            state[ii & 1] = st;
        }
        if (ii < 0)
            break;
    }
    if (table == RNX_TANS_TABLES)
        BAIL_OUT("no table for these values");

    if (count)
    {
        put_byte(&block, RNX_TANS_REST << 5 | shift);
        put_byte(&block, table);
        for (jj = shift - 1; jj >= 0; --jj)
        {
            unsigned char row[2] = { 0 };
            for (ii = 0; ii < count; ++ii)
                row[ii / 8] |= (unsigned char)((zigzag[ii] >> jj & 1) << (7 - ii % 8));
            put(&block, row, (size_t)(count + 7) / 8);
        }
        for (ii = 0; ii < count; ++ii)
            if (zigzag[ii] >> shift >= RNX_TANS_ESCAPED)
                put_uleb(&block, (zigzag[ii] >> shift) - RNX_TANS_ESCAPED);
    }
    put_uleb(out, block.used);
    put(out, block.data, block.used);

    for (ii = -2; ii < count; ++ii)
    {
        int64_t bits = ii < 0 ? state[ii + 2] : move[ii];
        int n_bits = ii < 0 ? RNX_TANS_LOG : width[ii];
        for (jj = 0; jj < n_bits; ++jj, ++pos)
            stream[pos / 8] |= (unsigned char)((bits >> jj & 1) << (pos % 8));
    }
    put(out, stream, (size_t)(pos + 7) / 8);
}

/** Appends packed values without a predictor: \a vals[], where INT64_MIN
 * marks absent ones. */
static void put_packed(struct bytes *out, const int64_t *vals, int count)
{
    struct bytes gaps = { .used = 0 };
    int64_t coded[16];
    int ii, start, last = 0, n_gaps = 0, n_coded = 0;

    for (ii = 0; ii < count; ++ii)
    {
        if (vals[ii] != INT64_MIN)
        {
            coded[n_coded++] = vals[ii];
            continue;
        }
        for (start = ii; ii + 1 < count && vals[ii + 1] == INT64_MIN; )
            ++ii;
        put_uleb(&gaps, (uint64_t)(start - last));
        put_uleb(&gaps, (uint64_t)(ii - start));
        last = ii + 1;
        ++n_gaps;
    }
    put_uleb(out, 0);
    put_uleb(out, (uint64_t)n_gaps);
    put(out, gaps.data, gaps.used);
    put_coded(out, coded, n_coded);
}

/** Appends the start of a SOC3 payload for G01.
 * \param[in] ind The LLI and then the SSI of each value, or NULL. */
static void put_soc3_start(struct bytes *out, const char *code, int count,
    const char *ind, int mode)
{
    static const char symbols[] = " 0123456789";
    int ii, which;

    put(out, "G01", 4);
    put(out, code, 4);
    put_uleb(out, (uint64_t)count - 1);
    for (which = 0; which < 2; ++which)
    {
        if (which)
            put_uleb(out, (uint64_t)mode);
        put_uleb(out, ind ? (uint64_t)count : 0);
        for (ii = 0; ind && ii < count; ++ii)
            put_uleb(out, (uint64_t)(strchr(symbols, ind[2 * ii + which]) - symbols));
    }
}

/** Appends an unpredicted SOC3 chunk for G01, returning its offset. */
static size_t put_soc3(struct bytes *out, const char *code,
    const int64_t *vals, const char *ind, int count)
{
    struct bytes payload = { .used = 0 };

    put_soc3_start(&payload, code, count, ind, 0);
    put_packed(&payload, vals, count);
    return put_chunk(out, "SOC3", &payload);
}

static void write_file(const struct bytes *file)
{
    FILE *out = fopen(spec_path, "wb");
    if (!out || fwrite(file->data, 1, file->used, out) != file->used
        || fclose(out))
        BAIL_OUT("cannot write %s", spec_path);
}

/** Runs a command, returning its exit status. */
static int run(const char *command)
{
    int res = system(command);
    return WIFEXITED(res) ? WEXITSTATUS(res) : -1;
}

/** Returns the contents of a file, which stay valid until the next call. */
static const char *contents(const char *path, size_t *p_len)
{
    static char text[8192];
    FILE *file = fopen(path, "rb");

    *p_len = file ? fread(text, 1, sizeof text - 1, file) : 0;
    text[*p_len] = '\0';
    if (file)
        fclose(file);
    return text;
}

/** Returns the column of G01 for header code \a idx, or NULL. */
static const int64_t *column(const struct rinex_data *data, int idx, int *p_start)
{
    const struct rinex_range *range = &data->sys['G' & 31].sv;
    const struct rinex_satellite_data *sv
        = range->start < range->end ? data->sv[range->start] : NULL;
    *p_start = sv ? sv->start[idx] : -1;
    return *p_start < 0 ? NULL : data->obs + *p_start;
}

/* ---- Rate predictors at a leap second ---- */

/** Checks the example in the "Predictor" section of Succinct_RINEX.md. */
static void test_leap_second(void)
{
    static const int64_t phase[5] = { 0, 100, 200, 300, 400 };
    /* Predictions, or INT64_MIN if not available. */
    static const int64_t want[3][5] = {
        { INT64_MIN, 100, 100, INT64_MIN, 100 },
        { INT64_MIN, 100, 200, 200, INT64_MIN },
        { 100, 100, INT64_MIN, 100, INT64_MIN },
    };
    static const int64_t zeros[5] = { 0 };
    int stencil, ii;

    for (stencil = 0; stencil < 3; ++stencil)
    {
        struct bytes file, payload = { .used = 0 }, unpred = { .used = 0 };
        struct rinex_data data;
        const int64_t *obs;
        int64_t last = 0;
        size_t refs, target;
        int n_unpred = 0, start, res, good;

        start_file(&file, 2);
        put_uleb(&payload, 5);
        put_sleb(&payload, -1);
        put_uleb(&payload, 2);
        put_uleb(&payload, 20161231);
        put_uleb(&payload, 235958 * UINT64_C(1000000000000));
        put_sleb(&payload, -1);
        put_uleb(&payload, 1);
        put_uleb(&payload, 20170101);
        put_uleb(&payload, 0);
        put_chunk(&file, "EPO2", &payload);
        refs = put_soc3(&file, "L1C", phase, NULL, 5);

        /* The Doppler equals its prediction, or else k + 7. */
        payload.used = 0;
        put_soc3_start(&payload, "D1C", 5, NULL, SRNX_PRED_RATE);
        put_uleb(&payload, 0);  /* reference */
        put_sleb(&payload, 1);  /* num */
        put_uleb(&payload, 1);  /* den */
        put_uleb(&payload, (uint64_t)stencil);
        put_uleb(&payload, 0);  /* max_span */
        for (ii = 0; ii < 5; ++ii)
        {
            if (want[stencil][ii] != INT64_MIN)
                continue;
            put_sleb(&unpred, ii + 7 - last);
            last = ii + 7;
            ++n_unpred;
        }
        put_uleb(&payload, 0);  /* schema */
        put_uleb(&payload, 0);  /* gaps */
        put_uleb(&payload, (uint64_t)n_unpred);
        put(&payload, unpred.data, unpred.used);
        put_coded(&payload, zeros, 5 - n_unpred);
        target = put_chunk(&file, "SOC3", &payload);
        put_satellite(&file, 5, refs, target);
        write_file(&file);

        res = srnx_load(spec_path, &data);
        ok(!res && data.epoch_used == 5 && data.epoch[2].hh_mm == 2359
            && data.epoch[2].sec_e7 == 600000000, "stencil %d: load (%s)",
            stencil, res ? data.error : "ok");
        if (res)
            continue;
        obs = column(&data, 1, &start);
        for (good = obs != NULL, ii = 0; good && ii < 5; ++ii)
        {
            int64_t val = want[stencil][ii] == INT64_MIN ? ii + 7
                : want[stencil][ii];
            good = obs[ii] == val;
            if (!good)
                diag("epoch %d: %lld, want %lld", ii, (long long)obs[ii],
                    (long long)val);
        }
        ok(good, "stencil %d: predictions across a leap second", stencil);
        free_rinex_data(&data);
    }
}

/* ---- The longest span of EPO2 ---- */

/** Checks two epochs that are 2^63 - 1 picoseconds apart, and whose times
 * are not multiples of 1e-7 s, with the later one first if \a reverse. */
static void test_longest_span(int reverse)
{
    static const uint64_t dates[2] = { 20240101, 20240416 };
    static const uint64_t times[2] = { 99999, 180252036854875806 };
    static const int64_t phase[2] = { 0, 9223372036854 };
    static const int64_t zero = 0;
    struct bytes file, payload = { .used = 0 };
    struct rinex_data data;
    const int64_t *obs;
    size_t refs, target;
    int ii, start, res;

    start_file(&file, 2);
    put_uleb(&payload, 2);
    for (ii = 0; ii < 2; ++ii)
    {
        put_sleb(&payload, 0);
        put_uleb(&payload, 0);
        put_uleb(&payload, dates[ii ^ reverse]);
        put_uleb(&payload, times[ii ^ reverse]);
    }
    put_chunk(&file, "EPO2", &payload);
    refs = put_soc3(&file, "L1C", phase, NULL, 2);

    /* A backward difference is available only for the later epoch, and only
     * if that is second: 9223372036854 * 1e12 / (2^63 - 1) = 1e6. */
    payload.used = 0;
    put_soc3_start(&payload, "D1C", 2, NULL, SRNX_PRED_RATE);
    put_uleb(&payload, 0);
    put_sleb(&payload, 1);
    put_uleb(&payload, 1);
    put(&payload, "\0\0\0\0", 4); /* stencil, max_span, schema, gaps */
    put_uleb(&payload, reverse ? 2 : 1);
    put_sleb(&payload, 5);
    if (reverse)
        put_sleb(&payload, 1);
    put_coded(&payload, &zero, !reverse);
    target = put_chunk(&file, "SOC3", &payload);
    put_satellite(&file, 2, refs, target);
    write_file(&file);

    res = srnx_load(spec_path, &data);
    obs = res ? NULL : column(&data, 1, &start);
    ok(obs && obs[0] == 5 && obs[1] == (reverse ? 6 : 1000000),
        "rate over the longest span%s (%s)", reverse ? ", backward" : "",
        res ? data.error : "ok");
    if (!res)
        free_rinex_data(&data);
    remove(new_path);
    ok(run(RNX2SRNX_PATH " --recompress test_srnx_spec.srnx"
        " test_srnx_spec_new.srnx") == 0
        && run(RNXCMP_PATH " test_srnx_spec.srnx test_srnx_spec_new.srnx") == 0,
        "rnx2srnx re-encodes it");
}

/* ---- Indicators of absent observations ---- */

static void test_blank_indicators(void)
{
    static const int64_t phase[4] = { 1, INT64_MIN, INT64_MIN, 2 };
    static const int64_t doppler[4] = { INT64_MIN, INT64_MIN, INT64_MIN, INT64_MIN };
    static const char phase_ind[] = " 517   6";
    static const char doppler_ind[] = "    1  9";
    static const char want[] =
        "> 2024 03 01 00 00  0.0000000  0  1\nG01          .001 5\n"
        "> 2024 03 01 00 00  1.0000000  0  1\nG01              17\n"
        "> 2024 03 01 00 00  2.0000000  0  1\nG01                              1\n"
        "> 2024 03 01 00 00  3.0000000  0  1\nG01          .002 6               9\n";
    static const char *const formats[] = { "", "--soc2", "--socd" };
    struct bytes file;
    struct rinex_data data;
    char command[1024];
    const char *text;
    size_t offset[2], len, ii;
    int start[2], res;

    start_file(&file, 2);
    put_epochs(&file, 4);
    offset[0] = put_soc3(&file, "L1C", phase, phase_ind, 4);
    offset[1] = put_soc3(&file, "D1C", doppler, doppler_ind, 4);
    put_satellite(&file, 4, offset[0], offset[1]);
    write_file(&file);

    res = srnx_load(spec_path, &data);
    ok(!res, "load blank observations with indicators (%s)",
        res ? data.error : "ok");
    if (!res)
    {
        column(&data, 0, &start[0]);
        column(&data, 1, &start[1]);
        for (ii = 0; ii < 4 && start[0] >= 0 && start[1] >= 0; ++ii)
        {
            if (data.lli[start[0] + ii] != phase_ind[2 * ii]
                || data.ssi[start[0] + ii] != phase_ind[2 * ii + 1]
                || data.lli[start[1] + ii] != doppler_ind[2 * ii]
                || data.ssi[start[1] + ii] != doppler_ind[2 * ii + 1]
                || data.obs[start[0] + ii] != phase[ii]
                || data.obs[start[1] + ii] != INT64_MIN)
                break;
        }
        ok(ii == 4, "columns have the indicators");
        free_rinex_data(&data);
    }

    ok(run(SRNX2RNX_PATH " test_srnx_spec.srnx test_srnx_spec.rnx") == 0,
        "srnx2rnx converts them");
    text = contents(text_path, &len);
    text = strstr(text, "END OF HEADER\n");
    ok(text && !strcmp(text + 14, want), "srnx2rnx writes the indicators");
    if (text && strcmp(text + 14, want))
        diag("got:\n%swant:\n%s", text + 14, want);

    for (ii = 0; ii < sizeof formats / sizeof formats[0]; ++ii)
    {
        /* rnxcmp must see them in the SRNX file, and in the text. */
        remove(new_path);
        snprintf(command, sizeof command, RNX2SRNX_PATH " --recompress %s"
            " test_srnx_spec.srnx test_srnx_spec_new.srnx", formats[ii]);
        ok(run(command) == 0, "rnx2srnx --recompress %s", formats[ii]);
        ok(run(RNXCMP_PATH " test_srnx_spec.srnx test_srnx_spec_new.srnx") == 0
            && run(RNXCMP_PATH " test_srnx_spec.rnx test_srnx_spec_new.srnx") == 0,
            "nothing was lost");
    }

    /* Remove one indicator at a time: only that differs. */
    for (ii = 0; ii < 2; ++ii)
    {
        const char *where = strstr(want, ii ? "17\n" : "9\n");
        char changed[sizeof want];
        FILE *out = fopen(text_path, "w");

        strcpy(changed, want);
        changed[where - want] = ' ';
        if (!out || fprintf(out, "%s%s", header, changed) < 0 || fclose(out))
            BAIL_OUT("cannot write %s", text_path);
        ok(run(RNXCMP_PATH " test_srnx_spec.rnx test_srnx_spec_new.srnx"
            " >/dev/null") != 0, "rnxcmp reports a lost indicator");
    }
}

/* ---- The reserved value ---- */

/** Writes a file with a clock value of \a clock, and L1C that is predicted
 * as \a clock / 2^63.  Returns the result of loading it. */
static int load_clock(int64_t clock, struct rinex_data *data)
{
    struct bytes file, packed = { .used = 0 }, payload = { .used = 0 };
    const int64_t zero = 0;
    size_t offset;

    start_file(&file, 2);
    put_epochs(&file, 1);

    /* INT64_MIN would be a gap for put_packed(). */
    put(&packed, "\0", 2);
    put_coded(&packed, &clock, 1);
    put_uleb(&payload, 0);
    put_uleb(&payload, packed.used);
    put(&payload, packed.data, packed.used);
    put_chunk(&file, "RCLK", &payload);

    payload.used = 0;
    put_soc3_start(&payload, "L1C", 1, NULL, SRNX_PRED_CLOCK);
    put_uleb(&payload, 0);
    put_sleb(&payload, 1);
    put_uleb(&payload, UINT64_C(1) << 63);
    put(&payload, "\0\0", 3);
    put_coded(&payload, &zero, 1);
    offset = put_chunk(&file, "SOC3", &payload);
    put_satellite(&file, 1, offset, 0);
    write_file(&file);
    return srnx_load(spec_path, data);
}

static void test_reserved_value(void)
{
    static const int64_t clocks[] = { INT64_MIN + 1, INT64_MAX };
    struct rinex_data data;
    const int64_t *obs;
    size_t ii;
    int start, res;

    for (ii = 0; ii < 2; ++ii)
    {
        res = load_clock(clocks[ii], &data);
        obs = res ? NULL : column(&data, 0, &start);
        ok(obs && obs[0] == (ii ? 1 : -1), "clock value %lld (%s)",
            (long long)clocks[ii], res ? data.error : "ok");
        if (!res)
            free_rinex_data(&data);
    }
    res = load_clock(INT64_MIN, &data);
    ok(res && strstr(data.error, "reserved value"),
        "a clock value of -2^63 is an error (%s)", data.error);
    if (!res)
        free_rinex_data(&data);
}

/* ---- Values near the limits ---- */

/** Appends a SOCD chunk for G01, which can hold any values, returning its
 * offset. */
static size_t put_socd(struct bytes *out, const char *code,
    const int64_t *vals, int count)
{
    struct bytes payload = { .used = 0 }, packed = { .used = 0 };
    int ii;

    put(&payload, "G01", 4);
    put(&payload, code, 4);
    put_uleb(&payload, (uint64_t)count - 1);
    put(&payload, "\0", 2);     /* LLIs, SSIs */
    put_uleb(&packed, 0);       /* schema */
    put_byte(&packed, 0xFF);
    put_byte(&packed, count - 1);
    for (ii = 0; ii < count; ++ii)
        put_sleb(&packed, vals[ii]);
    put_uleb(&payload, packed.used);
    put(&payload, packed.data, packed.used);
    return put_chunk(out, "SOCD", &payload);
}

/** Re-encodes L1C \a phase and D1C \a doppler in each format, and from
 * stdin (which loads them by epoch), and checks that the values stay the
 * same. */
static void check_reencode(const int64_t *phase, const int64_t *doppler,
    int count, const char *what)
{
    static const char *const args[] = {
        "test_srnx_spec.srnx test_srnx_spec_new.srnx",
        "--soc2 test_srnx_spec.srnx test_srnx_spec_new.srnx",
        "--socd test_srnx_spec.srnx test_srnx_spec_new.srnx",
        "- test_srnx_spec_new.srnx < test_srnx_spec.srnx" };
    struct bytes file;
    struct rinex_data data;
    const int64_t *obs;
    size_t offset[2], ii;
    char cmd[1024];
    int start, res, same;

    start_file(&file, 2);
    put_epochs(&file, count);
    offset[0] = put_socd(&file, "L1C", phase, count);
    offset[1] = put_socd(&file, "D1C", doppler, count);
    put_satellite(&file, count, offset[0], offset[1]);
    write_file(&file);
    for (ii = 0; ii < sizeof args / sizeof args[0]; ++ii)
    {
        remove(new_path);
        snprintf(cmd, sizeof cmd, RNX2SRNX_PATH " --recompress %s", args[ii]);
        res = run(cmd);
        if (!res)
            res = srnx_load(new_path, &data);
        same = !res;
        if (!res)
        {
            obs = column(&data, 0, &start);
            same = obs && !memcmp(obs, phase, (size_t)count * sizeof *obs);
            obs = column(&data, 1, &start);
            same = same && obs
                && !memcmp(obs, doppler, (size_t)count * sizeof *obs);
            free_rinex_data(&data);
        }
        ok(same, "%s: rnx2srnx --recompress %s", what, args[ii]);
    }
}

static void test_extreme_values(void)
{
    static const int64_t limits[6] = { INT64_MIN + 1, INT64_MAX,
        INT64_MIN + 1, INT64_MIN + 2, INT64_MAX, 0 };
    static const int64_t zeros[6] = { 0 };
    int64_t phase[24], doppler[24];
    unsigned seed = 7;
    int ii, off;

    check_reencode(limits, zeros, 6, "extreme phases");
    check_reencode(zeros, limits, 6, "extreme Doppler");

    /* With the predictor that rnx2srnx chooses, minus half of the phase's
     * change over two seconds, every residual is -2^63 or -2^63 + 1. */
    phase[0] = 0;
    for (ii = 1; ii < 24; ++ii)
    {
        seed = seed * 1103515245u + 12345;
        phase[ii] = phase[ii - 1] - 2 * (int64_t)(seed >> 8 & 0x3FFFFF) - 2;
    }
    for (off = 0; off < 2; ++off)
    {
        for (ii = 0; ii < 24; ++ii)
        {
            int64_t change = ii > 0 && ii < 23 ? phase[ii - 1] - phase[ii + 1] : 200;
            doppler[ii] = INT64_MIN + off + change / 2;
        }
        check_reencode(phase, doppler, 24, off ? "residuals of -2^63 + 1"
            : "residuals of -2^63");
    }
}

/* ---- SSIs predicted from the chunk's own values ---- */

static void test_own_reference(void)
{
    static const char strengths[] =
        "     3.04           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n"
        "G    2 S1C S2W                                              SYS / # / OBS TYPES\n"
        "                                                            END OF HEADER\n";
    const int64_t strength = 12;
    struct bytes file, payload;
    struct rinex_data data;
    size_t offset[2];
    int own, res, start;

    for (own = 0; own < 2; ++own)
    {
        payload.used = file.used = 0;
        put(&payload, "\2\0\0\0\0", 5);
        put_chunk(&file, "SRNX", &payload);
        payload.used = 0;
        put(&payload, strengths, sizeof strengths - 1);
        put_chunk(&file, "RHDR", &payload);
        put_epochs(&file, 1);

        /* S2W has a predicted SSI, from S1C or from itself. */
        offset[0] = put_soc3(&file, "S1C", &strength, NULL, 1);
        payload.used = 0;
        put(&payload, "G01\0S2W\0\0\0", 10);
        put_uleb(&payload, (uint64_t)(1 + own) << 3);
        put(&payload, "\1\x0b", 2);
        put_packed(&payload, &strength, 1);
        offset[1] = put_chunk(&file, "SOC3", &payload);
        put_satellite(&file, 1, offset[0], offset[1]);
        write_file(&file);

        res = srnx_load(spec_path, &data);
        if (own)
            ok(res && strstr(data.error, "its own SSI reference"),
                "a SOC3 chunk cannot be its own SSI reference (%s)",
                res ? data.error : "ok");
        else
            ok(!res && column(&data, 1, &start) && data.ssi[start] == '1',
                "SSI predicted from another signal (%s)", res ? data.error : "ok");
        if (!res)
            free_rinex_data(&data);
    }
}

/* ---- New and old chunks in one file ---- */

static void test_mixed_columns(void)
{
    static const int64_t phase[3] = { 1, 2, 3 };
    struct bytes file, payload = { .used = 0 }, packed = { .used = 0 };
    size_t offset[2], len, ii;
    const char *bytes;
    int found = 0;

    start_file(&file, 2);
    put_epochs(&file, 3);
    offset[0] = put_soc3(&file, "L1C", phase, NULL, 3);
    put(&payload, "G01", 4);
    put(&payload, "D1C", 4);
    put_uleb(&payload, 2);
    put(&payload, "\0", 2);     /* LLIs, SSIs */
    put_uleb(&packed, 0);       /* schema */
    put(&packed, "\xff\x02", 2);
    for (ii = 0; ii < 3; ++ii)
        put_sleb(&packed, (int64_t)ii * 1000 - 700);
    put_uleb(&payload, packed.used);
    put(&payload, packed.data, packed.used);
    offset[1] = put_chunk(&file, "SOCD", &payload);
    put_satellite(&file, 3, offset[0], offset[1]);
    write_file(&file);

    remove(new_path);
    ok(run(RNX2SRNX_PATH " test_srnx_spec.srnx test_srnx_spec_new.srnx") == 0,
        "rnx2srnx upgrades a file with SOC3 before SOCD");
    ok(run(RNXCMP_PATH " test_srnx_spec.srnx test_srnx_spec_new.srnx") == 0,
        "the upgraded file has the same data");
    bytes = contents(new_path, &len);
    for (ii = 0; ii + 4 <= len; ++ii)
        found |= !memcmp(bytes + ii, "SOCD", 4) ? 1
            : !memcmp(bytes + ii, "SOC3", 4) ? 2 : 0;
    ok(found == 2, "the upgraded file has only SOC3");
    remove(spec_path);
    ok(run(RNX2SRNX_PATH " test_srnx_spec_new.srnx test_srnx_spec.srnx"
        " 2>/dev/null") == 2, "the upgraded file is current");
}

/* ---- Unsupported drafts of version 2.0 ---- */

static void test_drafts(void)
{
    struct bytes file, payload;
    size_t len, sdir, satellite;
    int which;

    for (which = 0; which < 3; ++which)
    {
        payload.used = file.used = 0;
        put(&payload, "\2\0\0\0\x80\0", 6); /* two bytes for SDIR's offset */
        put_chunk(&file, "SRNX", &payload);
        payload.used = 0;
        put(&payload, header, sizeof header - 1);
        put_chunk(&file, which == 1 ? "RHDZ" : "RHDR", &payload);
        put_epochs(&file, 1);
        payload.used = 0;
        put(&payload, "G01", 4);
        satellite = put_chunk(&file, "SAT2", &payload);
        payload.used = 0;
        put(&payload, "\0\0G01", 5);
        put_uleb(&payload, satellite);
        sdir = put_chunk(&file, "SDIR", &payload);
        if (which == 2)
            sdir = 0; /* so that readers have to look for satellites */
        file.data[9] = (unsigned char)(sdir & 127) | 128;
        file.data[10] = (unsigned char)(sdir >> 7);
        write_file(&file);

        remove(new_path);
        ok(run(RNX2SRNX_PATH " test_srnx_spec.srnx test_srnx_spec_new.srnx"
            " 2> test_srnx_spec.rnx") == 1
            && strstr(contents(text_path, &len), "unsupported draft"),
            "rnx2srnx does not call a draft with %s current",
            which == 0 ? "SAT2" : which == 1 ? "RHDZ" : "SAT2 but no SDIR");
        ok(run(RNX2SRNX_PATH " - test_srnx_spec_new.srnx"
            " < test_srnx_spec.srnx 2>/dev/null") == 1, "nor from stdin");
        ok(run(SRNX2RNX_PATH " test_srnx_spec.srnx - >/dev/null"
            " 2> test_srnx_spec.rnx") == 1
            && strstr(contents(text_path, &len), "unsupported draft"),
            "srnx2rnx says so too");
    }
}

/* ---- Searching for satellites without SDIR ---- */

/** Checks that a bad digest is an error, and not the end of the list. */
static void test_bad_satellite(void)
{
    const int64_t phase = 5;
    struct bytes file = { .used = 0 }, payload = { .used = 0 };
    struct rinex_data data;
    size_t start, offset, ends[8], ii;
    int res, bad, n_ends = 0;
    struct bytes with;

    /* Copy each chunk of a file without digests, adding CRC32C ones. */
    start_file(&file, 2);
    ends[n_ends++] = 4 + 1 + 5;
    ends[n_ends++] = file.used;
    put_epochs(&file, 1);
    ends[n_ends++] = file.used;
    offset = put_soc3(&file, "L1C", &phase, NULL, 1);
    ends[n_ends++] = file.used;
    put(&payload, "G01", 4);
    put_sleb(&payload, (int64_t)offset - (int64_t)file.used
        - rnx_digest_length(TEST_DIGEST));
    put(&payload, "\0\0\0\0", 4);
    put_chunk(&file, "SATE", &payload);
    ends[n_ends++] = file.used;
    file.data[7] = TEST_DIGEST;

    for (bad = 0; bad < 2; ++bad)
    {
        with.used = 0;
        for (ii = 0, start = 0; ii < (size_t)n_ends; start = ends[ii++])
        {
            unsigned char digest[64];
            int len = rnx_digest(TEST_DIGEST, file.data + start,
                ends[ii] - start, digest);
            put(&with, file.data + start, ends[ii] - start);
            digest[0] ^= bad && ii + 1 == (size_t)n_ends;
            put(&with, digest, (size_t)len);
        }
        write_file(&with);
        res = srnx_load(spec_path, &data);
        ok(bad ? res && strstr(data.error, "digest") != NULL
            : !res && data.sys['G' & 31].sv.end > data.sys['G' & 31].sv.start,
            "%s digest of SATE, without SDIR (%s)", bad ? "bad" : "good",
            res ? data.error : "ok");
        if (!res)
            free_rinex_data(&data);
    }
}

/* ---- Files without an epoch chunk ---- */

static void test_no_epochs(void)
{
    struct bytes file, payload = { .used = 0 };
    struct rinex_stream *stream;
    struct rinex_parser *parser;
    struct rinex_data data;
    const char *err, *text;
    size_t len;
    int major, res;

    /* A writer must call this version 1, but a reader must accept 2. */
    for (major = 1; major <= 2; ++major)
    {
        start_file(&file, major);
        write_file(&file);
        res = srnx_load(spec_path, &data);
        ok(!res && data.epoch_used == 0 && data.event_used == 0
            && data.file_header_len == (int)sizeof header - 1,
            "v%d: load a file with only a header (%s)", major,
            res ? data.error : "ok");
        if (!res)
            free_rinex_data(&data);

        parser = NULL;
        stream = rinex_mmap_stream(spec_path);
        err = stream ? rinex_open(&parser, stream) : "no stream";
        ok(!err && parser->read(parser) == RINEX_EOF,
            "v%d: parse a file with only a header (%s)", major, err ? err : "ok");
        if (!err)
            parser->destroy(parser);
        if (stream)
            stream->destroy(stream);

        ok(run(SRNX2RNX_PATH " test_srnx_spec.srnx test_srnx_spec.rnx") == 0,
            "v%d: srnx2rnx accepts it", major);
        text = contents(text_path, &len);
        ok(!strcmp(text, header), "v%d: srnx2rnx writes the header", major);
        remove(new_path);
        ok(run(RNX2SRNX_PATH " --recompress test_srnx_spec.srnx"
            " test_srnx_spec_new.srnx") == 0
            && run(RNXCMP_PATH " test_srnx_spec.rnx test_srnx_spec_new.srnx") == 0,
            "v%d: rnx2srnx re-encodes it", major);
        ok(run(SRNX_SCAN_PATH " test_srnx_spec.srnx >/dev/null") == 0,
            "v%d: srnx_scan accepts it", major);

        /* Without SOC2 chunks, this is not version 1.1. */
        remove(new_path);
        ok(run(RNX2SRNX_PATH " --recompress --soc2 test_srnx_spec.srnx"
            " test_srnx_spec_new.srnx") == 0, "v%d: re-encode with --soc2", major);
        text = contents(new_path, &len);
        ok(len > 7 && text[5] == 1 && text[6] == 0, "v%d: that is SRNX 1.0", major);
        remove(spec_path);
        ok(run(RNX2SRNX_PATH " --soc2 test_srnx_spec_new.srnx"
            " test_srnx_spec.srnx 2>/dev/null") == 2
            && access(spec_path, F_OK) != 0, "v%d: which is current", major);
    }

    /* Events and satellites have nothing to refer to. */
    put_satellite(&file, 1, 0, 0);
    write_file(&file);
    res = srnx_load(spec_path, &data);
    ok(res && strstr(data.error, "missing epoch chunk"),
        "SATE without an epoch chunk is an error (%s)", data.error);
    if (!res)
        free_rinex_data(&data);
    start_file(&file, 2);
    put(&payload, "\0x", 2);
    put_chunk(&file, "EVTF", &payload);
    write_file(&file);
    ok(run(SRNX2RNX_PATH " test_srnx_spec.srnx test_srnx_spec.rnx"
        " 2>/dev/null") != 0, "so is EVTF");
}

/* ---- SDIR offsets ---- */

/** Loads a file with one epoch and event if \a full is set, or else only a
 * header.  \a epoch_add and \a event_add are added to the offsets in its
 * SDIR chunk. */
static void check_sdir(int full, uint64_t epoch_add, uint64_t event_add,
    const char *want, const char *what)
{
    static const char event[] = "\1>                              4  1\n"
        "TEST                                                        COMMENT\n";
    struct bytes file = { .used = 0 }, payload = { .used = 0 };
    const int64_t phase = 5;
    struct rinex_data data;
    size_t epochs = 0, events = 0, satellite = 0, sdir, offset;
    int res;

    put(&payload, "\2\0\0\0\x80\0", 6); /* two bytes for SDIR's offset */
    put_chunk(&file, "SRNX", &payload);
    payload.used = 0;
    put(&payload, header, sizeof header - 1);
    put_chunk(&file, "RHDR", &payload);
    if (full)
    {
        epochs = file.used;
        put_epochs(&file, 1);
        payload.used = 0;
        put(&payload, event, sizeof event - 1);
        events = put_chunk(&file, "EVTF", &payload);
        offset = put_soc3(&file, "L1C", &phase, NULL, 1);
        satellite = file.used;
        put_satellite(&file, 1, offset, 0);
    }
    payload.used = 0;
    put_uleb(&payload, epochs + epoch_add);
    put_uleb(&payload, events + event_add);
    if (full)
    {
        put(&payload, "G01", 3);
        put_uleb(&payload, satellite);
    }
    sdir = put_chunk(&file, "SDIR", &payload);
    file.data[9] = (unsigned char)(sdir & 127) | 128;
    file.data[10] = (unsigned char)(sdir >> 7);
    write_file(&file);

    res = srnx_load(spec_path, &data);
    ok(want ? res && strstr(data.error, want) != NULL
        : !res && data.epoch_used == full && data.event_used == full,
        "%s, %s (%s)", full ? "file with an event" : "header only", what,
        res ? data.error : "ok");
    if (!res)
        free_rinex_data(&data);
}

static void test_sdir_offsets(void)
{
    int full;

    for (full = 0; full < 2; ++full)
    {
        check_sdir(full, 0, 0, NULL, "right SDIR offsets");
        check_sdir(full, 100000, 0, "epoch chunk", "epoch offset past the end");
        check_sdir(full, 0, 100000, "EVTF chunk", "event offset past the end");
        check_sdir(full, UINT64_C(1) << 63, 0, "epoch chunk", "huge epoch offset");
        check_sdir(full, 0, UINT64_C(1) << 63, "EVTF chunk", "huge event offset");
        check_sdir(full, full ? 1 : 16, 0, "epoch chunk", "epoch offset to another place");
        check_sdir(full, 0, full ? 1 : 16, "EVTF chunk", "event offset to another place");
    }
}

/** Checks a truncated final SDIR entry after a complete one. */
static void test_truncated_sdir_entry(void)
{
    static const struct srnx_satellite_name name = { "G02" };
    static const char entry[] = "G02\x80";
    struct bytes file = { .used = 0 }, payload = { .used = 0 };
    size_t epochs, satellite, sdir, complete, len;

    put(&payload, "\2\0\0\0\x80\0", 6);
    put_chunk(&file, "SRNX", &payload);
    payload.used = 0;
    put(&payload, header, sizeof header - 1);
    put_chunk(&file, "RHDR", &payload);
    epochs = file.used;
    put_epochs(&file, 1);
    satellite = file.used;
    put_satellite(&file, 1, 0, 0);

    sdir = file.used;
    file.data[9] = (unsigned char)(sdir & 127) | 128;
    file.data[10] = (unsigned char)(sdir >> 7);
    payload.used = 0;
    put_uleb(&payload, epochs);
    put_uleb(&payload, 0);
    put(&payload, "G01", 3);
    put_uleb(&payload, satellite);
    complete = payload.used;

    /* End within the name, just after it, or within the offset. */
    for (len = 1; len < sizeof entry; ++len)
    {
        struct rinex_data data;
        struct srnx_reader *reader = NULL;
        struct srnx_obs_reader *obs = NULL;
        int res;

        file.used = sdir;
        payload.used = complete;
        put(&payload, entry, len);
        put_chunk(&file, "SDIR", &payload);
        write_file(&file);

        res = srnx_load(spec_path, &data);
        ok(res == SRNX_CORRUPT && strstr(data.error, "SDIR"),
            "loading rejects a final SDIR entry truncated after byte %zu", len);
        free_rinex_data(&data);

        res = srnx_open(&reader, spec_path, 0);
        if (res)
            BAIL_OUT("cannot open the truncated SDIR fixture (%d)", res);
        res = srnx_open_obs_by_index(reader, name, 0, &obs);
        ok(res == SRNX_CORRUPT,
            "satellite lookup rejects a final SDIR entry truncated after byte %zu", len);
        srnx_free_obs_reader(obs);
        srnx_close(reader);
    }
}

/** Checks the offset of SDIR itself, in files without observations, which
 * have nothing else to show that it is wrong. */
static void test_sdir_itself(void)
{
    static const char *const names[] = { "a JUNK chunk", "past the end",
        "2^63", "zero" };
    struct bytes file, payload;
    struct rinex_data data;
    uint64_t offset;
    size_t junk, ii;
    int epochs, which, res, good;

    for (epochs = 0; epochs < 2; ++epochs)
    {
        for (which = 0; which < 4; ++which)
        {
            good = which == 3;
            payload.used = file.used = 0;
            put(&payload, "\2\0\0\0", 4);
            for (ii = 0; ii < 10; ++ii) /* room for any offset */
                put_byte(&payload, 0);
            put_chunk(&file, "SRNX", &payload);
            payload.used = 0;
            put(&payload, header, sizeof header - 1);
            put_chunk(&file, "RHDR", &payload);
            payload.used = 0;
            put_uleb(&payload, 0);
            if (epochs)
                put_chunk(&file, "EPO2", &payload);
            put_uleb(&payload, 0);
            junk = put_chunk(&file, "JUNK", &payload);
            offset = which == 0 ? junk : which == 1 ? 100000
                : which == 2 ? UINT64_C(1) << 63 : 0;
            for (ii = 0; ii < 10; ++ii)
                file.data[9 + ii] = (unsigned char)(offset >> 7 * ii & 127)
                    | (ii < 9 ? 128 : 0);
            write_file(&file);

            res = srnx_load(spec_path, &data);
            ok(good ? !res : res && strstr(data.error, "SDIR"),
                "SDIR offset of %s, with%s epoch chunk (%s)", names[which],
                epochs ? "" : "out", res ? data.error : "ok");
            if (!res)
                free_rinex_data(&data);
            remove(new_path);
            ok(run(RNX2SRNX_PATH " test_srnx_spec.srnx"
                " test_srnx_spec_new.srnx 2>/dev/null") == (good ? 2 : 1),
                "rnx2srnx %s", good ? "calls it current" : "reports that");
            ok(run(RNX2SRNX_PATH " - test_srnx_spec_new.srnx"
                " < test_srnx_spec.srnx 2>/dev/null") == (good ? 2 : 1),
                "also from stdin");
            ok((run(SRNX2RNX_PATH " test_srnx_spec.srnx - >/dev/null"
                " 2>&1") == 0) == good, "srnx2rnx %s", good ? "accepts it" : "fails");
        }
    }
}

/** Checks that integers which do not fit in 64 bits, or do not end, are
 * errors in each field that describes the file, rather than being taken as
 * zero. */
static void test_bad_integers(void)
{
    /* The last of these is for comparison: the longest encoding of zero. */
    static const struct { const char *bytes, *what; } values[] = {
        { "\x80\x80\x80\x80\x80\x80\x80\x80\x80\x02", "2^64" },
        { "\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80", "an endless integer" },
        { "\x80\x80\x80\x80\x80\x80\x80\x80\x80\x00", "a long zero" }
    };
    static const char *const fields[] = { "minor version", "chunk digest",
        "file digest", "SDIR offset", "epoch offset", "EVTF offset",
        "satellite's offset", "event's epoch index" };
    static const char event[] = ">                              4  1\n"
        "TEST                                                        COMMENT\n";
    struct bytes file, payload;
    struct rinex_data data;
    size_t sdir;
    int field, value, ii, res, good;

    for (field = 0; field < 8; ++field)
    {
        for (value = 0; value < 3; ++value)
        {
            /* A satellite cannot be at offset zero. */
            good = value == 2 && field != 6;
            payload.used = file.used = 0;
            put_uleb(&payload, 2);
            for (ii = 0; ii < 3; ++ii)
            {
                if (field == ii)
                    put(&payload, values[value].bytes, 10);
                else
                    put_uleb(&payload, 0);
            }
            sdir = 4 + 1 + payload.used; /* where to put its offset */
            if (field == 3)
                put(&payload, values[value].bytes, 10);
            else
                put(&payload, "\x80\0", 2);
            put_chunk(&file, "SRNX", &payload);
            payload.used = 0;
            put(&payload, header, sizeof header - 1);
            put_chunk(&file, "RHDR", &payload);
            if (field == 7)
            {
                /* Without SDIR, readers look for these. */
                put_epochs(&file, 1);
                payload.used = 0;
                put(&payload, values[value].bytes, 10);
                put(&payload, event, sizeof event - 1);
                put_chunk(&file, "EVTF", &payload);
            }
            else if (field > 3)
            {
                payload.used = 0;
                for (ii = 4; ii < 6; ++ii)
                {
                    if (field == ii)
                        put(&payload, values[value].bytes, 10);
                    else
                        put_uleb(&payload, 0);
                }
                if (field == 6)
                {
                    put(&payload, "G01", 3);
                    put(&payload, values[value].bytes, 10);
                }
                file.data[sdir] = (unsigned char)(file.used & 127) | 128;
                file.data[sdir + 1] = (unsigned char)(file.used >> 7);
                put_chunk(&file, "SDIR", &payload);
            }
            write_file(&file);

            res = srnx_load(spec_path, &data);
            ok(good ? !res : res, "%s of %s (%s)", fields[field],
                values[value].what, res ? data.error : "ok");
            if (!res)
                free_rinex_data(&data);
            remove(new_path);
            res = run(RNX2SRNX_PATH " test_srnx_spec.srnx"
                " test_srnx_spec_new.srnx 2>/dev/null");
            ok(res == (good ? 2 : 1), "rnx2srnx %s (%d)",
                good ? "calls it current" : "fails", res);
        }
    }
}

/** Checks that every reader accepts or rejects the file at spec_path.
 * \param[in] want Part of the error message, or NULL if the file is valid. */
static void check_readers(const char *want, const char *what)
{
    struct rinex_data data;
    int res;

    res = srnx_load(spec_path, &data);
    ok(want ? res && strstr(data.error, want) : !res,
        "%s: srnx_load %s it (%s)", what, want ? "rejects" : "accepts",
        res ? data.error : "ok");
    if (!res)
        free_rinex_data(&data);
    remove(new_path);
    res = run(RNX2SRNX_PATH " test_srnx_spec.srnx test_srnx_spec_new.srnx"
        " 2>/dev/null");
    ok(res == (want ? 1 : 2), "%s: rnx2srnx %s (%d)", what,
        want ? "fails" : "calls it current", res);
    /* This reads one epoch at a time. */
    res = run(RNX2SRNX_PATH " --recompress - test_srnx_spec_new.srnx"
        " < test_srnx_spec.srnx 2>/dev/null");
    ok(res == (want ? 1 : 0), "%s: re-encoding from stdin %s (%d)", what,
        want ? "fails" : "works", res);
    res = run(SRNX2RNX_PATH " test_srnx_spec.srnx test_srnx_spec.rnx"
        " 2>/dev/null");
    ok((res != 0) == (want != NULL), "%s: srnx2rnx %s (%d)", what,
        want ? "fails" : "works", res);
}

/** Checks places in the epoch chunk that other chunks refer to. */
static void test_epoch_indexes(void)
{
    static const char event[] = ">                              4  1\n"
        "TEST                                                        COMMENT\n";
    static const uint64_t indexes[] = { 0, 1, 2, UINT64_C(1) << 31,
        UINT64_C(1) << 32, (UINT64_C(1) << 32) + 1, UINT64_MAX };
    const int64_t phase = 5;
    struct bytes file, payload;
    size_t ii, len, offset;
    char what[64];

    for (ii = 0; ii < sizeof indexes / sizeof indexes[0]; ++ii)
    {
        start_file(&file, 2);
        put_epochs(&file, 1);
        payload.used = 0;
        put_uleb(&payload, indexes[ii]);
        put(&payload, event, sizeof event - 1);
        put_chunk(&file, "EVTF", &payload);
        write_file(&file);
        snprintf(what, sizeof what, "event at %" PRIu64 " of 1 epoch", indexes[ii]);
        check_readers(indexes[ii] > 1 ? "EVTF epoch index" : NULL, what);
        if (indexes[ii] <= 1)
        {
            const char *text = contents(text_path, &len);
            const char *comment = strstr(text, "TEST ");
            const char *epoch = strstr(text, "> 2024");
            ok(comment && epoch && (comment < epoch) == (indexes[ii] == 0),
                "%s: it is %s the epoch", what, indexes[ii] ? "after" : "before");
        }
    }

    /* One epoch of presence after ii epochs of absence. */
    for (ii = 0; ii < 3; ++ii)
    {
        start_file(&file, 2);
        put_epochs(&file, 2);
        offset = put_soc3(&file, "L1C", &phase, NULL, 1);
        payload.used = 0;
        put(&payload, "G01", 4);
        put_sleb(&payload, (int64_t)offset - (int64_t)file.used);
        put_sleb(&payload, 0);
        put_uleb(&payload, 0);
        put_uleb(&payload, ii);
        put_uleb(&payload, 0);
        put_chunk(&file, "SATE", &payload);
        write_file(&file);
        snprintf(what, sizeof what, "satellite at epoch %zu of 2", ii);
        check_readers(ii > 1 ? "epoch presence" : NULL, what);
    }

    /* An epoch chunk that ends too soon. */
    start_file(&file, 2);
    payload.used = 0;
    put_uleb(&payload, 1);
    put_chunk(&file, "EPO2", &payload);
    write_file(&file);
    check_readers("EPO2", "a count without epochs");
}

/** Checks files in which only an observation column is bad. */
static void test_bad_columns(void)
{
    static const char *const what[] = { "good column",
        "unknown predictor kind", "column without values" };
    static const char *const want[] = { NULL, "predictor kind 7", "SOC3" };
    const int64_t phase = 5;
    struct bytes file, payload;
    int which;

    for (which = 0; which < 3; ++which)
    {
        start_file(&file, 2);
        put_epochs(&file, 1);
        payload.used = 0;
        put_soc3_start(&payload, "L1C", 1, NULL, which == 1 ? 7 : 0);
        if (which < 2)
            put_packed(&payload, &phase, 1);
        put_satellite(&file, 1, put_chunk(&file, "SOC3", &payload), 0);
        write_file(&file);
        check_readers(want[which], what[which]);
    }
}

int main(void)
{
    plan(NO_PLAN);

    test_leap_second();
    test_longest_span(0);
    test_longest_span(1);
    test_blank_indicators();
    test_reserved_value();
    test_extreme_values();
    test_own_reference();
    test_mixed_columns();
    test_drafts();
    test_bad_satellite();
    test_no_epochs();
    test_sdir_offsets();
    test_truncated_sdir_entry();
    test_sdir_itself();
    test_bad_integers();
    test_epoch_indexes();
    test_bad_columns();

    remove(spec_path);
    remove(new_path);
    remove(text_path);
    done_testing();
    return exit_status();
}
