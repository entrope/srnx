/** Special events and cycle slip records survive EVTF without entering the
 * observation columns, which hold the epochs after a restart (flag 1). */
#include "rinex/rinex.h"
#include "rinex/rinex_load.h"
#include "rinex/srnx.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <tap.h>
#include <unistd.h>
#include "bin/at012000_20d.h"
#include "bin/abmf00glp_crx.h"

/* RINEX files and their RNX2CRX 4.2.0 output: cycle slip records, which
 * CRINEX stores as RINEX text, and changes of observation types (the RINEX
 * 2 file goes from 7 types to 3 and back, the RINEX 3 file drops and
 * reorders codes).  CRX2RNX turns each CRINEX file back into its RINEX
 * file (up to the leading zero of the clock offsets). */
static const char f6_v2_rnx[] =
    "     2.11           OBSERVATION DATA    G (GPS)             RINEX VERSION / TYPE\n"
    "     2    C1    L1                                          # / TYPES OF OBSERV\n"
    "                                                            END OF HEADER\n"
    " 24 10  1  0  0  0.0000000  0  2G01G02\n"
    "  20001000.000 6 100005000.000 6\n"
    "  20002000.000 6 100010000.000 6\n"
    " 24 10  1  0  0  2.0000000  6  1G01\n"
    "                         1.000 1\n"
    " 24 10  1  0  0  2.0000000  0  2G01G02\n"
    "  20001002.000 6 100005010.000 6\n"
    "  20002002.000 6 100010010.000 6\n"
    ;

static const char f6_v2_crx[] =
    "1.0                 COMPACT RINEX FORMAT                    CRINEX VERS   / TYPE\n"
    "RNX2CRX ver.4.2.0                       01-Jan-26 00:00     CRINEX PROG / DATE\n"
    "     2.11           OBSERVATION DATA    G (GPS)             RINEX VERSION / TYPE\n"
    "     2    C1    L1                                          # / TYPES OF OBSERV\n"
    "                                                            END OF HEADER\n"
    "&24 10  1  0  0  0.0000000  0  2G01G02\n"
    "\n"
    "3&20001000000 3&100005000000  6 6\n"
    "3&20002000000 3&100010000000  6 6\n"
    "&24 10  1  0  0  2.0000000  6  1G01\n"
    "                         1.000 1\n"
    "&24 10  1  0  0  2.0000000  0  2G01G02\n"
    "\n"
    "3&20001002000 3&100005010000  6 6\n"
    "3&20002002000 3&100010010000  6 6\n"
    ;

static const char f6_v3_rnx[] =
    "     3.04           OBSERVATION DATA    M                   RINEX VERSION / TYPE\n"
    "G    3 C1C L1C S1C                                          SYS / # / OBS TYPES\n"
    "R    2 C1C L1C                                              SYS / # / OBS TYPES\n"
    "                                                            END OF HEADER\n"
    "> 2024 10 01 00 00  0.0000000  0  3       0.000000123456\n"
    "G01  20001000.000 6 100005000.000 6        45.000\n"
    "G02  20002000.000 6 100010000.000 6        44.000\n"
    "R03  21000000.000 5 112000000.000 5\n"
    "> 2024 10 01 00 00  5.0000000  6  1\n"
    "G01  20001005.00016 990005025.00016\n"
    "> 2024 10 01 00 00  6.0000000  0  2       0.000000124056\n"
    "G01  20001006.000 6 990005030.000 6        45.000\n"
    "G02  20002006.000 6 100010030.000 6\n"
    ;

static const char f6_v3_crx[] =
    "3.0                 COMPACT RINEX FORMAT                    CRINEX VERS   / TYPE\n"
    "RNX2CRX ver.4.2.0                       01-Jan-26 00:00     CRINEX PROG / DATE\n"
    "     3.04           OBSERVATION DATA    M                   RINEX VERSION / TYPE\n"
    "G    3 C1C L1C S1C                                          SYS / # / OBS TYPES\n"
    "R    2 C1C L1C                                              SYS / # / OBS TYPES\n"
    "                                                            END OF HEADER\n"
    "> 2024 10 01 00 00  0.0000000  0  3      G01G02R03\n"
    "3&123456\n"
    "3&20001000000 3&100005000000 3&45000 &6&6&&\n"
    "3&20002000000 3&100010000000 3&44000 &6&6&&\n"
    "3&21000000000 3&112000000000 &5&5\n"
    "> 2024 10 01 00 00  5.0000000  6  1\n"
    "G01  20001005.00016 990005025.00016\n"
    "> 2024 10 01 00 00  6.0000000  0  2      G01G02\n"
    "3&124056\n"
    "3&20001006000 3&990005030000 3&45000 &6&6&&\n"
    "3&20002006000 3&100010030000  &6&6&&\n"
    ;

static const char tc_v2_rnx[] =
    "     2.11           OBSERVATION DATA    G (GPS)             RINEX VERSION / TYPE\n"
    "     7    C1    L1    L2    P2    D1    S1    S2            # / TYPES OF OBSERV\n"
    "                                                            END OF HEADER\n"
    " 24 10  1  0  0  0.0000000  0  1G01\n"
    "  20001000.000 6 100005000.000 6  80000000.000 5  20001000.037 5     -1234.565\n"
    "        45.250          39.002\n"
    " 24 10  1  0  0 30.0000000  4  1\n"
    "     3    S1    C1    L2                                    # / TYPES OF OBSERV\n"
    " 24 10  1  0  1  0.0000000  0  1G01\n"
    "        46.000    20001004.000 7  80000100.000 7\n"
    " 24 10  1  0  1 15.0000000  6  1G01\n"
    "                  20001005.000 1\n"
    " 24 10  1  0  1 30.0000000  4  1\n"
    "     7    C1    L1    L2    P2    D1    S1    S2            # / TYPES OF OBSERV\n"
    " 24 10  1  0  2  0.0000000  0  1G01\n"
    "  20001008.000 6 100005040.000 6  80000200.000 5  20001008.037 5     -1234.565\n"
    "        45.750          39.502\n"
    ;

static const char tc_v2_crx[] =
    "1.0                 COMPACT RINEX FORMAT                    CRINEX VERS   / TYPE\n"
    "RNX2CRX ver.4.2.0                       01-Jan-26 00:00     CRINEX PROG / DATE\n"
    "     2.11           OBSERVATION DATA    G (GPS)             RINEX VERSION / TYPE\n"
    "     7    C1    L1    L2    P2    D1    S1    S2            # / TYPES OF OBSERV\n"
    "                                                            END OF HEADER\n"
    "&24 10  1  0  0  0.0000000  0  1G01\n"
    "\n"
    "3&20001000000 3&100005000000 3&80000000000 3&20001000037 3&-1234565 3&45250 3&39002  6 6 5 5\n"
    "&24 10  1  0  0 30.0000000  4  1\n"
    "     3    S1    C1    L2                                    # / TYPES OF OBSERV\n"
    "&24 10  1  0  1  0.0000000  0  1G01\n"
    "\n"
    "3&46000 3&20001004000 3&80000100000    7 7\n"
    "&24 10  1  0  1 15.0000000  6  1G01\n"
    "                  20001005.000 1\n"
    "&24 10  1  0  1 30.0000000  4  1\n"
    "     7    C1    L1    L2    P2    D1    S1    S2            # / TYPES OF OBSERV\n"
    "&24 10  1  0  2  0.0000000  0  1G01\n"
    "\n"
    "3&20001008000 3&100005040000 3&80000200000 3&20001008037 3&-1234565 3&45750 3&39502  6 6 5 5\n"
    ;

