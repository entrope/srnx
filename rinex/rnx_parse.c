/** rinex_parse.c - RINEX parsing utilities.
 * Copyright 2020-2021 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rnx_priv.h"

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/** rnx_ensure_sats ensures that \a p has enough capacity to hold
 * \a p->base.epoch.n_sats satellites of data.
 */
rinex_error_t rnx_ensure_sats(struct rnx_v234_parser *p)
{
    if (p->sats_alloc < p->base.epoch.n_sats)
    {
        void *new_ptr;
        size_t new_len;
        int new_count;

        /* How many slots do we want to have? */
        new_count = p->sats_alloc ? p->sats_alloc : p->base.epoch.n_sats;
        while (new_count < p->base.epoch.n_sats)
        {
            new_count *= 2;
        }
        if ((size_t)new_count > SIZE_MAX / sizeof(p->base.sats[0]))
        {
            rnx_errorf(&p->base, "overflow to ensure %d sats", new_count);
            return RINEX_ERR_BAD_FORMAT;
        }

        /* (Re-)Allocate the array. */
        new_len = new_count * sizeof(p->base.sats[0]);
        new_ptr = realloc(p->base.sats, new_len);
        if (!new_ptr)
        {
            rnx_errorf(&p->base, "allocation failed for satellite array of length %d", new_count);
            return RINEX_ERR_SYSTEM;
        }

        /* Write back the new array. */
        p->base.sats = new_ptr;
        p->sats_alloc = new_count;
    }

    return RINEX_SUCCESS;
}

RNX_RESOLVE(rinex_error_t, read_v2_observations,
    (struct rnx_v234_parser *p, const char *epoch, const char *obs),
    (p, epoch, obs),
    avx2, neon)

/* Doc comment in rnx_priv.h */
int rnx_v2_parse_time(struct rnx_v234_parser *p, const char *line)
{
    int64_t i64;
    int yy, mm, dd, hh, min, n_sats;

    i64 = 0;
    yy = mm = dd = hh = min = n_sats = 0;
    p->base.epoch.flag = line[28];
    if (line[28] < '0' || line[28] > '6'
        || parse_uint(&yy, line+1, 2) || parse_uint(&mm, line+4, 2)
        || parse_uint(&dd, line+7, 2) || parse_uint(&hh, line+10, 2)
        || parse_uint(&min, line+13, 2) || parse_uint(&n_sats, line+29, 3)
        || parse_fixed(&i64, line+15, 11, 7))
    {
        if (line[28] < '2' || line[28] == '6')
        {
            rnx_errorf(&p->base, "failed to parse epoch header line: %.32s", line);
            return RINEX_ERR_BAD_FORMAT;
        }
    }
    yy += (yy < 80) ? 2000 : 1900;
    p->base.epoch.yyyy_mm_dd = (yy * 100 + mm) * 100 + dd;
    p->base.epoch.hh_mm = hh * 100 + min;
    p->base.epoch.sec_e7 = i64;
    p->base.epoch.n_sats = n_sats;
    return 0;
}

/** Sets the RINEX 2 observation count \a value for every satellite system
 * of \a p.  Some files list 'G' on their first line but have
 * observations for multiple satellite systems.
 */
static void rnx_v2_set_n_obs(struct rnx_v234_parser *p, int value)
{
    p->base.n_obs[' ' & 31] = value;
    p->base.n_obs['C' & 31] = value;
    p->base.n_obs['E' & 31] = value;
    p->base.n_obs['G' & 31] = value;
    p->base.n_obs['J' & 31] = value;
    p->base.n_obs['R' & 31] = value;
    p->base.n_obs['S' & 31] = value;
}

