/** rinex_repair.c - Repair the epochs of RINEX 2 observation files that
 * the RINEX parser rejects.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rinex.h"
#include "rinex/rnx_priv.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Some RINEX 2.11 files that teqc writes from Trimble receivers have
 * epochs whose satellite lists do not match their observation records:
 * extra slots with IDs such as "u17", "e51" or "G  " and blank records,
 * IDs shifted against the records, and records from systems that the
 * file does not otherwise contain (such as BeiDou) under other IDs.
 * Most such epochs still parse, and are silently mislabelled; some do
 * not, and make rnx2srnx reject the whole file.
 *
 * This program repairs only the epochs that the RINEX parser (via
 * rinex_parse_record(), the parser rnx2srnx uses) rejects:
 *
 * - Epochs that the parser accepts are copied unchanged, and their
 *   observations form each satellite's track.
 * - A rejected epoch is first reformatted: blanks after a line's last
 *   field are trimmed, and a satellite ID with a blank tens digit ("G 1")
 *   gets a zero.  If the parser then accepts it, that is the repair.
 *   (If the parser rejects the epoch line's receiver clock offset, as
 *   when it has only one or two characters, the offset is dropped.)
 * - Otherwise the epoch's satellite IDs are ignored, and each record
 *   is matched against every satellite's track, interpolated from up to
 *   MAX_ANCHORS accepted epochs on each side within MAX_ANCHOR_DT (using
 *   however many of the nearest give the tightest tolerance; see
 *   interpolate()).  A record
 *   matches a satellite if every pseudorange and carrier phase that
 *   both have agrees within tolerance (and at least one pseudorange is
 *   compared).  A record is kept, under that satellite's ID, if it
 *   matches exactly one satellite.  If a record matches more than one
 *   satellite, or two records match the same satellite, it is not clear
 *   which data belong where, so the program fails rather than discard
 *   them.  Records that match no satellite (blank, unparseable, or with
 *   no track to verify them against, such as records of satellites the
 *   file does not list) are dropped, as is an epoch with none left.
 *   A record is also never put under a satellite whose system it cannot
 *   belong to, judging by its L1/C1 (or L1/P1) ratio: the neighbouring
 *   epochs, though accepted, may be mislabelled themselves, and matching
 *   their tracks would carry that over.
 *   The rebuilt epoch must then be accepted by the parser.  Kept records
 *   also extend their satellites' tracks, so a long run of rejected
 *   epochs is repaired epoch by epoch from the one before.
 *
 * A rejected epoch with no accepted (or repaired) epoch within
 * MAX_ANCHOR_DT on either side cannot be repaired, so the program
 * fails.
 *
 * Output to a file is written to a temporary file and renamed into
 * place only after a successful repair, so an existing output file is
 * left alone when the repair fails or nothing needs repair.  Output to
 * standard output is staged in an anonymous temporary file (in $TMPDIR,
 * via tmpfile()) and copied out only after a successful repair, so a
 * reader never sees a partial or unrepaired file.
 *
 * Exit status: 0 if the output was written with repairs, 1 on error
 * (including files this program cannot repair), or 2 if nothing needed
 * repair (no output is written).
 */

/** EXIT_NOTHING_TO_DO is the exit status when no repair was needed. */
#define EXIT_NOTHING_TO_DO 2

/** MAX_ANCHOR_DT is how far (in seconds) from a rejected epoch an
 * accepted epoch may be and still be used to interpolate tracks.
 */
#define MAX_ANCHOR_DT 300.0

/** CODE_TOL is the base tolerance (m) for matching a pseudorange. */
#define CODE_TOL 30.0

/** PHASE_TOL is the base tolerance (cycles) for matching a phase. */
#define PHASE_TOL 5.0

/** MIN_WAVELENGTH (m) converts interpolation error bounds to cycles;
 * GLONASS L1 at channel +6 has the shortest wavelength used.
 */
#define MIN_WAVELENGTH 0.186

/** RANGE_SCALE (m) and RANGE_RATE (1/s) bound the derivatives of a
 * pseudorange: its n-th derivative is at most RANGE_SCALE times
 * RANGE_RATE to the n.  These are generous for GNSS orbits.
 */
#define RANGE_SCALE 3e7
#define RANGE_RATE 3e-4

/** CODE_NOISE (m) and PHASE_NOISE (cycles) are the noise assumed in
 * each anchor's observations, which interpolation amplifies (by the
 * norm of the Lagrange weights); the amplified noise is added to the
 * tolerance, and is weighed against the error bound in choosing how
 * many anchors to use.
 */
#define CODE_NOISE 2.0
#define PHASE_NOISE 0.05

/** MAX_PRED_ERR (m) is the largest interpolation error bound allowed
 * for a prediction to be used, so that stale or one-sided anchors cannot
 * give a loose tolerance that some other satellite's record could meet.
 */
#define MAX_PRED_ERR 30.0

/** SPEED_OF_LIGHT in m/s. */
#define SPEED_OF_LIGHT 299792458.0

/** RATIO_MARGIN allows for a phase offset of several km in an L1/C1
 * ratio (which is the carrier frequency over the speed of light).
 */
#define RATIO_MARGIN 0.0025

/** MAX_ANCHORS is how many accepted epochs on each side may be used.
 * At 30 s intervals, four one-sided anchors bound the extrapolation
 * error by about 0.2 m, where two would allow kilometers.
 */
#define MAX_ANCHORS 4

/** line is one line of an epoch, as an offset into its text. */
struct line
{
    size_t start;
    size_t len;
};

/** epoch_kind classifies a record. */
enum epoch_kind
{
    /** A special event or cycle slip record, copied unchanged. */
    EP_OTHER,
    /** An observation epoch that the parser accepts. */
    EP_ACCEPTED,
    /** An observation epoch that the parser rejects. */
    EP_REJECTED
};

/** epoch is one record of the file. */
struct epoch
{
    /** Text of the record, with LF after each line. */
    char *text;
    size_t len;

    /** Lines of #text. */
    struct line *lines;
    int n_lines;

    /** Time (s since 1970), flag, and satellite (or record) count. */
    double t;
    char flag;
    int n;

    enum epoch_kind kind;

    /** For EP_ACCEPTED: satellite keys (see sat_key()) and their
     * observations (#n_sats rows of n_obs values; NAN if blank).
     */
    int n_sats;
    int *keys;
    double *vals;

    /** If rejected at first: why the parser rejected it. */
    char *errmsg;

    /** Was it rejected at first, then accepted after reformatting?  (2
     * if its receiver clock offset was dropped.)
     */
    int reformatted;
};

/** track holds a satellite's last MAX_ANCHORS accepted observations. */
struct track
{
    int count;
    double t[MAX_ANCHORS];
    double *vals[MAX_ANCHORS];
};