static const char tc_v3_rnx[] =
    "     3.04           OBSERVATION DATA    M                   RINEX VERSION / TYPE\n"
    "G    4 C1C L1C S1C D1C                                      SYS / # / OBS TYPES\n"
    "R    2 C1C L1C                                              SYS / # / OBS TYPES\n"
    "                                                            END OF HEADER\n"
    "> 2024 10 01 00 00  0.0000000  0  2\n"
    "G01  20001000.000 6 100005000.000 6        45.000          -1.250\n"
    "R03  21000000.000 5 112000000.000 5\n"
    "> 2024 10 01 00 00  1.0000000  4  1\n"
    "G    2 S1C C1C                                              SYS / # / OBS TYPES\n"
    "> 2024 10 01 00 00  2.0000000  0  2\n"
    "G01        46.000    20001002.000 7\n"
    "R03  21000002.000 5 112000010.000 5\n"
    "> 2024 10 01 00 00  4.0000000  0  1\n"
    "G01        47.000    20001004.000 7\n"
    ;

static const char tc_v3_crx[] =
    "3.0                 COMPACT RINEX FORMAT                    CRINEX VERS   / TYPE\n"
    "RNX2CRX ver.4.2.0                       01-Jan-26 00:00     CRINEX PROG / DATE\n"
    "     3.04           OBSERVATION DATA    M                   RINEX VERSION / TYPE\n"
    "G    4 C1C L1C S1C D1C                                      SYS / # / OBS TYPES\n"
    "R    2 C1C L1C                                              SYS / # / OBS TYPES\n"
    "                                                            END OF HEADER\n"
    "> 2024 10 01 00 00  0.0000000  0  2      G01R03\n"
    "\n"
    "3&20001000000 3&100005000000 3&45000 3&-1250 &6&6&&&&\n"
    "3&21000000000 3&112000000000 &5&5\n"
    "> 2024 10 01 00 00  1.0000000  4  1\n"
    "G    2 S1C C1C                                              SYS / # / OBS TYPES\n"
    "> 2024 10 01 00 00  2.0000000  0  2      G01R03\n"
    "\n"
    "3&46000 3&20001002000 &&&7\n"
    "3&21000002000 3&112000010000 &5&5\n"
    "                    4             1         &&&\n"
    "\n"
    "1000 2000\n"
    ;

static void compare(const char *input, const char *output)
{
    struct rinex_stream *a = rinex_mmap_stream(input), *b = rinex_mmap_stream(output);
    struct rinex_parser *pa = NULL, *pb = NULL;
    int ra, rb, ii, jj, count = 0;
    if (!a || !b || rinex_open(&pa, a) || rinex_open(&pb, b))
        BAIL_OUT("cannot open comparison inputs");
    while ((ra = pa->read(pa)) > 0)
    {
        int equal;
        rb = pb->read(pb);
        equal = rb == ra && pa->epoch.flag == pb->epoch.flag
            && pa->epoch.yyyy_mm_dd == pb->epoch.yyyy_mm_dd
            && pa->epoch.hh_mm == pb->epoch.hh_mm
            && pa->epoch.sec_e7 == pb->epoch.sec_e7
            && pa->epoch.clock_offset == pb->epoch.clock_offset
            && pa->epoch.n_sats == pb->epoch.n_sats;
        ok(equal, "%s record %d: epoch metadata matches", output, count++);
        if (!equal)
        {
            diag("read %d/%d flag %c/%c date %d/%d time %d/%d sec %d/%d sats %d/%d clock %lld/%lld error %s",
                ra, rb, pa->epoch.flag, pb->epoch.flag, pa->epoch.yyyy_mm_dd, pb->epoch.yyyy_mm_dd,
                pa->epoch.hh_mm, pb->epoch.hh_mm, pa->epoch.sec_e7, pb->epoch.sec_e7,
                pa->epoch.n_sats, pb->epoch.n_sats, (long long)pa->epoch.clock_offset,
                (long long)pb->epoch.clock_offset, pb->errmsg);
            break;
        }
        if (pa->epoch.flag >= '2' && pa->epoch.flag <= '5')
        {
            ok(pa->buffer_len == pb->buffer_len
                && !memcmp(pa->buffer, pb->buffer, pa->buffer_len), "special event text matches");
            continue;
        }
        for (ii = 0; ii < pa->epoch.n_sats; ++ii)
        {
            int match = -1, n_obs = pa->n_obs[pa->sats[ii].system & 31];
            if (!n_obs) n_obs = pa->n_obs[0];
            for (jj = 0; jj < pb->epoch.n_sats; ++jj)
                if (pa->sats[ii].system == pb->sats[jj].system
                    && pa->sats[ii].number == pb->sats[jj].number) match = jj;
            if (match < 0) { equal = 0; break; }
            for (jj = 0; jj < n_obs; ++jj)
            {
                int x = pa->sats[ii].obs_0 + jj, y = pb->sats[match].obs_0 + jj;
                /* Columns omit missing fields; EVTF keeps their indicators. */
                if (pa->epoch.flag != '6'
                    && (pa->obs[x] == 0 || pa->obs[x] == INT64_MIN)
                    && pa->lli[x] == ' '
                    && (pb->obs[y] == 0 || pb->obs[y] == INT64_MIN)
                    && pb->lli[y] == ' ') continue;
                if (pa->obs[x] != pb->obs[y] || pa->lli[x] != pb->lli[y]
                    || pa->ssi[x] != pb->ssi[y]) equal = 0;
            }
        }
        ok(equal, "%s: satellite values and indicators match", output);
    }
    ok(ra == RINEX_EOF && pb->read(pb) == RINEX_EOF, "both inputs end at the same record");
    pa->destroy(pa); pb->destroy(pb); a->destroy(a); b->destroy(b);
}

/** Reads up to \a size - 1 bytes of \a name, and adds a NUL. */
static size_t read_bytes(const char *name, unsigned char *bytes, size_t size)
{
    FILE *file = fopen(name, "rb");
    size_t len = file ? fread(bytes, 1, size - 1, file) : 0;

    if (file)
        fclose(file);
    bytes[len] = '\0';
    return len;
}

/** Whether a command's output contains \a want. */
static int output_has(const char *cmd, const char *want)
{
    unsigned char bytes[8192];
    char full[2100];

    snprintf(full, sizeof full, "%s >evtf_output.txt 2>&1", cmd);
    if (system(full) < 0)
        BAIL_OUT("cannot run %s", cmd);
    read_bytes("evtf_output.txt", bytes, sizeof bytes);
    remove("evtf_output.txt");
    return strstr((char *)bytes, want) != NULL;
}

/* Extra rnx2srnx options (such as --socd), from the command line. */
static const char *g_convert_args = "";

/* Options to make files like those of older versions. */
static const char *g_old_args = "--soc2";