/* Doc comment in rnx_priv.h. */
rinex_error_t rnx_event_obs_types(struct rnx_v234_parser *p)
{
    static const char v2_label[] = "# / TYPES OF OBSERV";
    static const char v3_label[] = "SYS / # / OBS TYPES";
    const char *line = p->base.buffer, *eol;
    const char *end = p->base.buffer + p->base.buffer_len;
    int value;

    for (; line < end; line = eol + 1)
    {
        eol = memchr(line, '\n', end - line);
        if (!eol)
            eol = end;
        if (eol - line < 60 + (int)sizeof v2_label - 1)
            continue;

        /* As CRX2RNX does, a count in a record's first line replaces the
         * observation count (for every system in RINEX 2, or for the
         * system named in column 1 for RINEX 3 and 4). */
        if (!memcmp(line + 60, v2_label, sizeof v2_label - 1) && line[5] != ' ')
        {
            if (parse_uint(&value, line, 6) || value < 1 || value > UCHAR_MAX)
            {
                rnx_errorf(&p->base, "invalid observation count in event: %.6s", line);
                return RINEX_ERR_BAD_FORMAT;
            }
            rnx_v2_set_n_obs(p, value);
        }
        else if (!memcmp(line + 60, v3_label, sizeof v3_label - 1) && line[0] != ' ')
        {
            if (parse_uint(&value, line + 3, 3) || value < 1 || value > UCHAR_MAX)
            {
                rnx_errorf(&p->base, "invalid observation count in event: %.6s", line);
                return RINEX_ERR_BAD_FORMAT;
            }
            p->base.n_obs[line[0] & 31] = value;
        }
    }

    return RINEX_SUCCESS;
}

/* Doc comment in rnx_priv.h. */
rinex_error_t rnx_read_v2(struct rinex_parser *p_)
{
    struct rnx_v234_parser *p = (struct rnx_v234_parser *)p_;
    int res;

    /* Make sure we have an epoch to parse. */
    res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, 1);
    if (res <= RINEX_EOF)
    {
        return res;
    }
    return rnx_v2_read_record(p, res);
}

/* Doc comment in rnx_priv.h. */
rinex_error_t rnx_v2_read_record(struct rnx_v234_parser *p, int res)
{
    struct rinex_parser *p_ = &p->base;
    const char *line;
    rinex_error_t err;
    int nn, n_sats, body_ofs, line_len;

    line = p->base.stream->buffer + p->parse_ofs;
    if ((uint64_t)res < p->parse_ofs + 33)
    {
        rnx_errorf(p_, "epoch header line too short: %.*s", res - p->parse_ofs, line);
        p->parse_ofs = res;
        return RINEX_ERR_BAD_FORMAT;
    }
    line_len = res - 1 - p->parse_ofs;

    /* Parse the timestamp, epoch flag and "number of satellites" field. */
    res = rnx_v2_parse_time(p, line);
    if (res < 0)
    {
        p->parse_ofs += line_len + 1;
        return res;
    }

    /* Is there a receiver clock offset? */
    if (line_len <= 68)
    {
        p->base.epoch.clock_offset = 0;
    }
    else if (line_len > 70)
    {
        if (parse_fixed(&p->base.epoch.clock_offset, line+68, line_len-68, line_len-71))
        {
            rnx_errorf(p_, "failed to parse clock offset: %.*s", line_len, line);
            p->parse_ofs += line_len + 1;
            return RINEX_ERR_BAD_FORMAT;
        }
        p->base.epoch.clock_offset *= 1000;
    }
    else
    {
        rnx_errorf(p_, "clock offset has bad format: %.*s", line_len, line);
        p->parse_ofs += line_len + 1;
        return RINEX_ERR_BAD_FORMAT;
    }

    /* Is it a set of observations or a special event? */
    n_sats = p->base.epoch.n_sats;
    switch (p->base.epoch.flag)
    {
    case '0': case '1': case '6':
        /* Get enough data. */
        nn = (p->base.n_obs[0] + 4) / 5; /* How many lines per satellite? */
        body_ofs = 0;
        /* The epoch line lists up to 12 satellites, then continuation
         * lines list 12 more each; with no satellites it is still one
         * line. */
        res = rnx_get_newlines(p_, &p->parse_ofs, &body_ofs,
            n_sats > 12 ? (n_sats + 11) / 12 : 1, n_sats * nn);
        if (res <= RINEX_EOF)
        {
            if (res == RINEX_EOF)
            {
                p->parse_ofs = p->base.stream->size;
                res = RINEX_ERR_BAD_FORMAT;
            }
            else
            {
                p->parse_ofs += line_len + 1;
            }
            return res;
        }
        line = p->base.stream->buffer + p->parse_ofs;
        p->parse_ofs = res;

        err = rnx_ensure_sats(p);
        if (err != RINEX_SUCCESS)
        {
            return err;
        }
        return rnx_read_v2_observations(p, line,
            p->base.stream->buffer + body_ofs);

    case '2': case '3': case '4': case '5':
        /* Get the data. */
        res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, n_sats + 1);
        if (res <= 0)
        {
            if (res == RINEX_EOF)
            {
                res = RINEX_ERR_BAD_FORMAT;
            }
            p->parse_ofs += line_len + 1;
            err = res;
        }
        else
        {
            err = rnx_copy_text(p, res);
            p->parse_ofs = res;
            if (err == RINEX_SUCCESS)
                err = rnx_event_obs_types(p);
        }

        /* and we are done */
        return err;
    }

    rnx_errorf(p_, "logic failure in rnx_read_v2 for epoch flag '\\x%02x' (%c)",
        p->base.epoch.flag, p->base.epoch.flag);
    assert(0 && "logic failure in rnx_read_v2");
    return RINEX_ERR_BAD_FORMAT;
}

