/** test/test_rinex_repair.c
 *
 * Tests for rinex-repair, using synthetic RINEX 2.11 files (600 epochs,
 * normally at 1 Hz, 14 GPS, GLONASS and Galileo satellites so that satellite
 * lists need continuation lines, and six observation types so that
 * each record has two lines).  Each corrupt file is checked against a
 * file generated as rinex-repair should repair it, and every repaired
 * output must convert with rnx2srnx.
 *
 *  - A clean file (with a 1 ms receiver clock jump, a satellite rising
 *    just after it, and a special event record with a blank time) needs
 *    no repair: exit status 2, and no output file is left.
 *  - Phantom satellite slots (invalid IDs with blank records), including
 *    in the first and last epochs, are removed, leaving the clean file;
 *    also at 15 s and 30 s intervals (where the first and last epochs
 *    need four anchors on one side), from gzip-compressed input, and
 *    -n writes nothing.
 *  - Epochs that the parser accepts are left alone, even when they are
 *    mislabelled (records of another system under valid IDs).
 *  - An epoch whose satellite list is shifted against its records, or
 *    whose records are all scrambled, gets each record relabelled with
 *    the satellite whose track it continues.
 *  - Records that continue no satellite's track (as from a satellite
 *    that the file does not list) are dropped, over a run of 81 epochs.
 *  - A run of 580 rejected epochs to the end of the file (far longer
 *    than the 300 s anchor window) is repaired by chaining from one
 *    epoch to the next.  E04, which rises during the run, has no track
 *    to verify its records against, so they are dropped.  (This file
 *    has no clock jump: chaining cannot follow one, so records after a
 *    jump in such a run would be dropped too.)  Also at 30 s intervals.
 *  - A receiver clock offset the parser rejects (one character) is
 *    dropped, both from an epoch rejected only for that and from one
 *    that also has a phantom slot.
 *  - Two records that continue the same satellite, or one record that
 *    continues two satellites' tracks, cannot be repaired unambiguously:
 *    exit status 1, and no output.
 *  - A record is not put under a satellite of another system, even
 *    when the neighbouring (accepted) epochs mislabel it that way.
 *  - Records with fields that the RINEX parser rejects (a value of
 *    "nan" or in scientific notation, a non-digit LLI or SSI, or a byte
 *    after a line's last field) are dropped, and blanks after a line's
 *    last field are trimmed.  An epoch that has a satellite ID with a
 *    blank tens digit ("G 1") is accepted, so it is left alone.
 *  - A file whose every epoch is rejected cannot be repaired: exit
 *    status 1, and no output.
 *  - An existing output file is left alone when nothing needs repair
 *    or the repair fails, and nothing is written to standard output
 *    then; after a successful repair, standard output gets the file.
 *  - An output that is the input (by the same name, a hard link, or
 *    standard input) is refused, and the input is left intact.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <tap.h>

#ifndef RINEX_REPAIR_PATH
# define RINEX_REPAIR_PATH "rinex-repair"
#endif
#ifndef RNX2SRNX_PATH
# define RNX2SRNX_PATH "rnx2srnx"
#endif

#define N_SATS 14
#define N_EPOCHS 600
#define SPEED_OF_LIGHT 299792458.0

/** Seconds between epochs in the file being written. */
static int interval = 1;

/** Satellite IDs; E04 rises after the clock jump. */
static const char *sat_ids[N_SATS + 1] = {
    "G01", "G02", "G03", "G04", "G05", "G06", "G07", "G08",
    "R01", "R02", "R03", "E01", "E02", "E03", "E04"
};
#define SAT_G01 0
#define SAT_G03 2
#define SAT_R01 8

/** GLONASS frequency channels for R01 to R03. */
static const int glo_k[3] = { -7, 0, 6 };

/** Epoch of the receiver clock jump, and when E04 rises. */
#define JUMP_EPOCH 400
#define RISE_EPOCH 401

/** Is the clock jump left out of the file being written? */
static int no_jump;

/** Record markers in place of a satellite index: a blank record, and a
 * record from a BeiDou geostationary satellite the file does not list.
 */
#define DATA_BLANK (-1)
#define DATA_UNLISTED (-2)

/** Kinds of corruption. */
enum corruption
{
    CORRUPT_NONE,
    CORRUPT_PHANTOM,
    CORRUPT_ACCEPTED,
    CORRUPT_SHIFT,
    CORRUPT_SCRAMBLE,
    CORRUPT_UNLISTED,
    CORRUPT_LONG_RUN,
    CORRUPT_DUPLICATE,
    CORRUPT_AMBIGUOUS,
    CORRUPT_SYSTEM,
    CORRUPT_GARBLED,
    CORRUPT_CLOCK,
    CORRUPT_EVERY_EPOCH
};