static void roundtrip(const char *input, int expected_epochs, int expected_events)
{
    const char *srnx = "evtf_test.srnx", *rnx = "evtf_test_out.rnx";
    struct rinex_data data;
    char cmd[2048];
    int result;
    remove(srnx);
    snprintf(cmd, sizeof cmd, "\"%s\" %s %s %s", RNX2SRNX_PATH, g_convert_args,
        input, srnx);
    result = system(cmd);
    ok(result == 0, "convert %s to SRNX", input);
    if (result) BAIL_OUT("conversion failed");
    result = srnx_load(srnx, &data);
    ok(result == 0, "load SRNX columns and events");
    if (result) BAIL_OUT("SRNX load failed");
    ok(data.epoch_used == expected_epochs && data.event_used == expected_events,
        "flag-0 and flag-1 epochs are rows (%d); EVTF holds %d records",
        data.epoch_used, data.event_used);
    free_rinex_data(&data);
    compare(input, srnx);
    snprintf(cmd, sizeof cmd, "\"%s\" %s %s", SRNX2RNX_PATH, srnx, rnx);
    if (system(cmd)) BAIL_OUT("text export failed");
    compare(input, rnx);
    /* Loading through the streaming SRNX parser must preserve the same partition. */
    {
        struct rinex_stream *stream = rinex_mmap_stream(srnx);
        const char *err = rinex_load(stream, &data);
        ok(!err && data.epoch_used == expected_epochs && data.event_used == expected_events,
            "streaming SRNX whole-file load preserves EVTF partition");
        if (!err) free_rinex_data(&data);
        stream->destroy(stream);
    }
    snprintf(cmd, sizeof cmd, "\"%s\" --tuple=8 %s >evtf_search.out",
        RNX2SRNX_SEARCH_PATH, input);
    ok(system(cmd) == 0, "search accepts exceptional epochs");
    if (expected_epochs == 0)
    {
        remove(srnx);
        snprintf(cmd, sizeof cmd, "\"%s\" %s - %s <%s", RNX2SRNX_PATH,
            g_convert_args, srnx, input);
        ok(system(cmd) == 0, "event-only input also converts through stdin");
        snprintf(cmd, sizeof cmd, "\"%s\" %s", SRNX_SCAN_PATH, srnx);
        ok(output_has(cmd, "Epochs: 0\n"), "srnx_scan reports no epochs");
    }
    remove(srnx); remove(rnx); remove("evtf_search.out");
}

static void write_text(int version, int only_events)
{
    const int mixed[] = {1, 6, 0, 4, 6, 1, 0, 6};
    FILE *file = fopen("evtf_test.rnx", "w");
    int rec, sat, obs, flags = only_events ? 2 : 8;
    if (!file) BAIL_OUT("cannot write fixture");
    fprintf(file, "%9.2f           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n",
        version == 2 ? 2.11 : version == 3 ? 3.04 : 4.00);
    fprintf(file, "%-60s%s\n", version == 2 ? "     6    C1    L1    D1    S1    C2    L2"
        : "G    6 C1C L1C D1C S1C C2W L2W",
        version == 2 ? "# / TYPES OF OBSERV" : "SYS / # / OBS TYPES");
    fprintf(file, "%-60sEND OF HEADER\n", "");
    for (rec = 0; rec < flags; ++rec)
    {
        int flag = only_events ? 6 : mixed[rec], n_sats = flag == 4 ? 1 : 13;
        if (version == 2)
        {
            fprintf(file, " 20  7 18  0  0  %1d.0000000  %d%3d", rec / 4, flag, n_sats);
            if (flag == 4) fputc('\n', file);
            else
            {
                for (sat = 1; sat <= 12; ++sat) fprintf(file, "G%02d", sat);
                fprintf(file, "-0.000123456\n%32sG13\n", "");
            }
        }
        else
        {
            fprintf(file, "> 2020 07 18 00 00  %1d.0000000  %d%3d", rec / 4, flag, n_sats);
            if (flag != 4) fprintf(file, "      -0.123456789012");
            fputc('\n', file);
        }
        if (flag == 4)
        {
            fprintf(file, "%-60sCOMMENT\n", "event between exceptional epochs");
            continue;
        }
        for (sat = 1; sat <= n_sats; ++sat)
        {
            if (version != 2) fprintf(file, "G%02d", sat);
            for (obs = 0; obs < 6; ++obs)
            {
                if (obs == 4) fprintf(file, "%14s", "");
                else fprintf(file, "%14.3f", flag == 6 ? -3.125 : 28000000.125 + sat + obs);
                fprintf(file, "%c%c", flag == 6 || obs == 4 ? ' ' : '1', flag == 6 ? ' ' : '5');
                if (version == 2 && obs == 4) fputc('\n', file);
            }
            fputc('\n', file);
        }
    }
    fclose(file);
}

static void test_crx(unsigned char *bytes, size_t length, int version)
{
    char *copy = calloc(length + 1, 1), *body;
    FILE *file;
    memcpy(copy, bytes, length);
    body = strstr(copy, "END OF HEADER");
    if (!body) BAIL_OUT("missing sample header");
    body = strchr(body, '\n') + 1;
    if (version == 3)
    {
        /* The tracked sample ends with the next epoch header, without its data. */
        char *last = copy + length - 1;
        while (last > body && last[-1] != '\n') --last;
        length = last - copy;
        copy[length] = '\0';
    }
    /* Make the first epoch flag 1, keeping all delta headers unchanged so
     * the altered flag persists.  (CRX2RNX reads an initialization line
     * with flag 6 as an uncompressed record; see test_crx_text().) */
    body[version == 2 ? 28 : 31] = '1';
    file = fopen("evtf_test.crx", "w");
    if (!file) BAIL_OUT("cannot write CRINEX fixture");
    fwrite(copy, 1, length, file);
    fclose(file);
    roundtrip("evtf_test.crx", version == 2 ? 3 : 4, 0);
    free(copy);
    remove("evtf_test.crx");
}

static void write_file(const char *name, const char *text)
{
    FILE *file = fopen(name, "w");
    if (!file || fputs(text, file) == EOF || fclose(file))
        BAIL_OUT("cannot write %s", name);
}

/** The CRINEX file \a crx_text reads the same as its RINEX file
 * \a rnx_text, and both survive conversion to SRNX and back. */
static void test_crx_text(const char *rnx_text, const char *crx_text,
    int expected_epochs, int expected_events)
{
    write_file("evtf_test.rnx", rnx_text);
    write_file("evtf_test.crx", crx_text);
    compare("evtf_test.crx", "evtf_test.rnx");
    roundtrip("evtf_test.rnx", expected_epochs, expected_events);
    roundtrip("evtf_test.crx", expected_epochs, expected_events);
    remove("evtf_test.rnx");
    remove("evtf_test.crx");
}

/** Returns a copy of the CRINEX 3 file \a crx_text with an escape line
 * ('&' in column 1, which readers skip) before each epoch line. */
static char *add_escape_lines(const char *crx_text)
{
    static const char escape[] = "&an escape line\n";
    const char *body = strstr(crx_text, "END OF HEADER\n"), *line;
    char *out = malloc(2 * strlen(crx_text) + 1), *pos = out;

    if (!body || !out)
        BAIL_OUT("cannot add escape lines");
    body += strlen("END OF HEADER\n");
    memcpy(pos, crx_text, (size_t)(body - crx_text));
    pos += body - crx_text;
    for (line = body; *line; )
    {
        const char *eol = strchr(line, '\n') + 1;
        if (*line == '>')
        {
            memcpy(pos, escape, sizeof escape - 1);
            pos += sizeof escape - 1;
        }
        memcpy(pos, line, (size_t)(eol - line));
        pos += eol - line;
        line = eol;
    }
    *pos = '\0';
    return out;
}

