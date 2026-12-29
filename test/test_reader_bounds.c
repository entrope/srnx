/** Regression tests for bounded header, stream and EPOC decoding. */
#include "rinex/digest.h"
#include "rinex/rnx_priv.h"
#include "rinex/rinex_load.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <tap.h>

static const char header[] =
    "     3.04           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n"
    "G    1 C1C                                                  SYS / # / OBS TYPES\n"
    "                                                            END OF HEADER\n";

static void test_headers(void)
{
    char *input = malloc(100);
    char *text = calloc(sizeof header + RINEX_EXTRA, 1);
    struct rinex_stream *stream;
    struct rinex_parser *parser = NULL;
    const char *err;
    const char exact[] = "abc";
    memset(input, ' ', 100);
    memcpy(input + 10, "INTERVAL", 8);
    ok(rnx_find_header(input, 100, "INTERVAL", 9) < 0,
        "misplaced label does not extend search beyond input");
    memset(input, ' ', 100);
    memcpy(input + 60, "INTERVAL", 8);
    ok(rnx_find_header(input, 68, "INTERVAL", 9) < 0,
        "label without terminating newline is rejected");
    input[68] = '\n';
    ok(rnx_find_header(input, 69, "INTERVAL", 9) == 0,
        "label at the end of a bounded header is found");
    ok(rnx_memmem(exact, 3, exact, 3) == exact, "whole-buffer substring matches");
    ok(rnx_memmem(exact, 3, "bc", 2) == exact + 1, "substring at last possible position matches");
    ok(rnx_memmem(exact, 3, "cd", 2) == NULL, "partial suffix is not a match");
    ok(rnx_memmem(exact, 1, "abc", 3) == NULL, "needle longer than input is not a match");
    free(input);

    memcpy(text, header, sizeof header);
    stream = rinex_buffer_stream(text, sizeof header - 1);
    err = rinex_open(&parser, stream);
    ok(err == NULL && parser, "v3 observation header may immediately precede END OF HEADER");
    if (parser) parser->destroy(parser);
    stream->destroy(stream);
    parser = NULL;

    /* Require a continuation line, but provide END OF HEADER instead. */
    memcpy(strchr(text, '\n') + 4, " 14", 3);
    stream = rinex_buffer_stream(text, sizeof header - 1);
    err = rinex_open(&parser, stream);
    ok(err != NULL, "missing observation-code continuation is rejected safely");
    if (parser) parser->destroy(parser);
    stream->destroy(stream);
    free(text);
}

/* Lines of exactly 13 codes have no continuation line, wherever they
 * are in the list of constellations.
 */
static void test_full_obs_lines(void)
{
    static const char full_header[] =
        "     3.04           OBSERVATION DATA    M                   RINEX VERSION / TYPE\n"
        "C   13 C2I L2I D2I S2I C6I L6I D6I S6I C7I L7I D7I S7I C5X  SYS / # / OBS TYPES\n"
        "G    2 C1C L1C                                              SYS / # / OBS TYPES\n"
        "E   26 C1X L1X D1X S1X C5X L5X D5X S5X C6X L6X D6X S6X C7X  SYS / # / OBS TYPES\n"
        "       L7X D7X S7X C8X L8X D8X S8X C1C L1C D1C S1C C5Q L5Q  SYS / # / OBS TYPES\n"
        "J    1 C1C                                                  SYS / # / OBS TYPES\n"
        "R   13 C1C L1C D1C S1C C1P L1P D1P S1P C2C L2C D2C S2C C2P  SYS / # / OBS TYPES\n"
        "                                                            END OF HEADER\n"
        "> 2024 03 01 12 00  0.0000000  0  1\n"
        "G01  20000000.000   105000000.000\n";
    static const struct
    {
        char sys;
        int n_obs;
        char last[4];
    } want[] =
    {
        { 'C', 13, "C5X" }, { 'G', 2, "L1C" }, { 'E', 26, "L5Q" },
        { 'J', 1, "C1C" }, { 'R', 13, "C2P" },
    };
    struct rinex_data data = {0};
    const struct rinex_system_data *sys;
    struct rinex_stream *stream;
    const char *err;
    char *text;
    size_t ii;

    text = calloc(sizeof full_header + RINEX_EXTRA, 1);
    if (!text) BAIL_OUT("test allocation failed");
    memcpy(text, full_header, sizeof full_header);
    stream = rinex_buffer_stream(text, sizeof full_header - 1);

    err = rinex_load(stream, &data);
    ok(err == NULL, "header with full lines of codes loads: %s", err ? err : "ok");
    for (ii = 0; !err && ii < sizeof want / sizeof want[0]; ++ii)
    {
        sys = &data.sys[want[ii].sys & 31];
        ok(sys->n_obs == want[ii].n_obs
            && !strcmp(sys->obs[want[ii].n_obs - 1], want[ii].last),
            "%c has %d codes, ending with %s", want[ii].sys, want[ii].n_obs,
            want[ii].last);
    }
    free_rinex_data(&data);
    stream->destroy(stream);
    free(text);
}