/** Epochs at which corruption is applied. */
#define PHANTOM_EPOCH1 100
#define PHANTOM_EPOCH2 200
#define ACCEPTED_EPOCH 300
#define SHIFT_EPOCH 150
#define SCRAMBLE_EPOCH 250
#define UNLISTED_FIRST 300
#define UNLISTED_LAST 380
#define LONG_RUN_FIRST 20
#define LONG_RUN_LAST (N_EPOCHS - 1)
#define DUPLICATE_EPOCH 260
#define AMBIGUOUS_EPOCH 270
#define SYSTEM_FIRST 200
#define SYSTEM_LAST 209
#define SYSTEM_REJECTED 205
#define GARBLED_EPOCH 120
#define SHORT_ID_EPOCH 121
#define CLOCK_EPOCH1 130
#define CLOCK_EPOCH2 140

/** Ways to garble a record, as rnx_parse_obs() would reject them. */
enum garble
{
    GARBLE_NONE,
    GARBLE_NAN,
    GARBLE_EXPONENT,
    GARBLE_LLI,
    GARBLE_SSI,
    GARBLE_TRAILING,
    GARBLE_BLANKS
};

/** Satellite (index into sat_ids) to garble each way at GARBLED_EPOCH. */
static const int garbled_sats[] = { -1, 1, 4, 9, 12, 6, 7 };

/** Carrier frequency (Hz) of satellite \a ii's L1 and L2. */
static void sat_freqs(int ii, double *f1, double *f2)
{
    if (ii == DATA_UNLISTED)
    {
        *f1 = 1561.098e6;
        *f2 = 1268.52e6;
    }
    else if (sat_ids[ii][0] == 'R')
    {
        *f1 = 1602e6 + glo_k[ii - 8] * 0.5625e6;
        *f2 = 1246e6 + glo_k[ii - 8] * 0.4375e6;
    }
    else if (sat_ids[ii][0] == 'E')
    {
        *f1 = 1575.42e6;
        *f2 = 1176.45e6;
    }
    else
    {
        *f1 = 1575.42e6;
        *f2 = 1227.60e6;
    }
}

/** Pseudorange (m) of satellite \a ii at epoch \a ep: a sinusoid with
 * a roughly orbital period, so ranges stay realistic over hours.
 */
static double sat_range(int ii, int ep)
{
    double tt = (double)ep * interval;
    double jump = ep >= JUMP_EPOCH && !no_jump ? 0.001 * SPEED_OF_LIGHT : 0.0;

    if (ii == DATA_UNLISTED)
        return 40.5e6 + 2.0e-3 * tt + jump;
    return 22.5e6 + 0.1e6 * ii + 2.5e6 * sin(1.45e-4 * tt + 0.45 * ii) + jump;
}

/** Is satellite \a ii tracked at epoch \a ep? */
static int sat_visible(int ii, int ep)
{
    return ii < N_SATS || ep >= RISE_EPOCH;
}

/** Format one record (two lines) for satellite \a data_ii at epoch
 * \a ep, garbled as \a garble says.
 */
static void put_record(FILE *fout, int data_ii, int ep, enum garble garble)
{
    double f1, f2, range = sat_range(data_ii, ep);
    char line[128];

    sat_freqs(data_ii, &f1, &f2);
    snprintf(line, sizeof line, "%14.3f 7%14.3f 7%14.3f  %14.3f  %14.3f  \n",
        range * f1 / SPEED_OF_LIGHT, range * f2 / SPEED_OF_LIGHT,
        range, range + 1.234, 40.0 + data_ii * 0.5);
    switch (garble)
    {
    case GARBLE_NAN:
        memcpy(line, "           nan", 14);
        break;
    case GARBLE_EXPONENT:
        snprintf(line + 32, 15, "%14.7e", range);
        line[46] = ' ';
        break;
    case GARBLE_LLI:
        line[30] = 'x';
        break;
    case GARBLE_SSI:
        line[15] = 'q';
        break;
    case GARBLE_TRAILING:
        strcpy(line + 80, "x\n");
        break;
    case GARBLE_NONE:
    case GARBLE_BLANKS:
        break;
    }
    fputs(line, fout);
    fprintf(fout, "%14.3f  %s\n", 35.0 + data_ii * 0.5,
        garble == GARBLE_BLANKS ? "      " : "");
}