/** row describes one record of a rejected epoch. */
struct row
{
    /** Satellite ID as written. */
    char id[3];

    /** Index (into the epoch's lines) of the record's first line. */
    int first_line;

    /** Can the record be used: is it not blank, are its fields valid, and
     * do its lines end after their last fields (apart from blanks)?
     */
    int usable;

    /** Is the record blank? */
    int blank;

    /** Observations (n_obs values; NAN if blank). */
    double *vals;

    /** Key of the one satellite the record matches, -1 if none, or -2
     * if more than one.
     */
    int match;

    /** If #match is -2: keys of two satellites the record matches. */
    int match_keys[2];

    /** Is the record kept? */
    int keep;
};

static const char *argv0 = "rinex-repair";
static int verbose;
static int check_only;
static long max_bad_epochs = 10000;

/* Input state. */
static struct rinex_stream *in_base, *in_own, *in_crlf, *in;
static size_t in_pos;
static int in_eof;
static long line_no;

/* Output state.  Output is staged in out: for a file, in tmp_name (in
 * the same directory), renamed over out_name only after a successful
 * repair; for standard output, in an anonymous tmpfile(), copied to
 * stdout only after a successful repair.
 */
static FILE *out;
static const char *out_name;
static char *tmp_name;

/* Header information. */
static char *header;
static size_t header_len;
static int n_obs, lines_per_sat;
static char *obs_kind;  /* per observation type: 'C' (code), 'L', or 0 */
static int idx_l1 = -1, idx_c1 = -1;  /* L1, and C1 (or else P1) */
static struct rinex_parser *records;

/* Epochs not yet written, oldest first. */
static struct epoch **pending;
static int n_pending, pending_alloc;

/* Tracks, indexed by sat_key(). */
#define N_KEYS (32 * 100)
static struct track tracks[N_KEYS];

/* Statistics. */
static long n_epochs, n_rejected, n_reformatted, n_dropped_epochs;
static long n_relabelled, n_dropped_rows, n_blank_rows, n_clock_dropped;

/* ---- Utility functions ---- */

static void fail(const char *fmt, ...)
    __attribute__((format(printf, 1, 2), noreturn));

static void fail(const char *fmt, ...)
{
    va_list args;

    fprintf(stderr, "%s: ", argv0);
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
    if (out)
        fclose(out);
    if (tmp_name)
        unlink(tmp_name);
    exit(EXIT_FAILURE);
}

static void *xrealloc(void *ptr, size_t size)
{
    ptr = realloc(ptr, size ? size : 1);
    if (!ptr)
        fail("out of memory");
    return ptr;
}

/** Does \a len bytes at \a text hold only blanks? */
static int is_blank(const char *text, size_t len)
{
    size_t ii;

    for (ii = 0; ii < len; ++ii)
    {
        if (text[ii] != ' ')
            return 0;
    }
    return 1;
}

/** Are \a len bytes at \a text a right-justified unsigned integer
 * (possibly all blank)?
 */
static int is_int_field(const char *text, size_t len)
{
    size_t ii = 0;

    while (ii < len && text[ii] == ' ')
        ++ii;
    for (; ii < len; ++ii)
    {
        if (text[ii] < '0' || text[ii] > '9')
            return 0;
    }
    return 1;
}

/** Return the integer value of a field accepted by is_int_field(). */
static int int_field(const char *text, size_t len)
{
    size_t ii;
    int value = 0;

    for (ii = 0; ii < len; ++ii)
    {
        if (text[ii] != ' ')
            value = value * 10 + text[ii] - '0';
    }
    return value;
}