/** A change of observation types to a code not in the header cannot be
 * loaded, since there is no column for it. */
static void test_new_code(void)
{
    struct rinex_stream *stream;
    struct rinex_data data;
    const char *err;
    char *text = strdup(tc_v3_rnx), *pos;

    if (!text || !(pos = strstr(text, "S1C C1C ")))
        BAIL_OUT("cannot make new-code fixture");
    memcpy(pos, "S1C L5Q ", 8);
    write_file("evtf_test.rnx", text);
    free(text);
    stream = rinex_mmap_stream("evtf_test.rnx");
    if (!stream)
        BAIL_OUT("cannot open new-code fixture");
    err = rinex_load(stream, &data);
    ok(err && strstr(err, "L5Q") && strstr(err, "not in the header"),
        "a new observation code mid-file is rejected: %s", err ? err : "(loaded)");
    if (!err)
        free_rinex_data(&data);
    stream->destroy(stream);
    remove("evtf_test.rnx");
}

/** Returns the start of the chunk after the one at \a pos. */
static const unsigned char *next_chunk(const unsigned char *pos)
{
    size_t len = 0;
    int shift = 0;

    pos += 4;
    do
        len |= (size_t)(*pos & 127) << shift, shift += 7;
    while (*pos++ & 128);
    return pos + len;
}

/** Writes evtf_old.srnx: the \a len bytes of SRNX 1.x (without digests) at
 * \a bytes, plus the flag-1 record \a record after \a index epochs.  Omits
 * SDIR, because its offsets would be wrong. */
static void write_old_file(unsigned char *bytes, size_t len, const char *record,
    int index)
{
    const unsigned char *pos, *end;
    FILE *file = fopen("evtf_old.srnx", "wb");

    if (!file)
        BAIL_OUT("cannot write old file");
    memset(bytes + 9, 0, bytes[4] - 4);
    for (pos = bytes; pos < bytes + len; pos = end)
    {
        end = next_chunk(pos);
        if (memcmp(pos, "SDIR", 4))
            fwrite(pos, 1, (size_t)(end - pos), file);
        if (!memcmp(pos, "EPOC", 4))
            fprintf(file, "EVTF%c%c%s", (int)strlen(record) + 1, index, record);
    }
    fclose(file);
}

/** Runs a command, discarding its output.  Returns its exit status. */
static int run_status(const char *cmd)
{
    char full[2100];
    int res;

    snprintf(full, sizeof full, "%s >/dev/null 2>&1", cmd);
    res = system(full);
    return WIFEXITED(res) ? WEXITSTATUS(res) : -1;
}

/** Checks that rnx2srnx refuses a header that lists codes twice, and names
 * each of them once. */
static void test_repeated_codes(void)
{
    static const char v2_text[] =
        "     2.11           OBSERVATION DATA    G (GPS)             RINEX VERSION / TYPE\n"
        "     3    C1    L1    C1                                    # / TYPES OF OBSERV\n"
        "                                                            END OF HEADER\n"
        " 24 10  1  0  0  0.0000000  0  1G01\n"
        "  20001000.000   100005000.000    20001001.000\n";
    /* G and J may have the same codes as each other. */
    static const char v3_text[] =
        "     3.04           OBSERVATION DATA    M                   RINEX VERSION / TYPE\n"
        "G    2 C1C L1C                                              SYS / # / OBS TYPES\n"
        "J    6 C1C L1C C1X C1C L1C C1C                              SYS / # / OBS TYPES\n"
        "                                                            END OF HEADER\n"
        "> 2024 10 01 00 00  0.0000000  0  1\n"
        "J01  40001000.000   200005000.000    40001001.000\n";
    static const struct
    {
        const char *text, *want;
    } cases[] = {
        { v2_text, "evtf_test.rnx: header lists observation code 'C1' 2 times\n"
            "evtf_test.rnx: not converted" },
        { v3_text,
            "evtf_test.rnx: header lists observation code 'C1C' 3 times for J\n"
            "evtf_test.rnx: header lists observation code 'L1C' 2 times for J\n"
            "evtf_test.rnx: not converted" },
    };
    char cmd[1024];
    int ii;

    for (ii = 0; ii < 2; ++ii)
    {
        write_file("evtf_test.rnx", cases[ii].text);
        remove("evtf_test.srnx");
        snprintf(cmd, sizeof cmd, "%s %s evtf_test.rnx evtf_test.srnx",
            RNX2SRNX_PATH, g_convert_args);
        ok(output_has(cmd, cases[ii].want), "rnx2srnx names the repeated codes"
            " of RINEX %d", ii + 2);
        ok(run_status(cmd) == EXIT_FAILURE
            && access("evtf_test.srnx", F_OK) != 0,
            "rnx2srnx refuses them, and leaves no output");
    }
    remove("evtf_test.rnx");
}

/** Checks that rnx2srnx_search counts as many bytes for \a input as
 * rnx2srnx writes with the same block sizes. */
static void check_estimate(const char *input, const char *what)
{
    int socd = !strcmp(g_old_args, "--socd");
    char cmd[2048], want[300];
    struct stat st;

    remove("evtf_size.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" %s --recompress --order-search=scan"
        " --pred-margin=off %s evtf_size.srnx", RNX2SRNX_PATH,
        g_old_args, input);
    if (run_status(cmd) || stat("evtf_size.srnx", &st))
        BAIL_OUT("cannot convert %s", input);
    snprintf(cmd, sizeof cmd, "\"%s\" %s --order-search=scan"
        " --pred-margin=off --tuple=%s %s", RNX2SRNX_SEARCH_PATH,
        socd ? "" : "--soc2 --max-block=2048",
        socd ? "8,16,24,32,40,48,112" : "8,24,56,144,240,640,2048", input);
    snprintf(want, sizeof want, "\t%lld\n", (long long)st.st_size);
    ok(output_has(cmd, want), "%s: search estimates %lld bytes", what,
        (long long)st.st_size);
    remove("evtf_size.srnx");
}

/** Checks that re-encoding evtf_old.srnx, which holds the flag-1 record
 * \a record with indicators for a blank observation, makes it an ordinary
 * epoch that still has them. */
static void check_indicators(int version, const char *record)
{
    static const struct
    {
        const char *what, *args, *redirect;
    } cases[] = {
        { "automatic", "", "" },
        { "automatic, from stdin", "", "<" },
        { "--recompress", "--recompress", "" },
        { "--soc2", "--soc2", "" },
        { "--socd", "--socd", "" },
    };
    unsigned char bytes[16];
    char cmd[2048];
    size_t ii;
    int res;

    for (ii = 0; ii < sizeof cases / sizeof cases[0]; ++ii)
    {
        remove("evtf_new.srnx");
        snprintf(cmd, sizeof cmd, cases[ii].redirect[0]
            ? "\"%s\" %s - evtf_new.srnx <evtf_old.srnx"
            : "\"%s\" %s evtf_old.srnx evtf_new.srnx",
            RNX2SRNX_PATH, cases[ii].args);
        res = run_status(cmd);
        ok(res == 0, "v%d: indicators, %s: status %d", version,
            cases[ii].what, res);
        read_bytes("evtf_new.srnx", bytes, sizeof bytes);
        snprintf(cmd, sizeof cmd, "\"%s\" evtf_new.srnx -", SRNX2RNX_PATH);
        ok(bytes[5] == 2 && output_has(cmd, record),
            "v%d: SRNX 2.0 output keeps the indicators", version);
        snprintf(cmd, sizeof cmd, "\"%s\" evtf_old.srnx evtf_new.srnx",
            RNXCMP_PATH);
        ok(run_status(cmd) == 0, "v%d: rnxcmp finds no difference", version);
    }
    remove("evtf_new.srnx");
}