/** Write the epoch line(s) for the \a n IDs in \a ids at epoch \a ep,
 * with receiver clock offset \a clock (if not NULL).
 */
static void put_epoch_line(FILE *fout, int ep, int n, const char *const *ids,
    const char *clock)
{
    int tt = ep * interval, ii;

    fprintf(fout, " 26 11 26 %2d %2d %2d.0000000  0%3d", 12 + tt / 3600,
        tt / 60 % 60, tt % 60, n);
    for (ii = 0; ii < n; ++ii)
    {
        if (ii > 0 && ii % 12 == 0)
            fprintf(fout, "\n%32s", "");
        fputs(ids[ii], fout);
        if (ii == 11 || (ii == n - 1 && n < 12))
        {
            if (clock)
                fprintf(fout, "%*s%s", 3 * (11 - ii), "", clock);
        }
    }
    fputc('\n', fout);
}

/** Remove slot \a idx from the \a *p_n slots in \a ids, \a data and
 * \a garble.
 */
static void drop_slot(const char **ids, int *data, enum garble *garble,
    int *p_n, int idx)
{
    int rest = *p_n - idx - 1;

    memmove(ids + idx, ids + idx + 1, rest * sizeof ids[0]);
    memmove(data + idx, data + idx + 1, rest * sizeof data[0]);
    memmove(garble + idx, garble + idx + 1, rest * sizeof garble[0]);
    --*p_n;
}

/** Add a slot with ID \a id and record \a data_ii. */
static void add_slot(const char **ids, int *data, enum garble *garble,
    int *p_n, const char *id, int data_ii)
{
    ids[*p_n] = id;
    data[*p_n] = data_ii;
    garble[(*p_n)++] = GARBLE_NONE;
}

/** Write a synthetic file to \a path with corruption \a kind.  If
 * \a expected is set, instead write what rinex-repair should produce
 * from that corruption.
 */