RNX_RESOLVE(rinex_error_t, read_v34_observations,
    (struct rnx_v234_parser *p, const char obs[]),
    (p, obs),
    avx2, neon)

/* Doc comment in rnx_priv.h. */
int rnx_v34_parse_time(struct rinex_epoch *epoch, const char *line)
{
    int64_t i64;
    int yy, mm, dd, hh, min, ii;

    epoch->has_ps = 0;
    epoch->sec_ps = 0;

    /* Special events (flags 2-5) may leave the date and time blank. */
    if (line[31] >= '2' && line[31] <= '5')
    {
        for (ii = 1; ii < 29 && line[ii] == ' '; ++ii)
        {
            /* no operation */
        }
        if (ii == 29)
        {
            epoch->yyyy_mm_dd = 0;
            epoch->hh_mm = 0;
            epoch->sec_e7 = 0;
            return 0;
        }
    }

    if (parse_uint(&yy, line+2, 4) || parse_uint(&mm, line+7, 2)
        || parse_uint(&dd, line+10, 2) || parse_uint(&hh, line+13, 2)
        || parse_uint(&min, line+16, 2) || parse_fixed(&i64, line+18, 11, 7))
    {
        return RINEX_ERR_BAD_FORMAT;
    }
    epoch->yyyy_mm_dd = (yy * 100 + mm) * 100 + dd;
    epoch->hh_mm = hh * 100 + min;
    epoch->sec_e7 = i64;
    return 0;
}

/* Doc comment in rnx_priv.h. */
int rnx_v34_parse_ps(struct rinex_epoch *epoch, const char *field, int len)
{
    int ii, ps;

    epoch->has_ps = 0;
    epoch->sec_ps = 0;
    if (len == 0)
    {
        return 0;
    }
    if (len != 6 || field[0] != ' ')
    {
        return RINEX_ERR_BAD_FORMAT;
    }
    for (ii = 1, ps = 0; ii < 6; ++ii)
    {
        if (field[ii] < '0' || field[ii] > '9')
        {
            return RINEX_ERR_BAD_FORMAT;
        }
        ps = ps * 10 + field[ii] - '0';
    }
    epoch->has_ps = 1;
    epoch->sec_ps = ps;
    return 0;
}

/* Doc comment in rnx_priv.h. */
rinex_error_t rnx_read_v34(struct rinex_parser *p_)
{
    struct rnx_v234_parser *p = (struct rnx_v234_parser *)p_;
    int res;

    /* Make sure we have an epoch to parse. */
    res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, 1);
    if (res <= RINEX_EOF)
    {
        return res;
    }
    return rnx_v34_read_record(p, res);
}