/** Before SRNX 2.0, a flag-1 record was RINEX text in EVTF.  Makes such a
 * file, and checks that it loads, and is re-encoded, with that record as
 * an ordinary epoch. */
static void test_old_restart(int version)
{
    static const char v2[][160] = {
        " 24 10  1  0  0  0.0000000  0  1G01\n  20001000.000 6 100005000.000 6\n",
        " 24 10  1  0  0  1.0000000  1  2G01G02\n  20001001.000 6 100000005.00016\n  20002001.000 6\n",
        " 24 10  1  0  0  2.0000000  0  1G01\n  20001002.000 6 100000010.000 6\n",
    };
    static const char v3[][160] = {
        "> 2024 10 01 00 00  0.0000000  0  1\nG01  20001000.000 6 100005000.000 6\n",
        "> 2024 10 01 00 00  1.0000000  1  2\nG01  20001001.000 6 100000005.00016\nG02  20002001.000 6\n",
        "> 2024 10 01 00 00  2.0000000  0  1\nG01  20001002.000 6 100000010.000 6\n",
    };
    /* Like the second record, but with indicators for a blank L1. */
    static const char *const blank[] = {
        " 24 10  1  0  0  1.0000000  1  1G01\n  20001001.000 6              16\n",
        "> 2024 10 01 00 00  1.0000000  1  1\nG01  20001001.000 6              16\n",
    };
    const char (*rec)[160] = version == 2 ? v2 : v3;
    unsigned char bytes[4096];
    const unsigned char *pos;
    char header[300], text[1024], cmd[2048];
    struct rinex_data data;
    size_t len;
    int ii, res;

    snprintf(header, sizeof header, "%9.2f%11s%-20s%-20s%s\n%-60s%s\n%-60s%s\n",
        version == 2 ? 2.11 : 3.04, "", "OBSERVATION DATA", "G", "RINEX VERSION / TYPE",
        version == 2 ? "     2    C1    L1" : "G    2 C1C L1C",
        version == 2 ? "# / TYPES OF OBSERV" : "SYS / # / OBS TYPES",
        "", "END OF HEADER");
    snprintf(text, sizeof text, "%s%s%s", header, rec[0], rec[2]);
    write_file("evtf_base.rnx", text);
    snprintf(text, sizeof text, "%s%s%s%s", header, rec[0], rec[1], rec[2]);
    write_file("evtf_test.rnx", text);

    remove("evtf_base.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" %s --chunk-digest=0 --file-digest=0"
        " evtf_base.rnx evtf_base.srnx", RNX2SRNX_PATH, g_old_args);
    if (system(cmd))
        BAIL_OUT("cannot convert base file");
    len = read_bytes("evtf_base.srnx", bytes, sizeof bytes);
    if (!len || len == sizeof bytes - 1)
        BAIL_OUT("cannot read base file");
    ok(bytes[5] == 1, "v%d: a file without restarts is still SRNX 1.x", version);

    /* srnx2rnx writes a record from EVTF as it is. */
    write_old_file(bytes, len, blank[version - 2], 1);
    snprintf(cmd, sizeof cmd, "\"%s\" evtf_old.srnx -", SRNX2RNX_PATH);
    ok(output_has(cmd, blank[version - 2]),
        "v%d: srnx2rnx keeps indicators of blank observations", version);
    check_indicators(version, blank[version - 2]);
    check_estimate("evtf_old.srnx", "restart with indicators");
    write_old_file(bytes, len, rec[1], 1);
    check_estimate("evtf_old.srnx", "restart moved from EVTF");
    check_estimate("evtf_test.rnx", "restart in RINEX");

    res = srnx_load("evtf_old.srnx", &data);
    ok(!res && data.epoch_used == 3 && data.event_used == 0
        && data.epoch[0].flag == '0' && data.epoch[1].flag == '1'
        && data.epoch[2].flag == '0',
        "v%d: flag-1 record from EVTF loads as an epoch (%s)", version,
        res ? data.error : "ok");
    if (!res)
        free_rinex_data(&data);
    compare("evtf_test.rnx", "evtf_old.srnx");

    remove("evtf_new.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" %s --chunk-digest=0 --file-digest=0"
        " evtf_old.srnx evtf_new.srnx",
        RNX2SRNX_PATH, g_convert_args);
    ok(system(cmd) == 0, "v%d: re-encode the old file", version);
    remove("evtf_new2.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" %s - evtf_new2.srnx <evtf_old.srnx",
        RNX2SRNX_PATH, g_convert_args);
    ok(system(cmd) == 0, "v%d: re-encode the old file from stdin", version);
    snprintf(cmd, sizeof cmd, "\"%s\" %s evtf_new.srnx evtf_new2.srnx",
        RNX2SRNX_PATH, g_convert_args);
    remove("evtf_new2.srnx");
    ok(output_has(cmd, "already SRNX 2.0"), "v%d: the new file is current", version);
    len = read_bytes("evtf_new.srnx", bytes, sizeof bytes);
    res = 0;
    for (ii = 0; ii + 4 <= (int)len; ++ii)
        res |= !memcmp(bytes + ii, "EVTF", 4) || !memcmp(bytes + ii, "EPOC", 4);
    ok(len > 7 && bytes[5] == 2 && bytes[6] == 0 && !res,
        "v%d: the new file is SRNX 2.0, without EVTF or EPOC", version);
    compare("evtf_test.rnx", "evtf_new.srnx");

    snprintf(cmd, sizeof cmd, "\"%s\" evtf_test.rnx evtf_new.srnx", RNXCMP_PATH);
    ok(system(cmd) == 0, "v%d: rnxcmp finds no difference", version);
    snprintf(cmd, sizeof cmd, "\"%s\" evtf_old.srnx evtf_new.srnx", RNXCMP_PATH);
    ok(system(cmd) == 0, "v%d: rnxcmp finds no difference from the old file", version);

    snprintf(cmd, sizeof cmd, "\"%s\" evtf_new.srnx", SRNX_SCAN_PATH);
    ok(output_has(cmd, "Restarts (flag 1): 1\n"), "v%d: srnx_scan counts restarts", version);
    for (pos = bytes; memcmp(pos, "EPO2", 4); )
        pos = next_chunk(pos);
    bytes[next_chunk(pos) - bytes - 1] = 5;
    {
        FILE *file = fopen("evtf_new2.srnx", "wb");
        if (!file || fwrite(bytes, 1, len, file) != len || fclose(file))
            BAIL_OUT("cannot write bad file");
    }
    snprintf(cmd, sizeof cmd, "\"%s\" evtf_new2.srnx", SRNX_SCAN_PATH);
    ok(output_has(cmd, "Invalid epochs: "), "v%d: srnx_scan reports a bad list", version);
    remove("evtf_new2.srnx");

    /* The flag itself matters. */
    pos = (const unsigned char *)strstr(text, rec[1]);
    text[(const char *)pos - text + (version == 2 ? 28 : 31)] = '0';
    write_file("evtf_test.rnx", text);
    snprintf(cmd, sizeof cmd, "\"%s\" evtf_test.rnx evtf_new.srnx >/dev/null", RNXCMP_PATH);
    ok(system(cmd) != 0, "v%d: rnxcmp reports a different flag", version);

    remove("evtf_base.rnx"); remove("evtf_base.srnx"); remove("evtf_test.rnx");
    remove("evtf_old.srnx"); remove("evtf_new.srnx");
}