static void write_file(const char *path, enum corruption kind, int expected)
{
    const char *ids[N_SATS + 4];
    int data[N_SATS + 4], n, ii, jj, ep;
    enum garble garble[N_SATS + 4];
    FILE *fout;

    no_jump = kind == CORRUPT_LONG_RUN;
    fout = fopen(path, "w");
    if (!fout)
        BAIL_OUT("unable to create %s", path);
    fputs("     2.11           OBSERVATION DATA    M (MIXED)           RINEX VERSION / TYPE\n"
        "test                test                20261126 000000 UTC PGM / RUN BY / DATE\n"
        "TEST                                                        MARKER NAME\n"
        "     6    L1    L2    C1    P2    S1    S2                  # / TYPES OF OBSERV\n",
        fout);
    fprintf(fout, "%10.3f%50sINTERVAL\n", (double)interval, "");
    fputs("  2026    11    26    12     0    0.0000000     GPS         TIME OF FIRST OBS\n"
        "                                                            END OF HEADER\n",
        fout);

    for (ep = 0; ep < N_EPOCHS; ++ep)
    {
        const char *clock = NULL;

        if (ep == 50)
        {
            fputs("                            4  1\n"
                "an event with no time                                       COMMENT\n",
                fout);
        }

        n = 0;
        for (ii = 0; ii <= N_SATS; ++ii)
        {
            if (sat_visible(ii, ep))
                add_slot(ids, data, garble, &n, sat_ids[ii], ii);
        }

        switch (kind)
        {
        case CORRUPT_NONE:
            break;

        case CORRUPT_PHANTOM:
        case CORRUPT_GARBLED:
            if (kind == CORRUPT_GARBLED && ep == SHORT_ID_EPOCH)
                ids[0] = "G 1";
            if (expected)
                break;
            if (ep == 0 || ep == PHANTOM_EPOCH1 || ep == N_EPOCHS - 1)
                add_slot(ids, data, garble, &n, "u17", DATA_BLANK);
            else if (ep == PHANTOM_EPOCH2)
            {
                add_slot(ids, data, garble, &n, "e51", DATA_BLANK);
                add_slot(ids, data, garble, &n, "   ", DATA_BLANK);
            }
            break;

        case CORRUPT_ACCEPTED:
            /* Another system's record under a valid ID. */
            if (ep == ACCEPTED_EPOCH)
                data[SAT_G03] = DATA_UNLISTED;
            break;

        case CORRUPT_SHIFT:
            /* Second ID missing; the last record blank.  The repair
             * relabels the records and drops the blank one.
             */
            if (ep != SHIFT_EPOCH)
                break;
            if (expected)
                --n;
            else
            {
                for (ii = 1; ii < n - 1; ++ii)
                    ids[ii] = ids[ii + 1];
                ids[n - 1] = "e06";
                data[n - 1] = DATA_BLANK;
            }
            break;

        case CORRUPT_SCRAMBLE:
            /* Every record under another ID, one of them invalid.  The
             * repair relabels every record, in their order.
             */
            if (ep != SCRAMBLE_EPOCH)
                break;
            for (ii = 0; ii < n; ++ii)
            {
                data[ii] = (ii + 5) % n;
                if (expected)
                    ids[ii] = sat_ids[data[ii]];
            }
            if (!expected)
                ids[n - 1] = "e06";
            break;

        case CORRUPT_UNLISTED:
            if (ep >= UNLISTED_FIRST && ep <= UNLISTED_LAST && !expected)
                add_slot(ids, data, garble, &n, "G  ", DATA_UNLISTED);
            break;

        case CORRUPT_LONG_RUN:
            if (ep < LONG_RUN_FIRST || ep > LONG_RUN_LAST)
                break;
            if (!expected)
                add_slot(ids, data, garble, &n, "G  ", DATA_BLANK);
            else if (sat_visible(N_SATS, ep))
                --n;  /* E04 rose during the run */
            break;

        case CORRUPT_DUPLICATE:
            /* The last record repeats G03's, under an invalid ID. */
            if (ep == DUPLICATE_EPOCH)
            {
                ids[n - 1] = "e06";
                data[n - 1] = SAT_G03;
            }
            break;

        case CORRUPT_AMBIGUOUS:
            /* G04's record is a copy of G03's throughout, so the two
             * satellites' tracks are identical; one epoch is rejected.
             */
            data[SAT_G03 + 1] = SAT_G03;
            if (ep == AMBIGUOUS_EPOCH)
                add_slot(ids, data, garble, &n, "u17", DATA_BLANK);
            break;

        case CORRUPT_SYSTEM:
            /* G01 and R01 records swapped in accepted epochs around a
             * rejected one; there, both records are dropped rather than
             * put under the other system's ID.
             */
            if (ep < SYSTEM_FIRST || ep > SYSTEM_LAST)
                break;
            data[SAT_G01] = SAT_R01;
            data[SAT_R01] = SAT_G01;
            if (ep != SYSTEM_REJECTED)
                break;
            if (expected)
            {
                drop_slot(ids, data, garble, &n, SAT_R01);
                drop_slot(ids, data, garble, &n, SAT_G01);
            }
            else
                add_slot(ids, data, garble, &n, "u17", DATA_BLANK);
            break;

        case CORRUPT_CLOCK:
            /* A one-character receiver clock offset, which the parser
             * rejects; the repair drops it.
             */
            if ((ep == CLOCK_EPOCH1 || ep == CLOCK_EPOCH2) && !expected)
            {
                clock = "1";
                if (ep == CLOCK_EPOCH2)
                    add_slot(ids, data, garble, &n, "u17", DATA_BLANK);
            }
            break;

        case CORRUPT_EVERY_EPOCH:
            add_slot(ids, data, garble, &n, "u17", DATA_BLANK);
            break;
        }

        if (kind == CORRUPT_GARBLED && ep == GARBLED_EPOCH)
        {
            /* Garble some records (dropping them, if expected). */
            for (ii = jj = 0; ii < n; ++ii)
            {
                enum garble gg = GARBLE_NONE;
                int kk;

                for (kk = 1; kk <= GARBLE_BLANKS; ++kk)
                {
                    if (garbled_sats[kk] == data[ii])
                        gg = kk;
                }
                if (expected && gg == GARBLE_BLANKS)
                    gg = GARBLE_NONE;
                else if (expected && gg != GARBLE_NONE)
                    continue;
                ids[jj] = ids[ii];
                data[jj] = data[ii];
                garble[jj++] = gg;
            }
            n = jj;
        }

        put_epoch_line(fout, ep, n, ids, clock);
        for (ii = 0; ii < n; ++ii)
        {
            if (data[ii] == DATA_BLANK)
                fputs("\n\n", fout);
            else
                put_record(fout, data[ii], ep, garble[ii]);
        }
    }
    fclose(fout);
}