/* Doc comment in rnx_priv.h. */
rinex_error_t rnx_v34_read_record(struct rnx_v234_parser *p, int res)
{
    struct rinex_parser *p_ = &p->base;
    const char *line;
    int n_sats, line_len, body_ofs;
    rinex_error_t err;

    line = p->base.stream->buffer + p->parse_ofs;
    if ((uint64_t)res < p->parse_ofs + 35)
    {
        rnx_errorf(p_, "epoch header line too short: %.*s", res - p->parse_ofs, line);
        p->parse_ofs = res;
        return RINEX_ERR_BAD_FORMAT;
    }
    line_len = res - 1 - p->parse_ofs;

    /* Parse the timestamp, epoch flag and "number of satellites" field. */
    if ((line[0] != '>' || line[31] < '0' || line[31] > '6')
        || parse_uint(&n_sats, line+32, 3)
        || rnx_v34_parse_time(&p->base.epoch, line))
    {
        rnx_errorf(p_, "failed to parse epoch header line: %.*s", line_len, line);
        p->parse_ofs = res;
        return RINEX_ERR_BAD_FORMAT;
    }
    p->base.epoch.flag = line[31];
    p->base.epoch.n_sats = n_sats;

    /* Are there picosecond digits after the receiver clock offset? */
    if (rnx_v34_parse_ps(&p->base.epoch, line + 56,
        line_len > 56 ? line_len - 56 : 0))
    {
        rnx_errorf(p_, "picoseconds have bad format: %.*s", line_len, line);
        return RINEX_ERR_BAD_FORMAT;
    }
    if (p->base.epoch.has_ps)
    {
        /* The clock offset may be blank. */
        for (line_len = 56; line_len > 41 && line[line_len - 1] == ' '; --line_len)
        {
            /* no operation */
        }
    }

    /* Is there a receiver clock offset? */
    if (line_len <= 43) /* 6X reserved field ends at column 41, need at
                         * least the units digit or the decimal point. */
    {
        p->base.epoch.clock_offset = 0;
    }
    else if (line_len <= 56)
    {
        if (parse_fixed(&p->base.epoch.clock_offset, line + 41,
            line_len - 41, line_len - 44))
        {
            rnx_errorf(p_, "failed to parse clock offset: %.*s", line_len, line);
            return RINEX_ERR_BAD_FORMAT;
        }
    }
    else
    {
        rnx_errorf(p_, "clock offset has bad format: %.*s", line_len, line);
        return RINEX_ERR_BAD_FORMAT;
    }

    /* Get enough data: the header line again (so p->parse_ofs stays put
     * at its start) plus the n_sats data lines that follow it. Leaving
     * p->parse_ofs at the header start lets the special-event case
     * below copy the full header+data range, matching rnx_read_v2(). */
    res = rnx_get_newlines(p_, &p->parse_ofs, &body_ofs, 1, n_sats);
    if (res <= RINEX_EOF)
    {
        p->parse_ofs = p->base.stream->size;
        return res;
    }
    line_len = res - body_ofs;
    line = p->base.stream->buffer + body_ofs;

    /* Is it a set of observations or a special event? */
    switch (p->base.epoch.flag)
    {
    case '0': case '1': case '6':
        err = rnx_ensure_sats(p);
        if (err != RINEX_SUCCESS)
        {
            return err;
        }
        err = rnx_read_v34_observations(p, line);
        p->parse_ofs = res;
        return err;

    case '2': case '3': case '4': case '5':
        /* rinex.h documents p->buffer as holding all n_sats+1 lines
         * (header plus data) for special events. */
        err = rnx_copy_text(p, res);
        p->parse_ofs = res;
        if (err == RINEX_SUCCESS)
            err = rnx_event_obs_types(p);
        return err;
    }

    rnx_errorf(p_, "logic failure in rnx_read_v34 for epoch flag '\\x%02x' (%c)",
        p->base.epoch.flag, p->base.epoch.flag);
    assert(0 && "logic failure in rnx_read_v34");
    return RINEX_ERR_BAD_FORMAT;
}

/* Doc comment in rnx_priv.h */
void rnx_free_v23(struct rinex_parser *p_)
{
    struct rnx_v234_parser *p = (struct rnx_v234_parser *)p_;

    free(p->base.buffer);
    free(p->base.lli);
    free(p->base.ssi);
    free(p->base.obs);
    free(p->base.sats);
    if (p->own_stream)
    {
        p->own_stream->destroy(p->own_stream);
    }
    free(p);
}