static void test_mmap(void)
{
    char path[] = "reader_bounds_XXXXXX";
    char data[1000];
    int fd = mkstemp(path);
    struct rinex_stream *stream;
    memset(data, 'x', sizeof data);
    if (fd < 0 || write(fd, data, sizeof data) != sizeof data)
        BAIL_OUT("cannot create mmap fixture");
    close(fd);
    stream = rinex_mmap_stream(path);
    if (!stream) BAIL_OUT("cannot open mmap fixture");
    ok(stream->advance(stream, 100, 0) == 0 && stream->size == 100,
        "initial partial mapping exposes requested bytes");
    ok(stream->advance(stream, 100, 100) == 0 && stream->size == 100,
        "reusing mapping exposes more real data");
    ok(stream->advance(stream, 1000, 100) == 0 && stream->size == 800,
        "refill clamps size to actual remaining file length");
    ok(stream->advance(stream, 100, 801) == EINVAL && stream->size == 800,
        "step is checked against current position, without changing state");
    ok(stream->advance(stream, 100, 800) == 0 && stream->size == 0,
        "advancing exactly to EOF exposes no padding as data");
    stream->destroy(stream);
    unlink(path);
}

static void put_u64(unsigned char **p, uint64_t value)
{
    do {
        *(*p)++ = (value & 127) | (value > 127 ? 128 : 0);
        value >>= 7;
    } while (value);
}

static void chunk(unsigned char **p, const char *name, const void *data, size_t size)
{
    memcpy(*p, name, 4); *p += 4;
    put_u64(p, size);
    memcpy(*p, data, size); *p += size;
}

static void check_epoc(const unsigned char *payload, size_t size,
    int expected, size_t expected_count, const char *description)
{
    unsigned char file[1024], *p = file;
    static const unsigned char version[] = {1, 0, 0, 0, 0};
    char path[] = "epoc_bounds_XXXXXX";
    int fd = mkstemp(path), result;
    struct srnx_reader *reader = NULL;
    struct rinex_epoch *epochs = malloc(sizeof *epochs);
    size_t count = 123;
    memset(epochs, 0x55, sizeof *epochs);
    chunk(&p, "SRNX", version, sizeof version);
    chunk(&p, "RHDR", header, sizeof header - 1);
    chunk(&p, "EPOC", payload, size);
    if (fd < 0 || write(fd, file, p - file) != p - file)
        BAIL_OUT("cannot write EPOC fixture");
    close(fd);
    result = srnx_open(&reader, path, 0);
    if (result) BAIL_OUT("cannot open EPOC fixture");
    result = srnx_get_epochs(reader, &epochs, &count);
    ok(result == expected && count == expected_count, "%s (result=%d, count=%zu)",
        description, result, count);
    srnx_close(reader);
    if (result == 0 && count)
        ok(epochs[0].clock_offset == 0 && epochs[0].n_sats == 0
            && epochs[0].flag == '0',
            "reused output array has initialized fields and default clock offset");
    free(epochs);
    unlink(path);
}