/** Read a whole file into a NUL-terminated malloc'd buffer. */
static char *slurp(const char *path)
{
    FILE *fin;
    long len;
    char *buf;

    fin = fopen(path, "rb");
    if (!fin)
        return NULL;
    fseek(fin, 0, SEEK_END);
    len = ftell(fin);
    rewind(fin);
    buf = malloc(len + 1);
    if (buf && fread(buf, 1, len, fin) != (size_t)len)
    {
        free(buf);
        buf = NULL;
    }
    if (buf)
        buf[len] = '\0';
    fclose(fin);
    return buf;
}

/** Run rinex-repair with \a args, discarding its stderr.
 * Returns its exit status.
 */
static int run_repair(const char *args)
{
    char cmd[1024];
    int res;

    snprintf(cmd, sizeof cmd, "%s %s 2>/dev/null", RINEX_REPAIR_PATH, args);
    res = system(cmd);
    return res == -1 ? -1 : (res >> 8) & 0xff;
}

/** Do files \a a and \a b have the same contents? */
static int same_file(const char *a, const char *b)
{
    char *ta = slurp(a), *tb = slurp(b);
    int res = ta && tb && !strcmp(ta, tb);

    free(ta);
    free(tb);
    return res;
}

/** Does \a path exist? */
static int exists(const char *path)
{
    FILE *fin = fopen(path, "r");

    if (fin)
        fclose(fin);
    return fin != NULL;
}

/** Does rnx2srnx convert \a path? */
static int converts(const char *path)
{
    char cmd[1024];
    int res;

    remove("tr_out.srnx");
    snprintf(cmd, sizeof cmd, "%s %s tr_out.srnx >/dev/null 2>&1",
        RNX2SRNX_PATH, path);
    res = system(cmd);
    remove("tr_out.srnx");
    return res == 0;
}

/** Check that repairing corruption \a kind, in a file with epochs
 * \a secs apart, gives the expected file, and that the result converts.
 */
static void check_repair_at(enum corruption kind, int secs, const char *name)
{
    int res;

    interval = secs;
    write_file("tr_bad.rnx", kind, 0);
    write_file("tr_want.rnx", kind, 1);
    remove("tr_out.rnx");
    res = run_repair("tr_bad.rnx tr_out.rnx");
    ok(res == 0 && same_file("tr_out.rnx", "tr_want.rnx")
        && converts("tr_out.rnx"), "%s", name);
    interval = 1;
}

/** As check_repair_at(), at 1 Hz. */
static void check_repair(enum corruption kind, const char *name)
{
    check_repair_at(kind, 1, name);
}

/** Check that rinex-repair refuses to write over its input. */
static void check_alias(const char *args, const char *name)
{
    int res;

    write_file("tr_bad.rnx", CORRUPT_PHANTOM, 0);
    write_file("tr_want.rnx", CORRUPT_PHANTOM, 0);
    res = run_repair(args);
    ok(res == 1 && same_file("tr_bad.rnx", "tr_want.rnx"),
        "output %s is refused", name);
}