/* Doc comment in rinex.h */
const char *rinex_find_header
(
    const struct rinex_parser *p,
    const char label[],
    unsigned int sizeof_label
)
{
    int ofs;

    ofs = rnx_find_header(p->buffer, p->buffer_len, label, sizeof_label);
    if (ofs < 0)
    {
        return NULL;
    }

    return p->buffer + ofs;
}

/** rnx_open_v2 reads the observation codes in \a p->base.header.
 * \param hdr_ofs Offset of the RINEX VERSION / TYPE line in the stream buffer.
 */
static const char *rnx_open_v2(struct rnx_v234_parser *p, int hdr_ofs)
{
    static const char n_obs[] = "# / TYPES OF OBSERV";
    const char *line;
    int res, value;
    char obs_type;

    /* What type of observations are in this file?
     * Column 40 of the RINEX VERSION / TYPE line holds the satellite system
     * character.  For CRX files the copied header buffer starts with CRINEX
     * header lines, so use hdr_ofs into the original stream buffer instead.
     */
    obs_type = p->base.stream->buffer[hdr_ofs + 40];
    if (!strchr(" GRSEM", obs_type))
    {
        return "Invalid satellite system for file";
    }

    /* Find the (first?) PRN / # OF OBS line. */
    line = rinex_find_header(&p->base, n_obs, sizeof n_obs);
    if (!line)
    {
        return "Could not find PRN / # OF OBS line";
    }
    res = parse_uint(&value, line, 6);
    if (res || (value < 1))
    {
        return rnx_errorf(&p->base, "Invalid number of observations: '%.*s'", 6, line);
    }
    /* Initialize all the satellite systems unconditionally. */
    rnx_v2_set_n_obs(p, value);

    /* Initially assume 500 observations/epoch is enough space. */
    p->obs_alloc = 500;
    p->base.lli = calloc(p->obs_alloc, 1);
    p->base.ssi = calloc(p->obs_alloc, 1);
    p->base.obs = calloc(p->obs_alloc, sizeof p->base.obs[0]);
    if (!p->base.lli || !p->base.ssi || !p->base.obs)
    {
        return "Memory allocation failed";
    }

    return NULL;
}

/** rnx_open_v34 reads the observation codes in \a p->base.header. */
static const char *rnx_open_v34(struct rnx_v234_parser *p)
{
    static const char sys_n_obs[] = "SYS / # / OBS TYPES";
    const char *line, *eol, *end = p->base.buffer + p->base.buffer_len;
    int res, ii, n_obs;
    char sys_id;

    /* Find the (first) SYS / # / OBS TYPES line. */
    line = rinex_find_header(&p->base, sys_n_obs, sizeof sys_n_obs);
    if (!line)
    {
        return "Could not find SYS / # / OBS TYPES line";
    }

    /* Keep going until we find a different header label. */
    while (line < end)
    {
        eol = memchr(line, '\n', end - line);
        if (!eol)
            return "Unterminated header line";
        if ((size_t)(eol - line) < 60 + sizeof(sys_n_obs) - 1
            || memcmp(line + 60, sys_n_obs, sizeof(sys_n_obs) - 1))
            break;
        /* How many observations for this system? */
        sys_id = line[0];
        res = parse_uint(&n_obs, line + 3, 3);
        if (res || (n_obs < 1))
        {
            return rnx_errorf(&p->base, "Invalid number of observations: '%.*s'", 3, line + 3);
        }
        p->base.n_obs[sys_id & 31] = n_obs;

        /* Scan past following lines, 13 observation codes per line. */
        for (ii = 13; ii < n_obs; ii += 13)
        {
            line = eol + 1;
            eol = memchr(line, '\n', end - line);
            if (!eol || (size_t)(eol - line) < 60 + sizeof(sys_n_obs) - 1
                || (line[0] != ' ')
                || memcmp(line + 60, sys_n_obs, sizeof(sys_n_obs) - 1))
            {
                return "Expected a successor SYS / # / OBS TYPES line";
            }
        }

        /* Skip to the next line. */
        line = eol + 1;
    }

    /* Initially assume 500 observations is enough. */
    p->obs_alloc = 500;
    p->base.lli = calloc(p->obs_alloc, 1);
    p->base.ssi = calloc(p->obs_alloc, 1);
    p->base.obs = calloc(p->obs_alloc, sizeof p->base.obs[0]);
    if (!p->base.lli || !p->base.ssi || !p->base.obs)
    {
        return "Memory allocation failed";
    }

    return NULL;
}