/** Days from 1970-01-01 to the given civil date (proleptic Gregorian). */
static long days_from_civil(long year, int month, int day)
{
    long era, yoe, doy, doe;

    year -= month <= 2;
    era = (year >= 0 ? year : year - 399) / 400;
    yoe = year - era * 400;
    doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/** Return the key for satellite \a sys (a system letter, or blank for
 * GPS) and \a number.
 */
static int sat_key(char sys, int number)
{
    return ((sys == ' ' ? 'G' : sys) & 31) * 100 + number;
}

/** Format the satellite ID for \a key into \a id (3 characters). */
static void key_id(int key, char id[3])
{
    id[0] = '@' + key / 100;
    id[1] = '0' + key % 100 / 10;
    id[2] = '0' + key % 10;
}

/** Put a printable copy of satellite ID \a id in \a buf; return it. */
static const char *show_id(const char id[3], char buf[4])
{
    int ii;

    for (ii = 0; ii < 3; ++ii)
        buf[ii] = isprint((unsigned char)id[ii]) ? id[ii] : '?';
    buf[3] = '\0';
    return buf;
}

/* ---- Input ---- */

/** Open \a name (or standard input for "-") for reading, decompressing
 * it and dropping CRs from CR LF line endings as rinex_open() would.
 */
static void open_input(const char *name)
{
    const char *program, *err;
    int res;

    in_base = strcmp(name, "-") ? rinex_mmap_stream(name) : rinex_stdin_stream();
    if (!in_base)
        fail("unable to open %s: %s", name, strerror(errno));
    in = in_base;
    res = in->advance(in, BLOCK_SIZE, 0);
    if (res)
        fail("unable to read %s: %s", name, strerror(res));

    program = rnx_decompressor(in);
    if (program)
    {
        err = rnx_decomp_stream(&in_own, in, program);
        if (err)
            fail("unable to decompress %s: %s", name, err);
        in = in_own;
        res = in->advance(in, BLOCK_SIZE, 0);
        if (res)
            fail("unable to read %s: %s", name, strerror(res));
    }

    if (rnx_has_crlf(in))
    {
        in_crlf = rnx_crlf_stream(in, 0);
        if (!in_crlf)
            fail("out of memory");
        in = in_crlf;
        res = in->advance(in, BLOCK_SIZE, 0);
        if (res)
            fail("unable to read %s: %s", name, strerror(res));
    }
    in_pos = 0;
}

static void close_input(void)
{
    if (in_crlf)
        in_crlf->destroy(in_crlf);
    if (in_own)
        in_own->destroy(in_own);
    in_base->destroy(in_base);
}

/** Read the next line (without its LF) into *p_text and *p_len.  The
 * text is valid until the next call.  Returns zero at end of input.
 */
static int next_line(const char **p_text, size_t *p_len)
{
    const char *nl;
    size_t avail, len;
    int res;

    while (1)
    {
        avail = in->size - in_pos;
        nl = memchr(in->buffer + in_pos, '\n', avail);
        if (nl)
        {
            len = nl - (in->buffer + in_pos);
            break;
        }
        if (in_eof)
        {
            if (avail == 0)
                return 0;
            len = avail;
            break;
        }

        /* Discard what we have used and try to read more. */
        res = in->advance(in, avail + BLOCK_SIZE, in_pos);
        if (res)
            fail("read error at line %ld: %s", line_no + 1, strerror(res));
        in_pos = 0;
        if (in->size <= avail)
            in_eof = 1;
    }

    *p_text = in->buffer + in_pos;
    *p_len = len;
    in_pos += len + (in_pos + len < in->size);
    ++line_no;
    return 1;
}

/* ---- Output ---- */

static void write_text(const char *text, size_t len)
{
    if (out && fwrite(text, 1, len, out) != len)
        fail("unable to write %s: %s", tmp_name ? tmp_name : "temporary file",
            strerror(errno));
}

/* ---- Header ---- */

static void append_header(const char *text, size_t len)
{
    header = xrealloc(header, header_len + len + 1);
    memcpy(header + header_len, text, len);
    header_len += len;
    header[header_len++] = '\n';
}

static void read_header(void)
{
    const char *text, *err;
    size_t len;
    int n_types = 0, ii;

    while (next_line(&text, &len))
    {
        append_header(text, len);
        if (line_no == 1)
        {
            if (len < 80 || memcmp(text + 60, "RINEX VERSION / TYPE", 20))
                fail("not a RINEX file");
            if (text[5] != '2' || text[6] != '.')
                fail("only RINEX version 2 is supported");
            if (text[20] != 'O')
                fail("not an observation file");
            continue;
        }
        if (len < 61)
            continue;
        if (!strncmp(text + 60, "# / TYPES OF OBSERV", 19))
        {
            if (!is_blank(text, 6))
            {
                if (!is_int_field(text, 6))
                    fail("bad # / TYPES OF OBSERV at line %ld", line_no);
                n_obs = int_field(text, 6);
                obs_kind = xrealloc(obs_kind, n_obs > 0 ? n_obs : 1);
            }
            for (ii = 0; ii < 9 && n_types < n_obs; ++ii, ++n_types)
            {
                char kind = text[10 + 6 * ii];

                const char *type = text + 10 + 6 * ii;

                obs_kind[n_types] = kind == 'C' || kind == 'P' ? 'C'
                    : kind == 'L' ? 'L' : 0;
                if (!memcmp(type, "L1", 2))
                    idx_l1 = n_types;
                else if (!memcmp(type, "C1", 2)
                    || (!memcmp(type, "P1", 2) && idx_c1 < 0))
                {
                    idx_c1 = n_types;
                }
            }
        }
        else if (!strncmp(text + 60, "END OF HEADER", 13))
        {
            break;
        }
    }

    if (n_obs <= 0 || n_types < n_obs)
        fail("missing or incomplete # / TYPES OF OBSERV");
    lines_per_sat = (n_obs + 4) / 5;
    write_text(header, header_len);

    err = rinex_open_records(&records, header, (int)header_len);
    if (err)
        fail("unable to use the file header: %s", err);
}

/* ---- Reading epochs ---- */

/** Check whether \a text (\a len bytes) looks like a RINEX 2 epoch line;
 * if so, return its time in seconds via *p_t, flag via *p_flag and
 * satellite (or record) count via *p_n.
 */
static int parse_epoch_line(
    const char *text,
    size_t len,
    double *p_t,
    char *p_flag,
    int *p_n
)
{
    static const int int_cols[] = { 1, 4, 7, 10, 13 };
    int fields[5], ii;
    long year;
    char sec[12], *end;
    double seconds;

    if (len < 32 || text[0] != ' ' || text[26] != ' ' || text[27] != ' ')
        return 0;

    /* Special event records (flags 2 to 5) may leave the time blank. */
    if (is_blank(text, 26) && text[28] >= '2' && text[28] <= '5'
        && is_int_field(text + 29, 3) && text[31] != ' ')
    {
        *p_t = NAN;
        *p_flag = text[28];
        *p_n = int_field(text + 29, 3);
        return 1;
    }

    for (ii = 0; ii < 5; ++ii)
    {
        if (text[int_cols[ii] - 1] != ' ' || text[int_cols[ii] + 1] < '0'
            || text[int_cols[ii] + 1] > '9'
            || !is_int_field(text + int_cols[ii], 2))
        {
            return 0;
        }
        fields[ii] = int_field(text + int_cols[ii], 2);
    }
    if (text[28] < '0' || text[28] > '6' || !is_int_field(text + 29, 3)
        || text[31] == ' ')
    {
        return 0;
    }
    memcpy(sec, text + 15, 11);
    sec[11] = '\0';
    /* Seconds are F11.7, so the period is in column 19. */
    if (sec[3] != '.')
        return 0;
    seconds = strtod(sec, &end);
    if (end != sec + 11 || seconds < 0 || seconds >= 61)
        return 0;
    if (fields[1] < 1 || fields[1] > 12 || fields[2] < 1 || fields[2] > 31
        || fields[3] > 23 || fields[4] > 59)
    {
        return 0;
    }

    year = fields[0] + (fields[0] < 80 ? 2000 : 1900);
    *p_t = days_from_civil(year, fields[1], fields[2]) * 86400.0
        + fields[3] * 3600.0 + fields[4] * 60.0 + seconds;
    *p_flag = text[28];
    *p_n = int_field(text + 29, 3);
    return 1;
}

/** Append the next input line to \a ep.  Returns zero at end of input. */
static int add_line(struct epoch *ep)
{
    const char *text;
    size_t len;

    if (!next_line(&text, &len))
        return 0;
    ep->text = xrealloc(ep->text, ep->len + len + 1);
    memcpy(ep->text + ep->len, text, len);
    ep->lines = xrealloc(ep->lines, (ep->n_lines + 1) * sizeof ep->lines[0]);
    ep->lines[ep->n_lines].start = ep->len;
    ep->lines[ep->n_lines].len = len;
    ep->n_lines++;
    ep->len += len;
    ep->text[ep->len++] = '\n';
    return 1;
}

static void free_epoch(struct epoch *ep)
{
    free(ep->text);
    free(ep->lines);
    free(ep->keys);
    free(ep->vals);
    free(ep->errmsg);
    free(ep);
}

/** Describe \a ep for diagnostics. */
static const char *epoch_name(const struct epoch *ep)
{
    static char name[32];

    memcpy(name, ep->text + 1, 26);
    name[26] = '\0';
    return name;
}

/** Number of satellite-list lines in an observation epoch of \a n. */
static int sat_list_lines(int n)
{
    return n > 12 ? (n + 11) / 12 : 1;
}

/** Text of line \a idx of \a ep, and its length. */
#define LINE_TEXT(EP, IDX) ((EP)->text + (EP)->lines[IDX].start)
#define LINE_LEN(EP, IDX) ((EP)->lines[IDX].len)

/** Ask the parser whether it accepts \a text; if so, and \a ep is
 * given, save the observations in \a ep.
 */
static int parser_accepts(const char *text, size_t len, struct epoch *ep)
{
    int ii, jj, n_sats;

    if (rinex_parse_record(records, text, (int)len) != RINEX_SUCCESS)
        return 0;
    if (!ep)
        return 1;

    n_sats = records->epoch.n_sats;
    ep->n_sats = n_sats;
    ep->keys = xrealloc(ep->keys, n_sats * sizeof ep->keys[0]);
    ep->vals = xrealloc(ep->vals, (size_t)n_sats * n_obs * sizeof ep->vals[0]);
    for (ii = 0; ii < n_sats; ++ii)
    {
        const struct rinex_sv_info *sv = &records->sats[ii];

        ep->keys[ii] = sat_key(sv->system, sv->number);
        for (jj = 0; jj < n_obs; ++jj)
        {
            int64_t value = records->obs[sv->obs_0 + jj];

            ep->vals[ii * n_obs + jj] = value == INT64_MIN ? NAN : value / 1000.0;
        }
    }
    return 1;
}

/** Index of the first line of satellite record \a ii in \a ep. */
static int record_line(const struct epoch *ep, int ii)
{
    return sat_list_lines(ep->n) + ii * lines_per_sat;
}

/** Copy the satellite ID of slot \a ii of \a ep into \a id. */
static void slot_id(const struct epoch *ep, int ii, char id[3])
{
    int line = ii / 12, jj;
    size_t col = 32 + 3 * (ii % 12);

    for (jj = 0; jj < 3; ++jj)
    {
        id[jj] = col + jj < LINE_LEN(ep, line)
            ? LINE_TEXT(ep, line)[col + jj] : ' ';
    }
}

/** Length of record line \a jj (0-based within a record) once blanks
 * after its last field are trimmed.
 */
static size_t field_len(int jj)
{
    return 16 * (n_obs - 5 * jj < 5 ? n_obs - 5 * jj : 5);
}

/** A growable text buffer. */
struct text_buf
{
    char *text;
    size_t len, alloc;
};

static void buf_add(struct text_buf *buf, const char *text, size_t len)
{
    if (buf->len + len > buf->alloc)
    {
        buf->alloc = (buf->len + len) * 2;
        buf->text = xrealloc(buf->text, buf->alloc);
    }
    memcpy(buf->text + buf->len, text, len);
    buf->len += len;
}

/** Build a version of observation epoch \a ep, listing the \a n_out
 * satellites \a ids (3 characters each) whose records are slots
 * \a slots of \a ep, into \a buf, keeping the receiver clock offset if
 * \a keep_clock.  Blanks after each record line's last field are
 * trimmed; returns zero if a line has other text there.
 */
static int build_epoch(
    const struct epoch *ep,
    int n_out,
    const char *ids,
    const int *slots,
    int keep_clock,
    struct text_buf *buf
)
{
    const char *first = LINE_TEXT(ep, 0);
    size_t first_len = LINE_LEN(ep, 0);
    char line[128];
    int ii, jj, in_line = 0, first_line = 1, ok = 1;

    buf->len = 0;
    memcpy(line, first, 29);
    snprintf(line + 29, sizeof line - 29, "%3d", n_out);
    for (ii = 0; ii <= n_out; ++ii)
    {
        if (ii == n_out || in_line == 12)
        {
            size_t len = 32 + 3 * in_line;

            /* The first line keeps any receiver clock offset. */
            if (keep_clock && first_line && first_len > 68 && first_len <= 80)
            {
                memset(line + len, ' ', 68 - len);
                memcpy(line + 68, first + 68, first_len - 68);
                len = first_len;
            }
            line[len++] = '\n';
            buf_add(buf, line, len);
            if (ii == n_out)
                break;
            memset(line, ' ', 32);
            in_line = 0;
            first_line = 0;
        }
        memcpy(line + 32 + 3 * in_line, ids + 3 * ii, 3);
        ++in_line;
    }

    for (ii = 0; ii < n_out; ++ii)
    {
        int first_rec = record_line(ep, slots[ii]);

        for (jj = 0; jj < lines_per_sat; ++jj)
        {
            const char *text = LINE_TEXT(ep, first_rec + jj);
            size_t len = LINE_LEN(ep, first_rec + jj), max = field_len(jj);

            if (len > max)
            {
                if (is_blank(text + max, len - max))
                    len = max;
                else
                    ok = 0;
            }
            buf_add(buf, text, len);
            buf_add(buf, "\n", 1);
        }
    }
    return ok;
}

/** Does epoch line \a ep have a receiver clock offset (columns 69-80)? */
static int has_clock(const struct epoch *ep)
{
    return LINE_LEN(ep, 0) > 68
        && !is_blank(LINE_TEXT(ep, 0) + 68, LINE_LEN(ep, 0) - 68);
}

/** Build a version of \a ep (as build_epoch() does) that the parser
 * accepts, dropping the receiver clock offset if the parser rejects it.
 * Returns 1 if accepted, 2 if accepted without the clock offset, or 0.
 * If \a acc is given and the parser accepts, the observations go there.
 */
static int build_accepted(
    const struct epoch *ep,
    int n_out,
    const char *ids,
    const int *slots,
    struct text_buf *buf,
    struct epoch *acc
)
{
    build_epoch(ep, n_out, ids, slots, 1, buf);
    if (parser_accepts(buf->text, buf->len, acc))
        return 1;
    if (!has_clock(ep))
        return 0;
    build_epoch(ep, n_out, ids, slots, 0, buf);
    return parser_accepts(buf->text, buf->len, acc) ? 2 : 0;
}

/** Rebuild \a ep's line table from its text. */
static void split_lines(struct epoch *ep)
{
    size_t pos = 0;

    ep->n_lines = 0;
    while (pos < ep->len)
    {
        const char *nl = memchr(ep->text + pos, '\n', ep->len - pos);
        size_t end = nl ? (size_t)(nl - ep->text) : ep->len;

        ep->lines = xrealloc(ep->lines, (ep->n_lines + 1) * sizeof ep->lines[0]);
        ep->lines[ep->n_lines].start = pos;
        ep->lines[ep->n_lines++].len = end - pos;
        pos = end + 1;
    }
}

/** Try to reformat rejected epoch \a ep (see the top of this file);
 * if the parser accepts the result, replace \a ep's text with it.
 */
static int reformat_epoch(struct epoch *ep)
{
    struct text_buf buf = { NULL, 0, 0 };
    char *ids = xrealloc(NULL, 3 * (ep->n ? ep->n : 1));
    int *slots = xrealloc(NULL, (ep->n ? ep->n : 1) * sizeof slots[0]);
    int ii, done = 0;

    for (ii = 0; ii < ep->n; ++ii)
    {
        char *id = ids + 3 * ii;

        slot_id(ep, ii, id);
        if (id[0] != '\0' && strchr("GRECJSI", id[0]) && id[1] == ' '
            && id[2] >= '1' && id[2] <= '9')
        {
            id[1] = '0';
        }
        slots[ii] = ii;
    }
    done = build_accepted(ep, ep->n, ids, slots, &buf, ep);
    if (done)
    {
        if (done == 2)
            ++n_clock_dropped;
        free(ep->text);
        ep->text = buf.text;
        ep->len = buf.len;
        split_lines(ep);
    }
    else
    {
        free(buf.text);
    }
    free(ids);
    free(slots);
    return done;
}

/** Read the next record.  Returns NULL at end of input. */
static struct epoch *read_epoch(void)
{
    struct epoch *ep;
    int ii, n_lines;

    ep = xrealloc(NULL, sizeof *ep);
    memset(ep, 0, sizeof *ep);
    if (!add_line(ep))
    {
        free_epoch(ep);
        return NULL;
    }
    if (is_blank(ep->text, LINE_LEN(ep, 0)))
    {
        /* Allow (and drop) blank lines only at the end of the file. */
        long blank_line = line_no;

        while (1)
        {
            ep->len = 0;
            ep->n_lines = 0;
            if (!add_line(ep))
            {
                free_epoch(ep);
                return NULL;
            }
            if (!is_blank(ep->text, LINE_LEN(ep, 0)))
                fail("unexpected blank line at line %ld", blank_line);
        }
    }
    if (!parse_epoch_line(ep->text, LINE_LEN(ep, 0), &ep->t, &ep->flag, &ep->n))
        fail("expected an epoch at line %ld", line_no);

    if (ep->flag >= '2' && ep->flag <= '5')
    {
        /* Special events: copy them unchanged. */
        for (ii = 0; ii < ep->n; ++ii)
        {
            if (!add_line(ep))
                fail("truncated event record at %s", epoch_name(ep));
        }
        ep->kind = EP_OTHER;
        return ep;
    }

    n_lines = sat_list_lines(ep->n) - 1 + ep->n * lines_per_sat;
    for (ii = 0; ii < n_lines; ++ii)
    {
        double t2;
        char flag2;
        int n2;

        if (!add_line(ep))
            fail("truncated epoch at %s", epoch_name(ep));
        if (ep->n_lines <= sat_list_lines(ep->n))
        {
            if (!is_blank(LINE_TEXT(ep, ep->n_lines - 1),
                    LINE_LEN(ep, ep->n_lines - 1) < 32
                    ? LINE_LEN(ep, ep->n_lines - 1) : 32))
            {
                fail("bad satellite list continuation at line %ld", line_no);
            }
        }
        else if (parse_epoch_line(LINE_TEXT(ep, ep->n_lines - 1),
                LINE_LEN(ep, ep->n_lines - 1), &t2, &flag2, &n2))
        {
            fail("epoch line at line %ld, inside records for epoch %s",
                line_no, epoch_name(ep));
        }
    }

    if (ep->flag == '6')
    {
        /* Cycle slip records: copy them unchanged. */
        ep->kind = EP_OTHER;
        return ep;
    }

    ++n_epochs;
    if (parser_accepts(ep->text, ep->len, ep))
    {
        ep->kind = EP_ACCEPTED;
        return ep;
    }
    ep->errmsg = strdup(records->errmsg);
    ++n_rejected;
    if (n_rejected > max_bad_epochs)
        fail("too many epochs need repair (more than %ld)", max_bad_epochs);
    ii = reformat_epoch(ep);
    if (ii)
    {
        ++n_reformatted;
        ep->reformatted = ii;
        ep->kind = EP_ACCEPTED;
        return ep;
    }
    ep->kind = EP_REJECTED;
    return ep;
}

/* ---- Tracks ---- */

/** Add observations \a vals at time \a t to the track of \a key. */
static void track_add(int key, double t, const double *vals)
{
    struct track *tr = &tracks[key];
    int jj;

    /* An epoch at the same time (such as hh:mm:60 and hh:mm+1:00)
     * replaces the last one, so interpolation has distinct times.
     */
    if (tr->count > 0 && tr->t[tr->count - 1] == t)
        --tr->count;
    if (tr->count == MAX_ANCHORS)
    {
        double *oldest = tr->vals[0];

        for (jj = 1; jj < MAX_ANCHORS; ++jj)
        {
            tr->t[jj - 1] = tr->t[jj];
            tr->vals[jj - 1] = tr->vals[jj];
        }
        tr->vals[MAX_ANCHORS - 1] = oldest;
        --tr->count;
    }
    if (!tr->vals[tr->count])
        tr->vals[tr->count] = xrealloc(NULL, n_obs * sizeof(double));
    tr->t[tr->count] = t;
    memcpy(tr->vals[tr->count], vals, n_obs * sizeof(double));
    ++tr->count;
}

/* ---- Repairing rejected epochs ---- */

/** Read observation \a idx of the record starting at line \a first of
 * \a ep into *p_value (NAN if blank).  Returns zero if the field does
 * not follow the rules that the RINEX parser (rnx_parse_obs() in
 * parse_std.c) applies: an F14.3 value (blanks, an optional minus and
 * digits in the first 10 columns, '.' in the 11th and digits in the
 * next three) or blanks, followed by an LLI and an SSI that are each a
 * blank or a digit.  A field cut short by the end of the line is padded
 * with blanks.
 */
static int get_obs(const struct epoch *ep, int first, int idx, double *p_value)
{
    const char *text = LINE_TEXT(ep, first + idx / 5);
    size_t len = LINE_LEN(ep, first + idx / 5), col = 16 * (idx % 5);
    char field[17];
    int kk;

    *p_value = NAN;
    if (col >= len)
        return 1;
    memset(field, ' ', 16);
    memcpy(field, text + col, len - col < 16 ? len - col : 16);
    field[16] = '\0';
    for (kk = 14; kk < 16; ++kk)
    {
        if (field[kk] != ' ' && !isdigit((unsigned char)field[kk]))
            return 0;
    }
    if (is_blank(field, 14))
        return 1;

    for (kk = 0; kk < 10 && field[kk] == ' '; ++kk)
        ;
    if (kk < 10 && field[kk] == '-')
        ++kk;
    for (; kk < 10 && isdigit((unsigned char)field[kk]); ++kk)
        ;
    if (kk != 10 || field[10] != '.')
        return 0;
    for (kk = 11; kk < 14; ++kk)
    {
        if (!isdigit((unsigned char)field[kk]))
            return 0;
    }
    field[14] = '\0';
    *p_value = strtod(field, NULL);
    return 1;
}

/** Read record \a ii of rejected epoch \a ep into \a rw. */
static void read_row(const struct epoch *ep, int ii, struct row *rw)
{
    int jj;

    slot_id(ep, ii, rw->id);
    rw->first_line = record_line(ep, ii);
    rw->usable = 1;
    rw->blank = 1;
    for (jj = 0; jj < lines_per_sat; ++jj)
    {
        const char *text = LINE_TEXT(ep, rw->first_line + jj);
        size_t len = LINE_LEN(ep, rw->first_line + jj), max = field_len(jj);

        if (!is_blank(text, len))
            rw->blank = 0;
        if (len > max && !is_blank(text + max, len - max))
            rw->usable = 0;
    }
    rw->vals = xrealloc(NULL, n_obs * sizeof rw->vals[0]);
    for (jj = 0; jj < n_obs; ++jj)
    {
        if (!get_obs(ep, rw->first_line, jj, &rw->vals[jj]))
            rw->usable = 0;
    }
    if (rw->blank)
        rw->usable = 0;
    rw->match = -1;
    rw->keep = 0;
}

/** anchors holds the accepted observations of one satellite around a
 * rejected epoch.
 */
struct anchors
{
    int count;
    double t[2 * MAX_ANCHORS];
    const double *vals[2 * MAX_ANCHORS];
};

/** Collect anchors for every satellite around front-of-queue rejected
 * epoch \a ep, into \a anc (indexed by key).  Returns the number of
 * anchors collected.
 */
static int collect_anchors(const struct epoch *ep, struct anchors *anc)
{
    int key, ii, jj, n_used = 0;

    for (key = 0; key < N_KEYS; ++key)
    {
        const struct track *tr = &tracks[key];

        anc[key].count = 0;
        for (ii = 0; ii < tr->count; ++ii)
        {
            if (ep->t - tr->t[ii] <= MAX_ANCHOR_DT)
            {
                anc[key].t[anc[key].count] = tr->t[ii];
                anc[key].vals[anc[key].count++] = tr->vals[ii];
                ++n_used;
            }
        }
    }
    for (ii = 0; ii < n_pending; ++ii)
    {
        const struct epoch *aft = pending[ii];

        if (aft->kind != EP_ACCEPTED)
            continue;
        if (aft->t - ep->t > MAX_ANCHOR_DT)
            break;
        for (jj = 0; jj < aft->n_sats; ++jj)
        {
            struct anchors *an = &anc[aft->keys[jj]];
            int n_after = 0, kk;

            for (kk = 0; kk < an->count; ++kk)
                n_after += an->t[kk] > ep->t;
            if (n_after < MAX_ANCHORS)
            {
                an->t[an->count] = aft->t;
                an->vals[an->count++] = aft->vals + jj * n_obs;
                ++n_used;
            }
        }
    }
    return n_used;
}

/** Interpolate observation \a idx of anchors \a an at time \a t.
 *
 * Lagrange interpolation through the n_pts anchors nearest \a t has an
 * error of at most RANGE_SCALE * RANGE_RATE^n_pts / n_pts! times the
 * product of the anchors' distances from \a t, and amplifies their
 * noise by the norm of the Lagrange weights.  More anchors shrink the
 * first term (which matters at 15 or 30 s intervals) but grow the
 * second (which matters when extrapolating), so this uses whichever
 * n_pts, from 2 up, minimizes their sum, ignoring any whose error bound
 * exceeds MAX_PRED_ERR.
 *
 * Returns NAN if no n_pts qualifies; else sets *p_tol to that sum (in
 * the observation's units, taking a phase as meters over
 * MIN_WAVELENGTH), to add to the base tolerance.
 */
static double interpolate(const struct anchors *an, int idx, double t,
    double *p_tol)
{
    double ts[2 * MAX_ANCHORS], vs[2 * MAX_ANCHORS], best = NAN, best_tol = 0;
    int ii, jj, n_pts = 0, n_use;

    for (ii = 0; ii < an->count; ++ii)
    {
        if (isnan(an->vals[ii][idx]))
            continue;
        for (jj = 0; jj < n_pts && ts[jj] != an->t[ii]; ++jj)
            ;
        if (jj < n_pts)
            continue;  /* two anchors at one time: use the first */

        /* Insert, keeping the anchors sorted by distance from t. */
        for (jj = n_pts; jj > 0 && fabs(ts[jj - 1] - t) > fabs(an->t[ii] - t);
            --jj)
        {
            ts[jj] = ts[jj - 1];
            vs[jj] = vs[jj - 1];
        }
        ts[jj] = an->t[ii];
        vs[jj] = an->vals[ii][idx];
        ++n_pts;
    }

    for (n_use = 2; n_use <= n_pts; ++n_use)
    {
        double value = 0.0, weights = 0.0, bound = RANGE_SCALE, tol;

        for (ii = 0; ii < n_use; ++ii)
        {
            double weight = 1.0;

            for (jj = 0; jj < n_use; ++jj)
            {
                if (jj != ii)
                    weight *= (t - ts[jj]) / (ts[ii] - ts[jj]);
            }
            value += weight * vs[ii];
            weights += weight * weight;
            bound *= RANGE_RATE * fabs(t - ts[ii]) / (ii + 1);
        }
        if (bound > MAX_PRED_ERR)
            continue;
        tol = obs_kind[idx] == 'L'
            ? bound / MIN_WAVELENGTH + PHASE_NOISE * sqrt(weights)
            : bound + CODE_NOISE * sqrt(weights);
        if (isnan(best) || tol < best_tol)
        {
            best = value;
            best_tol = tol;
        }
    }
    *p_tol = best_tol;
    return best;
}

/** Could row \a rw belong to satellite \a key, judging by its L1/C1
 * ratio?  (GPS, Galileo, QZSS, SBAS and BeiDou B1C use 1575.42 MHz;
 * GLONASS 1602 + k * 0.5625 MHz for k from -7 to 6; BeiDou B1I 1561.098
 * MHz.)  A row without both, or a system not listed, can belong to any.
 *
 * This assumes that the receiver starts each carrier phase near the
 * pseudorange (in cycles), as Trimble receivers (via teqc) do.  For a
 * receiver whose phases start near zero, every record would fail this
 * test and be dropped: data would be lost, but none mislabelled.
 */
static int system_fits(const struct row *rw, int key)
{
    const double l1 = 1575.42e6 / SPEED_OF_LIGHT;
    const double r_lo = 1598.0625e6 / SPEED_OF_LIGHT;
    const double r_hi = 1605.375e6 / SPEED_OF_LIGHT;
    const double b1i = 1561.098e6 / SPEED_OF_LIGHT;
    double ratio;

    if (idx_l1 < 0 || idx_c1 < 0 || isnan(rw->vals[idx_l1])
        || isnan(rw->vals[idx_c1]) || rw->vals[idx_c1] == 0)
    {
        return 1;
    }
    ratio = rw->vals[idx_l1] / rw->vals[idx_c1];
    switch ('@' + key / 100)
    {
    case 'G': case 'E': case 'J': case 'S':
        return fabs(ratio - l1) <= RATIO_MARGIN;
    case 'R':
        return ratio >= r_lo - RATIO_MARGIN && ratio <= r_hi + RATIO_MARGIN;
    case 'C':
        return fabs(ratio - l1) <= RATIO_MARGIN
            || fabs(ratio - b1i) <= RATIO_MARGIN;
    default:
        return 1;
    }
}

/** Does row \a rw match the satellite \a key, with anchors \a an, at
 * time \a t?
 */
static int row_matches(const struct row *rw, int key, const struct anchors *an,
    double t)
{
    int jj, n_code = 0;

    if (!system_fits(rw, key))
        return 0;

    for (jj = 0; jj < n_obs; ++jj)
    {
        double pred, tol;

        if (!obs_kind[jj] || isnan(rw->vals[jj]))
            continue;
        pred = interpolate(an, jj, t, &tol);
        if (isnan(pred))
            continue;
        if (fabs(rw->vals[jj] - pred)
            > tol + (obs_kind[jj] == 'C' ? CODE_TOL : PHASE_TOL))
        {
            return 0;
        }
        n_code += obs_kind[jj] == 'C';
    }
    return n_code > 0;
}

/** Repair front-of-queue rejected epoch \a ep, and write the result. */
static void repair_epoch(struct epoch *ep)
{
    static struct anchors anc[N_KEYS];
    struct text_buf buf = { NULL, 0, 0 };
    struct row *rows;
    char *ids;
    int *slots, ii, jj, key, n_out = 0, res;

    if (!collect_anchors(ep, anc))
    {
        fail("epoch %s is rejected (%s), and there is no good epoch within"
            " %.0f s to repair it from", epoch_name(ep), ep->errmsg,
            MAX_ANCHOR_DT);
    }

    rows = xrealloc(NULL, (ep->n ? ep->n : 1) * sizeof rows[0]);
    for (ii = 0; ii < ep->n; ++ii)
    {
        struct row *rw = &rows[ii];

        read_row(ep, ii, rw);
        if (!rw->usable)
            continue;
        for (key = 0; key < N_KEYS; ++key)
        {
            if (anc[key].count < 2 || !row_matches(rw, key, &anc[key], ep->t))
                continue;
            if (rw->match >= 0)
            {
                rw->match_keys[0] = rw->match;
                rw->match_keys[1] = key;
            }
            rw->match = rw->match == -1 ? key : -2;
        }
    }

    /* Keep rows that match exactly one satellite; fail if a row matches
     * more than one, or two rows match the same one.
     */
    for (ii = 0; ii < ep->n; ++ii)
    {
        char id1[3], id2[3], sh1[4], sh2[4];

        if (rows[ii].match == -2)
        {
            key_id(rows[ii].match_keys[0], id1);
            key_id(rows[ii].match_keys[1], id2);
            fail("epoch %s: record %s matches both %.3s and %.3s (and"
                " perhaps more); unable to repair unambiguously",
                epoch_name(ep), show_id(rows[ii].id, sh1), id1, id2);
        }
        rows[ii].keep = rows[ii].match >= 0;
        for (jj = ii + 1; jj < ep->n && rows[ii].keep; ++jj)
        {
            if (rows[jj].match == rows[ii].match)
            {
                key_id(rows[ii].match, id1);
                fail("epoch %s: records %s and %s both match %.3s; unable"
                    " to repair unambiguously", epoch_name(ep),
                    show_id(rows[ii].id, sh1), show_id(rows[jj].id, sh2), id1);
            }
        }
    }

    ids = xrealloc(NULL, 3 * (ep->n ? ep->n : 1));
    slots = xrealloc(NULL, (ep->n ? ep->n : 1) * sizeof slots[0]);
    if (verbose)
        fprintf(stderr, "%s: epoch %s: %s;", argv0, epoch_name(ep), ep->errmsg);
    for (ii = 0; ii < ep->n; ++ii)
    {
        struct row *rw = &rows[ii];
        char id[3], shown[4];

        if (rw->keep)
        {
            key_id(rw->match, id);
            if (memcmp(id, rw->id, 3))
            {
                ++n_relabelled;
                if (verbose)
                    fprintf(stderr, " %s->%.3s", show_id(rw->id, shown), id);
            }
            memcpy(ids + 3 * n_out, id, 3);
            slots[n_out++] = ii;
        }
        else if (rw->blank)
        {
            ++n_blank_rows;
            if (verbose)
                fprintf(stderr, " %s(blank)", show_id(rw->id, shown));
        }
        else
        {
            ++n_dropped_rows;
            if (verbose)
            {
                fprintf(stderr, " %s(%s)", show_id(rw->id, shown), !rw->usable
                    ? "unparseable" : "no match");
            }
        }
    }
    if (verbose)
        fprintf(stderr, n_out ? "\n" : " (epoch dropped)\n");

    if (n_out == 0)
        ++n_dropped_epochs;
    else
    {
        res = build_accepted(ep, n_out, ids, slots, &buf, NULL);
        if (!res)
        {
            fail("internal error: repaired epoch %s is rejected: %s",
                epoch_name(ep), records->errmsg);
        }
        if (res == 2)
        {
            ++n_clock_dropped;
            if (verbose)
            {
                fprintf(stderr, "%s: epoch %s: clock offset dropped\n",
                    argv0, epoch_name(ep));
            }
        }
        write_text(buf.text, buf.len);
        for (ii = 0; ii < ep->n; ++ii)
        {
            if (rows[ii].keep)
                track_add(rows[ii].match, ep->t, rows[ii].vals);
        }
    }
    for (ii = 0; ii < ep->n; ++ii)
        free(rows[ii].vals);
    free(buf.text);
    free(ids);
    free(slots);
    free(rows);
}

/* ---- Main loop ---- */

/** Write accepted or other record \a ep, extending tracks. */
static void emit_epoch(struct epoch *ep)
{
    int ii;

    if (ep->reformatted && verbose)
    {
        fprintf(stderr, "%s: epoch %s: %s; reformatted%s\n", argv0,
            epoch_name(ep), ep->errmsg, ep->reformatted == 2
            ? " (clock offset dropped)" : "");
    }
    write_text(ep->text, ep->len);
    if (ep->kind != EP_ACCEPTED)
        return;
    for (ii = 0; ii < ep->n_sats; ++ii)
        track_add(ep->keys[ii], ep->t, ep->vals + ii * n_obs);
}

/** Can front-of-queue rejected epoch \a ep be repaired yet: are there
 * MAX_ANCHORS accepted epochs after it, or has the queue moved more
 * than MAX_ANCHOR_DT past it?
 */
static int ready(const struct epoch *ep)
{
    int ii, n_after = 0;

    for (ii = 1; ii < n_pending; ++ii)
    {
        if (pending[ii]->kind == EP_ACCEPTED)
            ++n_after;
        if (!isnan(pending[ii]->t) && pending[ii]->t - ep->t > MAX_ANCHOR_DT)
            return 1;
    }
    return n_after >= MAX_ANCHORS;
}

/** Write pending records, in order, as far as possible. */
static void drain(int at_eof)
{
    while (n_pending > 0)
    {
        struct epoch *ep = pending[0];

        if (ep->kind == EP_REJECTED)
        {
            if (!at_eof && !ready(ep))
                return;
            repair_epoch(ep);
        }
        else
        {
            emit_epoch(ep);
        }
        free_epoch(ep);
        memmove(pending, pending + 1, --n_pending * sizeof pending[0]);
    }
}

static void process_epochs(void)
{
    struct epoch *ep;

    while ((ep = read_epoch()) != NULL)
    {
        if (n_pending == pending_alloc)
        {
            pending_alloc = pending_alloc ? 2 * pending_alloc : 64;
            pending = xrealloc(pending, pending_alloc * sizeof pending[0]);
        }
        pending[n_pending++] = ep;
        drain(0);
    }
    drain(1);
}

static void usage(void)
{
    fprintf(stderr,
        "Usage: %s [-n] [-v] [--max-bad=N] infile [outfile]\n"
        "Repairs the epochs of a RINEX 2 observation file (possibly\n"
        "compressed) that the RINEX parser rejects, writing RINEX text to\n"
        "outfile (default standard output).\n"
        "  -n           check only; write no output\n"
        "  -v           describe each repaired epoch\n"
        "  --max-bad=N  fail if more than N epochs need repair (default %ld)\n"
        "Exit status is 0 after repairs, 1 on error, or 2 if no epoch\n"
        "needed repair.\n",
        argv0, max_bad_epochs);
    exit(EXIT_FAILURE);
}

int main(int argc, char *argv[])
{
    const char *in_name;
    int ii;

    for (ii = 1; ii < argc && argv[ii][0] == '-' && argv[ii][1]; ++ii)
    {
        if (!strcmp(argv[ii], "--"))
        {
            ++ii;
            break;
        }
        else if (!strcmp(argv[ii], "-n"))
            check_only = 1;
        else if (!strcmp(argv[ii], "-v"))
            verbose = 1;
        else if (!strncmp(argv[ii], "--max-bad=", 10))
        {
            char *end;

            max_bad_epochs = strtol(argv[ii] + 10, &end, 10);
            if (*end || end == argv[ii] + 10 || max_bad_epochs < 0)
                usage();
        }
        else
            usage();
    }
    if (ii >= argc || argc - ii > 2)
        usage();
    in_name = argv[ii];
    out_name = ii + 1 < argc ? argv[ii + 1] : "-";

    /* Refuse to write over the input (by any name). */
    if (!check_only && strcmp(out_name, "-"))
    {
        struct stat in_st, out_st;
        int res;

        res = strcmp(in_name, "-") ? stat(in_name, &in_st)
            : fstat(STDIN_FILENO, &in_st);
        if (!res && !stat(out_name, &out_st) && in_st.st_dev == out_st.st_dev
            && in_st.st_ino == out_st.st_ino)
        {
            fail("output %s is the same file as input %s", out_name, in_name);
        }
    }

    open_input(in_name);
    if (!check_only)
    {
        if (!strcmp(out_name, "-"))
        {
            out = tmpfile();
            if (!out)
                fail("unable to create a temporary file: %s", strerror(errno));
        }
        else
        {
            int fd;

            tmp_name = xrealloc(NULL, strlen(out_name) + 8);
            sprintf(tmp_name, "%s.XXXXXX", out_name);
            fd = mkstemp(tmp_name);
            if (fd < 0)
            {
                fprintf(stderr, "%s: unable to create %s: %s\n", argv0,
                    tmp_name, strerror(errno));
                return EXIT_FAILURE;
            }
            out = fdopen(fd, "w");
            if (!out)
            {
                close(fd);
                fail("unable to write %s: %s", tmp_name, strerror(errno));
            }
        }
    }

    read_header();
    process_epochs();
    close_input();
    records->destroy(records);

    fprintf(stderr, "%s: %s: %ld of %ld epochs repaired (%ld reformatted,"
        " %ld dropped); %ld records relabelled, %ld dropped, %ld blank"
        " removed", argv0, in_name, n_rejected, n_epochs, n_reformatted,
        n_dropped_epochs, n_relabelled, n_dropped_rows, n_blank_rows);
    if (n_clock_dropped)
        fprintf(stderr, "; %ld clock offsets dropped", n_clock_dropped);
    fputc('\n', stderr);
    if (n_rejected == 0)
    {
        if (out)
            fclose(out);
        if (tmp_name)
            unlink(tmp_name);
        return EXIT_NOTHING_TO_DO;
    }
    if (out && fflush(out))
        fail("unable to write %s: %s", out_name, strerror(errno));
    if (tmp_name)
    {
        struct stat st;
        mode_t mode;

        /* Keep an existing output's mode; else honor the umask. */
        if (!stat(out_name, &st))
            mode = st.st_mode & 07777;
        else
        {
            mode = umask(0);
            umask(mode);
            mode = 0666 & ~mode;
        }
        if (fchmod(fileno(out), mode))
            fail("unable to set mode of %s: %s", tmp_name, strerror(errno));
        if (fclose(out))
        {
            out = NULL;
            fail("unable to write %s: %s", out_name, strerror(errno));
        }
        out = NULL;
        if (rename(tmp_name, out_name))
            fail("unable to rename %s to %s: %s", tmp_name, out_name,
                strerror(errno));
    }
    else if (out)
    {
        char buf[65536];
        size_t nbr;

        rewind(out);
        while ((nbr = fread(buf, 1, sizeof buf, out)) > 0)
        {
            if (fwrite(buf, 1, nbr, stdout) != nbr)
                fail("unable to write standard output: %s", strerror(errno));
        }
        if (ferror(out))
            fail("unable to read temporary file: %s", strerror(errno));
        if (fflush(stdout))
            fail("unable to write standard output: %s", strerror(errno));
    }
    return EXIT_SUCCESS;
}