int main(void)
{
    int res;

    plan(30);

    write_file("tr_clean.rnx", CORRUPT_NONE, 0);
    remove("tr_out.rnx");
    res = run_repair("tr_clean.rnx tr_out.rnx");
    ok(res == 2, "a clean file needs no repair");
    ok(!exists("tr_out.rnx"), "no output is left when nothing is repaired");

    check_repair(CORRUPT_PHANTOM, "phantom satellite slots are removed");
    ok(same_file("tr_out.rnx", "tr_clean.rnx"),
        "removing phantom slots restores the clean file");

    res = system("gzip -c tr_bad.rnx > tr_bad.rnx.gz");
    if (res)
    {
        tap_skip(1, "gzip is not available");
    }
    else
    {
        remove("tr_out.rnx");
        res = run_repair("tr_bad.rnx.gz tr_out.rnx");
        ok(res == 0 && same_file("tr_out.rnx", "tr_clean.rnx"),
            "gzip-compressed input is repaired");
    }

    remove("tr_out.rnx");
    res = run_repair("-n tr_bad.rnx tr_out.rnx");
    ok(res == 0 && !exists("tr_out.rnx"), "-n reports repairs without output");

    write_file("tr_bad.rnx", CORRUPT_ACCEPTED, 0);
    res = run_repair("tr_bad.rnx tr_out.rnx");
    ok(res == 2, "a mislabelled epoch that the parser accepts is left alone");

    check_repair(CORRUPT_SHIFT, "a shifted satellite list is relabelled");
    check_repair(CORRUPT_SCRAMBLE, "a scrambled epoch is relabelled");
    check_repair(CORRUPT_UNLISTED, "records of an unlisted satellite are dropped");
    check_repair(CORRUPT_LONG_RUN, "a long run of rejected epochs is repaired");
    check_repair_at(CORRUPT_PHANTOM, 15, "phantom slots are removed at 15 s");
    check_repair_at(CORRUPT_PHANTOM, 30, "phantom slots are removed at 30 s");
    check_repair_at(CORRUPT_LONG_RUN, 30,
        "a long run of rejected epochs is repaired at 30 s");
    check_repair(CORRUPT_CLOCK, "a clock offset the parser rejects is dropped");
    write_file("tr_bad.rnx", CORRUPT_DUPLICATE, 0);
    remove("tr_out.rnx");
    res = run_repair("tr_bad.rnx tr_out.rnx");
    ok(res == 1 && !exists("tr_out.rnx"),
        "two records of one satellite are not repaired");
    write_file("tr_bad.rnx", CORRUPT_AMBIGUOUS, 0);
    remove("tr_out.rnx");
    res = run_repair("tr_bad.rnx tr_out.rnx");
    ok(res == 1 && !exists("tr_out.rnx"),
        "a record matching two satellites is not repaired");
    check_repair(CORRUPT_SYSTEM,
        "a record is not relabelled into another system");

    write_file("tr_bad.rnx", CORRUPT_GARBLED, 0);
    ok(!converts("tr_bad.rnx"), "rnx2srnx rejects garbled fields");
    check_repair(CORRUPT_GARBLED, "records with garbled fields are repaired");

    write_file("tr_bad.rnx", CORRUPT_EVERY_EPOCH, 0);
    remove("tr_out.rnx");
    res = run_repair("tr_bad.rnx tr_out.rnx");
    ok(res == 1 && !exists("tr_out.rnx"),
        "a file with every epoch rejected is not repaired");

    /* An existing destination survives "nothing to do" and failure. */
    write_file("tr_out.rnx", CORRUPT_PHANTOM, 0);
    write_file("tr_want.rnx", CORRUPT_PHANTOM, 0);
    res = run_repair("tr_clean.rnx tr_out.rnx");
    ok(res == 2 && same_file("tr_out.rnx", "tr_want.rnx"),
        "an existing output survives when nothing needs repair");
    write_file("tr_bad.rnx", CORRUPT_EVERY_EPOCH, 0);
    res = run_repair("tr_bad.rnx tr_out.rnx");
    ok(res == 1 && same_file("tr_out.rnx", "tr_want.rnx"),
        "an existing output survives a failed repair");
    write_file("tr_bad.rnx", CORRUPT_PHANTOM, 0);
    res = run_repair("tr_bad.rnx tr_out.rnx");
    ok(res == 0 && same_file("tr_out.rnx", "tr_clean.rnx"),
        "an existing output is replaced by a successful repair");

    /* Standard output gets nothing unless the repair succeeds. */
    res = run_repair("tr_clean.rnx > tr_out.rnx");
    ok(res == 2 && same_file("tr_out.rnx", "/dev/null"),
        "nothing goes to standard output when nothing needs repair");
    write_file("tr_bad.rnx", CORRUPT_EVERY_EPOCH, 0);
    res = run_repair("tr_bad.rnx - > tr_out.rnx");
    ok(res == 1 && same_file("tr_out.rnx", "/dev/null"),
        "nothing goes to standard output when the repair fails");
    write_file("tr_bad.rnx", CORRUPT_PHANTOM, 0);
    res = run_repair("tr_bad.rnx > tr_out.rnx");
    ok(res == 0 && same_file("tr_out.rnx", "tr_clean.rnx"),
        "standard output gets the repaired file");

    check_alias("tr_bad.rnx tr_bad.rnx", "with the input's name");
    remove("tr_link.rnx");
    if (link("tr_bad.rnx", "tr_link.rnx"))
    {
        tap_skip(1, "unable to make a hard link");
    }
    else
    {
        check_alias("tr_bad.rnx tr_link.rnx", "that is a hard link to the input");
        remove("tr_link.rnx");
    }
    check_alias("- tr_bad.rnx < tr_bad.rnx", "that is standard input");

    remove("tr_clean.rnx");
    remove("tr_bad.rnx");
    remove("tr_bad.rnx.gz");
    remove("tr_want.rnx");
    remove("tr_out.rnx");
    done_testing();
}