/** EPO2 cannot hold epochs that span 106 days or more, so a flag-1 epoch
 * in a longer file is still stored in EVTF. */
static void test_long_restart(void)
{
    unsigned char bytes[4096];
    char cmd[2048];
    size_t len;

    write_file("evtf_test.rnx",
        "     3.04           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n"
        "G    2 C1C L1C                                              SYS / # / OBS TYPES\n"
        "                                                            END OF HEADER\n"
        "> 2024 01 01 00 00  0.0000000  0  1\nG01  20001000.000 6 100005000.000 6\n"
        "> 2024 02 01 00 00  0.0000000  1  2\nG01  20001001.000 6 100000005.00016\nG02  20002001.000 6\n"
        "> 2024 03 01 00 00  0.0000000  0  2\nG01  20001002.000 6 100000010.000 6\nG03  20003002.000 6\n"
        "> 2024 03 01 00 00 30.0000000  4  1\nevent after an epoch                                        COMMENT\n"
        "> 2024 03 02 00 00  0.0000000  1  1\nG03  20003003.000 6 100000020.000 6\n"
        "> 2024 03 02 00 00 30.0000000  4  1\nevent after a restart                                       COMMENT\n"
        "> 2024 05 01 00 00  0.0000000  0  2\nG01  20001004.000 6 100000030.000 6\nG03  20003004.000 6\n");
    remove("evtf_new.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" %s evtf_test.rnx evtf_new.srnx",
        RNX2SRNX_PATH, g_convert_args);
    ok(system(cmd) == 0, "convert 121 days with a restart");
    len = read_bytes("evtf_new.srnx", bytes, sizeof bytes);
    ok(len > 7 && bytes[5] == 1, "the long file is SRNX 1.x");
    compare("evtf_test.rnx", "evtf_new.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" evtf_test.rnx evtf_new.srnx", RNXCMP_PATH);
    ok(system(cmd) == 0, "rnxcmp finds no difference in the long file");
    snprintf(cmd, sizeof cmd, "\"%s\" %s evtf_new.srnx evtf_new2.srnx",
        RNX2SRNX_PATH, g_convert_args);
    ok(output_has(cmd, "already SRNX 1."), "the long file is current");
    snprintf(cmd, sizeof cmd, "\"%s\" --tuple=8 evtf_test.rnx", RNX2SRNX_SEARCH_PATH);
    ok(output_has(cmd, "evtf_test.rnx\t8\t"), "search accepts the long file");
    check_estimate("evtf_test.rnx", "long file");

    /* Input that can only be read once gives the same file. */
    remove("evtf_new2.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" %s - evtf_new2.srnx <evtf_test.rnx"
        " && cmp evtf_new.srnx evtf_new2.srnx", RNX2SRNX_PATH, g_convert_args);
    ok(run_status(cmd) == 0, "convert the long file from stdin");
    remove("evtf_test.rnx"); remove("evtf_new.srnx"); remove("evtf_new2.srnx");
}

/** Checks the version of evtf_new.srnx, and which chunks it has. */
static void check_version(int major, int minor, const char *present,
    const char *absent, const char *what)
{
    unsigned char bytes[4096];
    size_t len = read_bytes("evtf_new.srnx", bytes, sizeof bytes), ii;
    int has_present = 0, has_absent = 0;

    for (ii = 0; ii + 4 <= len; ++ii)
    {
        has_present |= !memcmp(bytes + ii, present, 4);
        has_absent |= !memcmp(bytes + ii, absent, 4);
    }
    ok(len > 7 && bytes[5] == major && bytes[6] == minor && has_present
        && !has_absent, "%s: SRNX %d.%d with %s", what, major, minor, present);
}

/** The default is SRNX 2.0 with SOC3 chunks, for input that can be that, and
 * otherwise 1.1.  Input that already is what the output would be is left
 * alone. */
static void test_default_version(void)
{
#define HEADER_TEXT \
        "     3.04           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n" \
        "G    2 C1C L1C                                              SYS / # / OBS TYPES\n" \
        "                                                            END OF HEADER\n"
    static const char to_new[] = "\"" RNX2SRNX_PATH "\" %s evtf_new.srnx";
    char cmd[2048];

    /* EPO2 cannot hold this, even without a restart. */
    write_file("evtf_test.rnx", HEADER_TEXT
        "> 2024 01 01 00 00  0.0000000  0  1\nG01  20001000.000 6 100005000.000 6\n"
        "> 2024 05 01 00 00  0.0000000  0  1\nG01  20001004.000 6 100000030.000 6\n");
    remove("evtf_new.srnx");
    snprintf(cmd, sizeof cmd, to_new, "evtf_test.rnx");
    ok(run_status(cmd) == 0, "convert 121 days without a restart");
    check_version(1, 1, "SOC2", "EPO2", "long file");
    compare("evtf_test.rnx", "evtf_new.srnx");
    rename("evtf_new.srnx", "evtf_old.srnx");
    snprintf(cmd, sizeof cmd, to_new, "evtf_old.srnx");
    ok(run_status(cmd) == 2, "the long file is current");
    remove("evtf_old.srnx");
    snprintf(cmd, sizeof cmd, to_new, "--socd evtf_test.rnx");
    ok(run_status(cmd) == 0, "convert it with --socd");
    check_version(1, 0, "SOCD", "EPO2", "long file");
    rename("evtf_new.srnx", "evtf_old.srnx");
    snprintf(cmd, sizeof cmd, to_new, "evtf_old.srnx");
    ok(run_status(cmd) == 0, "the long 1.0 file is not current");
    check_version(1, 1, "SOC2", "SOCD", "long file from 1.0");

    /* A restart makes this 2.0 with either kind of chunk. */
    write_file("evtf_test.rnx", HEADER_TEXT
        "> 2024 01 01 00 00  0.0000000  0  1\nG01  20001000.000 6 100005000.000 6\n"
        "> 2024 01 01 00 00 30.0000000  1  1\nG01  20001004.000 6 100000030.000 6\n");
    remove("evtf_new.srnx");
    snprintf(cmd, sizeof cmd, to_new, "--soc2 evtf_test.rnx");
    ok(run_status(cmd) == 0, "convert a restart with --soc2");
    check_version(2, 0, "SOC2", "SOC3", "restart");
    rename("evtf_new.srnx", "evtf_old.srnx");
    snprintf(cmd, sizeof cmd, to_new, "--soc2 evtf_old.srnx");
    ok(run_status(cmd) == 2, "SRNX 2.0 with SOC2 is current for --soc2");
    snprintf(cmd, sizeof cmd, "\"%s\" - evtf_new.srnx <evtf_old.srnx", RNX2SRNX_PATH);
    ok(run_status(cmd) == 0, "but not by default, from stdin");
    remove("evtf_new.srnx");
    snprintf(cmd, sizeof cmd, to_new, "evtf_old.srnx");
    ok(run_status(cmd) == 0, "or from a file");
    check_version(2, 0, "SOC3", "SOC2", "re-encoded SOC2");
    compare("evtf_test.rnx", "evtf_new.srnx");
    rename("evtf_new.srnx", "evtf_old.srnx");
    ok(run_status(cmd) == 2, "SOC3 is current");
    snprintf(cmd, sizeof cmd, to_new, "--soc2 --socd evtf_test.rnx");
    ok(run_status(cmd) == 1, "--soc2 and --socd conflict");
    remove("evtf_test.rnx"); remove("evtf_old.srnx"); remove("evtf_new.srnx");
}

/** An old file whose epochs only span too long for EPO2 because of a
 * restart in EVTF is current, and stays in SRNX 1.x if it is re-encoded. */
static void test_late_restart(void)
{
    static const char record[] =
        "> 2024 05 01 00 00  0.0000000  1  1\nG01  20001002.000 6 100000010.000 6\n";
    unsigned char bytes[4096];
    char cmd[2048];
    size_t len;
    int res, ii, redirect;

    write_file("evtf_base.rnx",
        "     3.04           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n"
        "G    2 C1C L1C                                              SYS / # / OBS TYPES\n"
        "                                                            END OF HEADER\n"
        "> 2024 01 01 00 00  0.0000000  0  1\nG01  20001000.000 6 100005000.000 6\n"
        "> 2024 01 02 00 00  0.0000000  0  1\nG01  20001001.000 6 100000005.000 6\n");
    remove("evtf_base.srnx");
    snprintf(cmd, sizeof cmd, "\"%s\" %s --chunk-digest=0 --file-digest=0"
        " evtf_base.rnx evtf_base.srnx", RNX2SRNX_PATH, g_old_args);
    if (system(cmd))
        BAIL_OUT("cannot convert base file");
    len = read_bytes("evtf_base.srnx", bytes, sizeof bytes);
    write_old_file(bytes, len, record, 2);

    for (ii = 0; ii < 4; ++ii)
    {
        redirect = ii & 1;
        remove("evtf_new.srnx");
        snprintf(cmd, sizeof cmd, "\"%s\" %s %s %s evtf_new.srnx %s",
            RNX2SRNX_PATH, g_convert_args, ii & 2 ? "--recompress" : "",
            redirect ? "-" : "evtf_old.srnx", redirect ? "<evtf_old.srnx" : "");
        res = run_status(cmd);
        ok(res == (ii & 2 ? 0 : 2), "late restart%s%s: status %d",
            ii & 2 ? ", --recompress" : "", redirect ? ", from stdin" : "", res);
        if (ii & 2)
        {
            read_bytes("evtf_new.srnx", bytes, sizeof bytes);
            ok(bytes[5] == 1, "late restart stays in SRNX 1.x");
            compare("evtf_old.srnx", "evtf_new.srnx");
        }
    }
    remove("evtf_base.rnx"); remove("evtf_base.srnx");
    remove("evtf_old.srnx"); remove("evtf_new.srnx");
}

/** rnx2srnx recognizes a version that it cannot read from the start of a
 * stream, without waiting for the rest. */
static void test_future_version(void)
{
    static char block[1 << 20] = "SRNX\x10\3";
    size_t sent = 0;
    ssize_t count;
    int fds[2], status = 0, ii;
    pid_t child, done = 0;

    fflush(stdout);
    signal(SIGPIPE, SIG_IGN);
    if (pipe(fds) || (child = fork()) < 0)
        BAIL_OUT("cannot start rnx2srnx");
    if (!child)
    {
        dup2(fds[0], 0);
        close(fds[0]);
        close(fds[1]);
        if (!freopen("/dev/null", "w", stderr))
            _exit(126);
        execl(RNX2SRNX_PATH, RNX2SRNX_PATH, "-", "evtf_new.srnx", (char *)NULL);
        _exit(127);
    }
    close(fds[0]);
    while (sent < sizeof block
        && (count = write(fds[1], block + sent, sizeof block - sent)) > 0)
        sent += (size_t)count;
    /* The pipe is still open, so it has not seen the end of the file. */
    for (ii = 0; ii < 500 && !(done = waitpid(child, &status, WNOHANG)); ++ii)
        usleep(10000);
    if (!done)
    {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
    }
    close(fds[1]);
    signal(SIGPIPE, SIG_DFL);
    ok(done == child && WIFEXITED(status) && WEXITSTATUS(status) == 2,
        "SRNX 3.0 is recognized before the end of stdin");
}

/** srnx_scan does not read past the end of an epoch chunk's payload. */
static void test_scan_bounds(void)
{
    /* Each is the start of a payload, cut short or wrong, unless \a want has a
     * number of epochs. */
    static const struct
    {
        const char *what;
        unsigned char size, bytes[16];
        const char *want;
    } cases[] = {
        { "empty payload", 0, {0}, "Invalid epochs: " },
        { "count only", 1, {3}, "Invalid epochs: " },
        { "unterminated time", 7, {1, 0, 0, 0xe9, 0xad, 0xd3, 0x09}, "Invalid epochs: " },
        { "overlong count", 14, {0x81, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
            0x80, 0x80, 2, 0, 0, 1, 0}, "Invalid epochs: " },
        { "padded count", 14, {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
            0x80, 0x80, 0, 0, 0, 1, 0}, "Epochs: 0\n" },
        { "one epoch", 8, {1, 0, 0, 0xe9, 0xad, 0xd3, 0x09, 0}, "Epochs: 1, Span: " },
    };
    char cmd[2048];
    size_t ii;
    int epo2;

    for (epo2 = 0; epo2 < 2; ++epo2)
        for (ii = 0; ii < sizeof cases / sizeof cases[0]; ++ii)
        {
            /* What follows the chunk would complete the span. */
            FILE *file = fopen("evtf_scan.srnx", "wb");
            if (!file)
                BAIL_OUT("cannot write scan fixture");
            fwrite("SRNX\5", 1, 5, file);
            fprintf(file, "%c%c%c%c%c", 1 + epo2, 0, 0, 0, 0);
            fwrite("RHDR\0", 1, 5, file);
            fprintf(file, "%s%c", epo2 ? "EPO2" : "EPOC", cases[ii].size);
            fwrite(cases[ii].bytes, 1, cases[ii].size, file);
            fwrite("XXXX\0XXXX\0", 1, 10, file);
            fclose(file);
            snprintf(cmd, sizeof cmd, "\"%s\" evtf_scan.srnx", SRNX_SCAN_PATH);
            ok(output_has(cmd, cases[ii].want), "srnx_scan, %s with %s",
                epo2 ? "EPO2" : "EPOC", cases[ii].what);
            ok(cases[ii].want[0] == 'E' || !output_has(cmd, "Span: "),
                "no span from outside the payload");
        }
    remove("evtf_scan.srnx");
}

/** srnx_scan does not read past the end of a file to get the length or the
 * contents of its last chunk.  Each file fills whole pages, so reading further would fail. */
static void test_scan_file_end(void)
{
    static const struct
    {
        const char *what;
        unsigned char size, bytes[40];
        const char *want;
    } cases[] = {
        { "no length", 4, "SOC2", "(SOC2) has a bad length" },
        { "unterminated length", 6, "SOC2\x80\x80", "(SOC2) has a bad length" },
        { "overlong length", 14, "SOC2\x80\x80\x80\x80\x80\x80\x80\x80\x80\2",
            "(SOC2) has a bad length" },
        { "huge length", 14, "SOC2\xff\xff\xff\xff\xff\xff\xff\xff\xff\1",
            "(SOC2) would extend past" },
        { "length past the end", 6, "SOC2\2x", "(SOC2) would extend past" },
        { "unterminated RHDR length", 6, "RHDR\x80\x80", "(RHDR) has a bad length" },
        { "SDIR, unterminated offset", 7, "SDIR\2\0\x80",
            "SDIR chunk at offset " },
        { "SDIR, name without offset", 10, "SDIR\5\0\0G01",
            "SDIR chunk at offset " },
        { "SOC2, short name", 7, "SOC2\2G0", "SOC2 chunk at offset " },
        { "SOC2, LLIs past the end", 15, "SOC2\xaG01\0C1C\0\0\x7f",
            "SOC2 chunk at offset " },
        { "SOC2, unterminated schema", 19,
            "SOC2\xeG01\0C1C\0\0\0\0\0\1\x80", "SOC2 chunk at offset " },
        { "SOC2, unknown predictor kind", 19,
            "SOC2\xeG01\0C1C\0\0\0\3\0\1\0", "SOC2 chunk at offset " },
        { "SOC3, LLIs past the end", 15, "SOC3\xaG01\0C1C\0\0\x7f",
            "SOC3 chunk at offset " },
        { "SOC3, unterminated schema", 18,
            "SOC3\xdG01\0C1C\0\0\0\0\0\x80", "SOC3 chunk at offset " },
        { "SOCD, SSIs past the end", 16, "SOCD\xbG01\0C1C\0\0\0\x7f",
            "SOCD chunk at offset " },
        { "SOCD, matrix past the end", 19, "SOCD\xeG01\0C1C\0\0\0\0\2\0\0",
            "SOCD chunk at offset " },
        { "SOCD, huge run", 29, "SOCD\x18G01\0C1C\0\0\0\0\xc\0\xff"
            "\xff\xff\xff\xff\xff\xff\xff\xff\xff\1", "SOCD chunk at offset " },
        { "restarts before a bad chunk", 21,
            "EPO2\xb\1\0\0\xe9\xad\xd3\x9\0\0\0\0SOC2\x80",
            "Restarts (flag 1): 1\n" },
        { "RCLK, unterminated count", 6, "RCLK\1\x80",
            "RCLK chunk at offset " },
    };
    size_t page = (size_t)sysconf(_SC_PAGESIZE), used, pad, ii;
    char *bytes = malloc(page), cmd[2048];
    FILE *file;
    int is_rhdr;

    if (!bytes)
        BAIL_OUT("out of memory");
    snprintf(cmd, sizeof cmd, "\"%s\" evtf_scan.srnx", SRNX_SCAN_PATH);
    for (ii = 0; ii <= sizeof cases / sizeof cases[0]; ++ii)
    {
        /* The last file is an SRNX chunk without a complete length. */
        file = fopen("evtf_scan.srnx", "wb");
        if (!file)
            BAIL_OUT("cannot write scan fixture");
        if (ii == sizeof cases / sizeof cases[0])
        {
            memset(bytes, 0x80, page);
            memcpy(bytes, "SRNX", 4);
            fwrite(bytes, 1, page, file);
            fclose(file);
            ok(output_has(cmd, "(SRNX) has a bad length"),
                "srnx_scan, unterminated SRNX length");
            break;
        }

        /* Pad the SRNX or RHDR payload, whose lengths take three bytes. */
        is_rhdr = !memcmp(cases[ii].bytes, "RHDR", 4);
        used = 7 + (is_rhdr ? 0 : 7);
        pad = page - used - cases[ii].size;
        memset(bytes, 0, page);
        memcpy(bytes, "SRNX", 4);
        if (is_rhdr)
        {
            bytes[4] = (char)(pad | 128);
            bytes[5] = (char)(pad >> 7 | 128);
            bytes[6] = (char)(pad >> 14);
            bytes[7] = 1;
        }
        else
        {
            /* A five-byte SRNX payload with a padded length. */
            pad -= 5;
            memcpy(bytes + 4, "\x85\x80\0\1", 4);
            memcpy(bytes + 12, "RHDR", 4);
            bytes[16] = (char)(pad | 128);
            bytes[17] = (char)(pad >> 7 | 128);
            bytes[18] = (char)(pad >> 14);
        }
        memcpy(bytes + page - cases[ii].size, cases[ii].bytes, cases[ii].size);
        fwrite(bytes, 1, page, file);
        fclose(file);
        ok(output_has(cmd, cases[ii].want), "srnx_scan, %s", cases[ii].what);
    }
    free(bytes);
    remove("evtf_scan.srnx");
}

/** srnx_scan accepts every kind of chunk that rnx2srnx writes. */
static void test_scan_valid(void)
{
    static const char *const args[] = { "", "--soc2", "--socd" };
    static const char blank[] =
        "     3.04           OBSERVATION DATA    G                   RINEX VERSION / TYPE\n"
        "G    2 C1C L1C                                              SYS / # / OBS TYPES\n"
        "                                                            END OF HEADER\n"
        "> 2024 10 01 00 00  0.0000000  0  2\nG01  20001000.000 6 100005000.000 6\nG02\n";
    size_t n_args = sizeof args / sizeof args[0], ii;
    char cmd[2048];

    for (ii = 0; ii < 2 * n_args; ++ii)
    {
        /* The second file has a satellite without any signals. */
        const char *arg = args[ii % n_args];
        write_file("evtf_test.rnx", ii < n_args ? tc_v3_rnx : blank);
        remove("evtf_scan.srnx");
        snprintf(cmd, sizeof cmd, "\"%s\" %s evtf_test.rnx evtf_scan.srnx",
            RNX2SRNX_PATH, arg);
        if (run_status(cmd))
            BAIL_OUT("cannot convert scan fixture");
        snprintf(cmd, sizeof cmd, "\"%s\" evtf_scan.srnx", SRNX_SCAN_PATH);
        ok(run_status(cmd) == 0 && !output_has(cmd, "WARNING"),
            "srnx_scan accepts rnx2srnx %s%s", arg,
            ii < n_args ? "" : ", satellite without signals");
    }
    remove("evtf_test.rnx"); remove("evtf_scan.srnx");
}

int main(int argc, char *argv[])
{
    char *escaped;
    int version, only;
    if (argc > 1)
        g_old_args = g_convert_args = argv[1];
    for (version = 2; version <= 4; ++version)
        for (only = 0; only <= 1; ++only)
        {
            write_text(version, only);
            roundtrip("evtf_test.rnx", only ? 0 : 4, only ? 2 : 4);
        }
    remove("evtf_test.rnx");
    test_crx(at012000_20d, at012000_20d_len, 2);
    test_crx(abmf_crx, abmf_crx_len, 3);
    test_crx_text(f6_v2_rnx, f6_v2_crx, 2, 1);
    test_crx_text(f6_v3_rnx, f6_v3_crx, 2, 1);
    escaped = add_escape_lines(f6_v3_crx);
    test_crx_text(f6_v3_rnx, escaped, 2, 1);
    free(escaped);
    test_crx_text(tc_v2_rnx, tc_v2_crx, 3, 3);
    test_crx_text(tc_v3_rnx, tc_v3_crx, 3, 1);
    test_new_code();
    test_repeated_codes();
    test_old_restart(2);
    test_old_restart(3);
    test_long_restart();
    test_late_restart();
    if (!g_convert_args[0])
        test_default_version();
    test_future_version();
    test_scan_bounds();
    test_scan_file_end();
    test_scan_valid();
    done_testing();
    return exit_status();
}