/** Copy \a in_len bytes of header from \a in to \a out.
 *
 * Replace each newline sequences (CR, LF, CRLF) with a single '\n'.
 * Remove trailing spaces from each header line.
 *
 * \param[out] out Receives cleaned-up header.
 * \param[in] in Input header to copy from.
 * \param[in] in_len Length of header to copy, including the final
 *   newline sequence.
 * \returns Length of output on success, RINEX_ERR_BAD_FORMAT on illegal
 *   line length.
 */
static rinex_error_t rnx_copy_header
(
    char out[],
    const char in[],
    int in_len
)
{
    int ii, jj, last_eol, line_len;

    for (ii = jj = last_eol = 0; ii < in_len; ++ii)
    {
        /* Convert CRLF to '\n'. */
        out[jj] = in[ii];

        /* Are we at an EOL? */
        if (out[jj] == '\n')
        {
            /* Check total line length. */
            line_len = jj - last_eol;
            if (line_len < 61 || line_len > 80)
            {
                return RINEX_ERR_BAD_FORMAT;
            }

            /* Trim trailing whitespace. */
            while (out[jj-1] == ' ')
            {
                jj--;
            }
            out[jj] = '\n';
            last_eol = jj+1;
        }
        ++jj;
    }

    return jj;
}

const char *rnx_open_v23
(
    struct rnx_v234_parser *p,
    struct rinex_stream *stream,
    int hdr_ofs
)
{
    static const char end_of_header[] = "END OF HEADER";
    const char *err;
    int res;

    /* Check that it's an observation file. */
    if (stream->buffer[hdr_ofs + 20] != 'O')
    {
        return "Not an observation RINEX file";
    }

    /* Check for END OF HEADER. */
    res = rnx_find_header(stream->buffer, stream->size, end_of_header,
        sizeof end_of_header);
    if (res < 1)
    {
        return "Could not find end of header";
    }
    res = strchr(stream->buffer + res, '\n') - stream->buffer + 1;

    /* Allocate the parser structure. */
    p->base.stream = stream;

    /* Copy the header. */
    p->parse_ofs = res;
    p->buffer_alloc = res;
    p->base.buffer = calloc(p->buffer_alloc, 1);
    if (!p->base.buffer)
    {
        return "Memory allocation failed";
    }

    /* Copy the header for the caller's use. */
    res = rnx_copy_header(p->base.buffer, stream->buffer, res);
    p->base.buffer_len = res;
    if (res < 0)
    {
        err = "Invalid header line detected";
    }
    else if (!memcmp("     2.", stream->buffer + hdr_ofs, 7))
    {
        p->base.read = rnx_read_v2;
        err = rnx_open_v2(p, hdr_ofs);
    }
    else if (!memcmp("     3.", stream->buffer + hdr_ofs, 7)
        || !memcmp("     4.", stream->buffer + hdr_ofs, 7))
    {
        p->base.read = rnx_read_v34;
        err = rnx_open_v34(p);
    }
    else
    {
        err = "Unsupported RINEX version number";
    }

    return err;
}

/* Doc comment is in rnx_priv.h. */
const char rnx_version_type[] = "RINEX VERSION / TYPE";

