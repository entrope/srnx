/** Complete exceptional epochs survive EVTF without entering SOCD. */
#include "rinex/rinex.h"
#include "rinex/rinex_load.h"
#include "rinex/srnx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tap.h>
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
                /* Ordinary SOCD omits missing fields; EVTF keeps their indicators. */
                if (pa->epoch.flag == '0'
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

/* Extra rnx2srnx options (such as --socd), from the command line. */
static const char *g_convert_args = "";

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
        "only flag-0 epochs enter EPOC (%d); EVTF holds %d records",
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
        int flag = mixed[rec], n_sats = flag == 4 ? 1 : 13;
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
    roundtrip("evtf_test.crx", 0, version == 2 ? 3 : 4);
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

int main(int argc, char *argv[])
{
    char *escaped;
    int version, only;
    if (argc > 1)
        g_convert_args = argv[1];
    for (version = 2; version <= 4; ++version)
        for (only = 0; only <= 1; ++only)
        {
            write_text(version, only);
            roundtrip("evtf_test.rnx", only ? 0 : 2, only ? 2 : 6);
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
    done_testing();
    return exit_status();
}