static void test_epoc(void)
{
    unsigned char payload[128], *p;
    size_t span_size;
    p = payload;
    put_u64(&p, 1); /* one epoch */
    put_u64(&p, 0); /* interval */
    put_u64(&p, 0); /* span count minus one */
    put_u64(&p, 20200101);
    put_u64(&p, 0); /* midnight */
    span_size = p - payload;
    check_epoc(payload, span_size, 0, 1, "valid epoch with omitted clock offsets");
    put_u64(&p, 0); /* clock offset */
    put_u64(&p, 1); /* invalid run of two offsets */
    check_epoc(payload, p - payload, SRNX_CORRUPT, 0, "oversized clock run rejected");
    p = payload + span_size + 1;
    put_u64(&p, UINT64_MAX);
    check_epoc(payload, p - payload, SRNX_CORRUPT, 0, "clock count cannot wrap to zero");
    check_epoc(payload, span_size + 1, SRNX_CORRUPT, 0, "missing clock count rejected");
    check_epoc(payload, span_size - 1, SRNX_CORRUPT, 0, "truncated timestamp rejected");
    payload[0] = 2;
    check_epoc(payload, span_size, SRNX_CORRUPT, 0, "missing epoch span rejected");
    payload[0] = 1;
    payload[2] = 1;
    check_epoc(payload, span_size, SRNX_CORRUPT, 0, "oversized timestamp run rejected");
    p = payload;
    put_u64(&p, UINT64_MAX);
    check_epoc(payload, p - payload, SRNX_CORRUPT, 0, "epoch allocation cannot overflow");
    memset(payload, 0x80, 11);
    check_epoc(payload, 11, SRNX_CORRUPT, 0, "overlong integer rejected without oversized shift");
    payload[0] = 0;
    check_epoc(payload, 1, 0, 0, "empty EPOC releases reused output array");
    srnx_close(NULL);
}

/** Opens the \a size bytes at \a file, then loads all of its columns.
 * Returns the first error. */
static int load_file(const unsigned char *file, size_t size)
{
    static const struct srnx_satellite_name name = {"G01"};
    char *copy = calloc(size + RINEX_EXTRA, 1);
    struct srnx_reader *reader = srnx_reset(&(struct srnx_reader *){NULL});
    struct srnx_satellite_name *names = NULL;
    struct srnx_obs_reader *obs = NULL;
    struct rinex_range *runs = NULL;
    uint64_t n_names = 0;
    int res, n_runs = 0, alloc = 0, n_obs = 0;

    if (!copy || !reader) BAIL_OUT("test allocation failed");
    memcpy(copy, file, size);
    res = srnx_open_buffer(reader, copy, size, 0);
    if (!res)
        res = srnx_get_satellites(reader, &names, &n_names);
    if (!res)
        res = srnx_get_presence_runs(reader, name, 1, &runs, &n_runs, &alloc, &n_obs);
    if (!res)
        res = srnx_open_obs_by_index(reader, name, 0, &obs);
    srnx_free_obs_reader(obs);
    free(runs);
    free(names);
    srnx_close(reader);
    free(copy);
    return res;
}

/** Checks a file whose SDIR or SATE chunk has the given offsets, relative to
 * the right ones, and whose SATE chunk has \a runs. */
static void check_offsets(uint64_t sdir_add, uint64_t sate_add, int64_t obs_add,
    const void *runs, size_t runs_size, int expected, const char *description)
{
    /* One value: no LLIs, SSIs, scale or deltas, then a SLEB128 block. */
    static const unsigned char socd[] = "G01\0C1C\0\0\0\0\4\0\xFF\0\2";
    unsigned char file[1024], buf[64], *p = file, *q = buf;
    uint64_t epoc, obs, sate, sdir, rel;
    int res;

    /* The SDIR offset takes ten bytes, whatever it is. */
    chunk(&p, "SRNX", "\1\0\0\0\x80\x80\x80\x80\x80\x80\x80\x80\x80\0", 14);
    chunk(&p, "RHDR", header, sizeof header - 1);
    epoc = (uint64_t)(p - file);
    put_u64(&q, 1); /* one epoch */
    put_u64(&q, 0); /* interval */
    put_u64(&q, 0); /* span count minus one */
    put_u64(&q, 20200101);
    put_u64(&q, 0); /* midnight */
    chunk(&p, "EPOC", buf, (size_t)(q - buf));
    q = buf;
    obs = (uint64_t)(p - file);
    chunk(&p, "SOCD", socd, sizeof socd - 1);
    sate = (uint64_t)(p - file);
    memcpy(q, "G01", 4); q += 4;
    rel = obs - sate + (uint64_t)obs_add;
    put_u64(&q, rel << 1 ^ (0 - (rel >> 63)));
    memcpy(q, runs, runs_size); q += runs_size;
    chunk(&p, "SATE", buf, (size_t)(q - buf));
    sdir = (uint64_t)(p - file) + sdir_add;
    q = buf;
    put_u64(&q, epoc);
    put_u64(&q, 0);
    memcpy(q, "G01", 3); q += 3;
    put_u64(&q, sate + sate_add);
    chunk(&p, "SDIR", buf, (size_t)(q - buf));
    for (res = 0; res < 10; ++res)
        file[9 + res] = (unsigned char)((sdir >> 7 * res & 127) | (res < 9 ? 128 : 0));

    res = load_file(file, (size_t)(p - file));
    ok(res == expected, "%s (result=%d)", description, res);
}