/* Doc comment is in rinex.h. */
const char *rinex_open
(
    struct rinex_parser **p_parser,
    struct rinex_stream *stream
)
{
    static const char crx_version_type[]   = "CRINEX VERS   / TYPE";
    struct rinex_stream *own = NULL, *crlf;
    const char *err, *program;
    int res;

    if (*p_parser)
    {
        (*p_parser)->destroy(*p_parser);
        *p_parser = NULL;
    }

    res = stream->advance(stream, BLOCK_SIZE, 0);
    if (res)
    {
        return strerror(res);
    }

    /* Is it compressed?  If so, read it through the usual decompression
     * program; the stream we create is the outermost one we own.
     */
    program = rnx_decompressor(stream);
    if (program)
    {
        err = rnx_decomp_stream(&own, stream, program);
        if (err)
        {
            return err;
        }
        stream = own;
        res = stream->advance(stream, BLOCK_SIZE, 0);
        if (res)
        {
            err = strerror(res);
            goto check_err;
        }
    }

    /* Is it an SRNX file?  Unlike the streaming text/CRX formats, SRNX
     * needs its entire contents resident for random access, so keep
     * advancing until the stream stops growing.
     */
    if (stream->size >= 4 && !memcmp(stream->buffer, "SRNX", 4))
    {
        unsigned int last_size, req;

        req = BLOCK_SIZE;
        do
        {
            last_size = stream->size;
            req = (req > (unsigned int)INT_MAX / 2) ? (unsigned int)INT_MAX : req * 2;
            res = stream->advance(stream, req, 0);
            if (res)
            {
                err = strerror(res);
                goto check_err;
            }
        } while (stream->size > last_size);

        err = srnx_open_parser(p_parser, stream, own);
        goto check_err;
    }

    /* The text parsers expect bare LF line endings, so read files with
     * CR LF line endings through a filter that drops the CRs.
     */
    if (rnx_has_crlf(stream))
    {
        crlf = rnx_crlf_stream(stream, own != NULL);
        if (!crlf)
        {
            err = "Memory allocation failed";
            goto check_err;
        }
        own = crlf;
        stream = crlf;
        res = stream->advance(stream, BLOCK_SIZE, 0);
        if (res)
        {
            err = strerror(res);
            goto check_err;
        }
    }

    if (stream->size < 80)
    {
        err = "Unrecognized file format";
    }
    /* Is it an uncompressed RINEX file? */
    else if (!memcmp(rnx_version_type, stream->buffer + 60, 20))
    {
        struct rnx_v234_parser *p;

        p = calloc(1, sizeof(struct rnx_v234_parser));
        if (!p)
        {
            err = "Memory allocation failed";
            goto check_err;
        }
        p->own_stream = own;

        p->base.lli = NULL;
        p->base.ssi = NULL;
        p->base.obs = NULL;
        p->base.destroy = rnx_free_v23;

        *p_parser = &p->base;
        err = rnx_open_v23(p, stream, 0);
    }
    /* Does it use Hatanaka compression? */
    else if (!memcmp(crx_version_type, stream->buffer + 60, 20))
    {
        struct crx_v23_parser *crx;
        struct rnx_v234_parser *p;

        crx = calloc(1, sizeof(struct crx_v23_parser));
        if (!crx)
        {
            err = "Memory allocation failed";
            goto check_err;
        }
        p = &crx->base;
        p->own_stream = own;
        p->base.lli = NULL;
        p->base.ssi = NULL;
        p->base.obs = NULL;
        crx->epoch_text = NULL;
        crx->state = NULL;
        p->base.destroy = crx_free_v23;

        *p_parser = &p->base;
        err = crx_open_v23(crx, stream);
    }
    else /* what is it? */
    {
        err = "Unrecognized file format";
    }

check_err:
    /* Without a parser to own them, our filter streams must go now. */
    if (err && !*p_parser && own)
    {
        own->destroy(own);
    }
    if (err && *p_parser)
    {
        /* If the error string lives inside the parser's errmsg buffer,
         * save a copy before the parser is deallocated. */
        if (err == (*p_parser)->errmsg)
        {
            static char saved_err[160];
            strncpy(saved_err, err, sizeof saved_err);
            saved_err[sizeof saved_err - 1] = '\0';
            err = saved_err;
        }
        (*p_parser)->destroy(*p_parser);
        *p_parser = NULL;
    }

    return err;
}