static void test_offsets(void)
{
    static const unsigned char one[] = {0, 0, 0}, many[] = {100, 0, 0};
    static const unsigned char endless[] = {0, 0, 0x80};

    check_offsets(0, 0, 0, one, 3, 0, "file with right offsets loads");
    check_offsets(1, 0, 0, one, 3, SRNX_CORRUPT, "SDIR offset to another place");
    check_offsets(0, 1, 0, one, 3, SRNX_CORRUPT, "SATE offset to another place");
    check_offsets(0, 1 << 20, 0, one, 3, SRNX_CORRUPT, "SATE offset past the end");
    check_offsets(0, (uint64_t)1 << 63, 0, one, 3, SRNX_CORRUPT, "huge SATE offset");
    check_offsets(0, 0, 1 << 30, one, 3, SRNX_CORRUPT, "SOCD offset past the end");
    check_offsets(0, 0, -(1 << 30), one, 3, SRNX_CORRUPT, "SOCD offset before the start");
    check_offsets(0, 0, INT64_MAX, one, 3, SRNX_CORRUPT, "huge SOCD offset");
    check_offsets(0, 0, INT64_MIN, one, 3, SRNX_CORRUPT, "huge negative SOCD offset");
    check_offsets(0, 0, 0, many, 3, SRNX_CORRUPT, "missing runs of epochs");
    check_offsets(0, 0, 0, endless, 3, SRNX_CORRUPT, "run that does not end in SATE");
    check_offsets(0, 0, 0, one, 0, SRNX_CORRUPT, "SATE without epoch presence");
}

/** Chunk lengths near 2^64 must not wrap around to before the chunk. */
static void test_huge_lengths(void)
{
    static const char *const names[] = { "SRNX", "RHDR", "SATE" };
    unsigned char file[1024], *p;
    int ii;

    for (ii = 0; ii < 3; ++ii)
    {
        p = file;
        if (ii > 0)
            chunk(&p, "SRNX", "\1\0\0\0\0", 5);
        if (ii > 1)
            chunk(&p, "RHDR", header, sizeof header - 1);
        memcpy(p, names[ii], 4); p += 4;
        put_u64(&p, (uint64_t)-14);
        memcpy(p, "\1\0\0\0\0\0\0\0", 8); p += 8;
        ok(load_file(file, (size_t)(p - file)) == SRNX_CORRUPT,
            "huge length of %s chunk is rejected", names[ii]);
    }
}

/** A file may end with its RHDR chunk, whatever digests it has. */
static void test_header_only(void)
{
    static const int digests[][2] = { {0, 0}, {2, 0}, {0, 5}, {2, 5} };
    size_t ii;

    for (ii = 0; ii < sizeof digests / sizeof digests[0]; ++ii)
    {
        unsigned char file[1024], *p = file, *start;
        char version[5] = {1, 0, (char)digests[ii][0], (char)digests[ii][1], 0};
        char *copy = calloc(sizeof file + RINEX_EXTRA, 1);
        struct srnx_reader *reader = srnx_reset(&(struct srnx_reader *){NULL});
        struct rinex_epoch *epochs = NULL;
        size_t count = 1;
        int res;

        if (!copy || !reader) BAIL_OUT("test allocation failed");
        chunk(&p, "SRNX", version, sizeof version);
        if (digests[ii][0])
            p += rnx_digest(digests[ii][0], file, (size_t)(p - file), p);
        start = p;
        chunk(&p, "RHDR", header, sizeof header - 1);
        if (digests[ii][0])
            p += rnx_digest(digests[ii][0], start, (size_t)(p - start), p);
        if (digests[ii][1])
            p += rnx_digest(digests[ii][1], file, (size_t)(p - file), p);
        memcpy(copy, file, (size_t)(p - file));
        res = srnx_open_buffer(reader, copy, (size_t)(p - file), 0);
        if (!res)
            res = srnx_get_epochs(reader, &epochs, &count);
        ok(!res && count == 0, "file with only a header, and digests %d and %d,"
            " has no epochs (result=%d)", digests[ii][0], digests[ii][1], res);
        free(epochs);
        srnx_close(reader);
        free(copy);
    }
}

int main(void)
{
    test_headers();
    test_full_obs_lines();
    test_mmap();
    test_epoc();
    test_offsets();
    test_huge_lengths();
    test_header_only();
    done_testing();
    return exit_status();
}
