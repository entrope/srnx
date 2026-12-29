/** rinex_load.c - RINEX whole-file loader.
 * Copyright 2024 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rinex_load.h"
#include "rinex/srnx.h"
#include "rinex/rnx_priv.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>

/** Formats a human-readable epoch timestamp.
 * Output format: "YYYY-MM-DD HH:MM:SS.fffffff" (27 chars + NUL), with
 * five more digits of seconds if the epoch has picoseconds.
 */
char *rnx_format_epoch(char buf[], const struct rinex_epoch *epoch)
{
    int yy = epoch->yyyy_mm_dd / 10000;
    int mm = (epoch->yyyy_mm_dd % 10000) / 100;
    int dd = epoch->yyyy_mm_dd % 100;
    int hh = epoch->hh_mm / 100;
    int mi = epoch->hh_mm % 100;
    int sec = epoch->sec_e7 / 10000000;
    int frac = epoch->sec_e7 % 10000000;

    if (epoch->has_ps)
        snprintf(buf, 64, "%04d-%02d-%02d %02d:%02d:%02d.%07d%05d",
            yy, mm, dd, hh, mi, sec, frac, epoch->sec_ps);
    else
        snprintf(buf, 64, "%04d-%02d-%02d %02d:%02d:%02d.%07d",
            yy, mm, dd, hh, mi, sec, frac);
    return buf;
}

void free_rinex_data(struct rinex_data *data)
{
    int ii, n_sv = 0;

    /* Deallocate special event records. */
    for (ii = 0; ii < data->event_used; ++ii)
        free(data->event[ii].text);
    free(data->event);

    /* Deallocate each satellite struct (and its when[] array). */
    for (ii = 0; ii < 32; ++ii)
        if (data->sys[ii].sv.end > n_sv)
            n_sv = data->sys[ii].sv.end;
    if (data->sv)
    {
        for (ii = 0; ii < n_sv; ++ii)
        {
            if (data->sv[ii])
            {
                free(data->sv[ii]->when);
                free(data->sv[ii]);
            }
        }
    }

    /* Deallocate inner pointers. */
    free((char *)data->file_header);
    free(data->epoch);
    free(data->sv);
    free(data->obs);
    free(data->ssi);
    free(data->lli);

    /* Process the constellation metadata. */
    for (ii = 0; ii < 32; ++ii)
    {
        if (data->rinex_version > 2 || ii == 0)
        {
            free(data->sys[ii].obs);
        }
        data->sys[ii].obs = NULL;
    }

    /* Null them to avoid confusion. */
    data->file_header = NULL;
    data->epoch = NULL;
    data->sv = NULL;
    data->obs = NULL;
    data->ssi = NULL;
    data->lli = NULL;
    data->event = NULL;
    data->event_used = 0;
    data->event_alloc = 0;
}

const char *rnx_data_init_cons_v2(struct rinex_data *out)
{
    static const char n_types_obs[] = "# / TYPES OF OBSERV";
    char *sep;
    long n_obs;
    int ofs;

    /* How many observables are present? */
    ofs = rnx_find_header(out->file_header, out->file_header_len, n_types_obs, sizeof n_types_obs);
    if (ofs < 0)
        return "unable to find # / TYPES OF OBSERV header";
    n_obs = strtol(out->file_header + ofs, &sep, 10);
    if (n_obs < 1 || *sep != ' ')
        return "corrupt # / TYPES OF OBSERV header";

    /* Initialize the first slot. */
    out->sys[0].obs = calloc(n_obs, 4);
    if (!out->sys[0].obs)
        return "unable to allocate constellation observables array";
    out->sys[0].n_obs = n_obs;
    out->sys[0].sv.start = 0;
    out->sys[0].sv.end = 0;

    /* Copy observable names. */
    for (ofs = 0; ofs < n_obs; ++ofs)
    {
        /* Copy the observable name. */
        out->sys[0].obs[ofs][0] = sep[4];
        out->sys[0].obs[ofs][1] = sep[5];
        out->sys[0].obs[ofs][2] = '\0';
        out->sys[0].obs[ofs][3] = '\0';
        sep += 6;

        /* Are we at the end of the current line? (9 per line) */
        if (ofs % 9 == 8 && (ofs + 1) < n_obs)
        {
            sep = strchr(sep, '\n');
            if (!sep || (sep + 72) > (out->file_header + out->file_header_len))
                return "# / TYPES OF OBSERV ran past end of file header";
            if (strncmp(sep + 61, n_types_obs, sizeof n_types_obs - 1))
                return "# / TYPES OF OBSERV header ended prematurely";
            sep += 7; /* skip newline and first six spaces of next line */
        }
    }

    /* Copy the first slot to other constellations' slots. */
    memcpy(&out->sys['G' & 31], out->sys, sizeof *out->sys);
    memcpy(&out->sys['C' & 31], out->sys, sizeof *out->sys);
    memcpy(&out->sys['E' & 31], out->sys, sizeof *out->sys);
    memcpy(&out->sys['J' & 31], out->sys, sizeof *out->sys);
    memcpy(&out->sys['S' & 31], out->sys, sizeof *out->sys);
    memcpy(&out->sys['R' & 31], out->sys, sizeof *out->sys);

    return NULL;
}

const char *rnx_data_init_cons_v34(struct rinex_data *out)
{
    static const char sys_n_obs_types[] = "SYS / # / OBS TYPES";
    struct rinex_system_data *p_cons;
    char cons, *sep;
    long n_obs;
    int ofs;

    /* Find the observable-list header. */
    ofs = rnx_find_header(out->file_header, out->file_header_len, sys_n_obs_types, sizeof sys_n_obs_types);
    if (ofs < 0)
        return "unable to find SYS / # / OBS TYPES header";

    /* Process the per-constellation data. */
    sep = (char *)out->file_header + ofs;
    while (!strncmp(sep + 60, sys_n_obs_types, sizeof sys_n_obs_types - 1))
    {
        /* Get the constellation ID and observable count. */
        cons = *sep;
        n_obs = strtol(sep + 1, &sep, 10);
        if (n_obs < 1 || cons == ' ' || *sep != ' ')
            return "corrupt SYS / # / OBS TYPES header";
        p_cons = &out->sys[cons & 31];
        if (p_cons->n_obs > 0)
            return "repeated constellation ID for SYS / # / OBS TYPES";
        p_cons->n_obs = n_obs;
        p_cons->obs = calloc(n_obs, 4);
        if (!p_cons->obs)
            return "unable to allocate constellation observables array";

        /* Copy the observable names. */
        for (ofs = 0; ofs < n_obs; ++ofs)
        {
            /* Copy the observable name. */
            p_cons->obs[ofs][0] = sep[1];
            p_cons->obs[ofs][1] = sep[2];
            p_cons->obs[ofs][2] = sep[3];
            p_cons->obs[ofs][3] = '\0';
            sep += 4;

            /* Do more codes follow on another line? */
            if (ofs % 13 == 12 && (ofs + 1) < n_obs)
            {
                sep = strchr(sep, '\n');
                if (sep == NULL || (sep + 72) > (out->file_header + out->file_header_len))
                    return "SYS / # / OBS TYPES ran past end of file header";
                if (strncmp(sep + 61, sys_n_obs_types, sizeof sys_n_obs_types - 1))
                    return "SYS / # / OBS TYPES header ended prematurely";
                sep += 7; /* skip newline and first six spaces of next line */
            }
        }

        /* Advance to the start of the next line. */
        sep = strchr(sep, '\n');
        if (!sep)
            break;
        ++sep;
    }

    return NULL;
}

/** rnx_data_init_cons populates \a out->sys[] and \a out->sv[] based
 * on \a out->file_header.
 *
 * \returns NULL on success, or a text string explaining the failure.
 */
const char *rnx_data_init_cons(struct rinex_data *out)
{
    static const char interval[] = "INTERVAL";
    int ofs;

    /* Populate out->interval.  Sub-second intervals truncate to zero via
     * strtol(), and a literal "0" is also valid RINEX (meaning the
     * interval is not constant); either way, treat non-positive values
     * as 1 second since out->interval is used as a divisor below.
     */
    ofs = rnx_find_header(out->file_header, out->file_header_len, interval, sizeof interval);
    out->interval = (ofs < 0) ? 1 : strtol(out->file_header + ofs, NULL, 10);
    if (out->interval < 1)
        out->interval = 1;

    if (out->rinex_version == 2)
        return rnx_data_init_cons_v2(out);

    if (out->rinex_version == 3 || out->rinex_version == 4)
        return rnx_data_init_cons_v34(out);

    return "unknown RINEX version";
}

const char *rnx_load_grow_epochs(struct rinex_data *out)
{
    struct rinex_epoch *new_epochs;

    if (out->epoch_alloc == 0)
    {
        out->epoch_alloc = 86400 / out->interval;
        new_epochs = malloc(out->epoch_alloc * sizeof *out->epoch);
    }
    else
    {
        out->epoch_alloc *= 2;
        new_epochs = realloc(out->epoch, out->epoch_alloc * sizeof *out->epoch);
    }

    if (!new_epochs)
        return "unable to (re-)allocate epoch array";

    out->epoch = new_epochs;
    return NULL;
}

const char *rnx_load_grow_system(struct rinex_data *out, char sys_id, int svn)
{
    struct rinex_system_data *p_sys;
    struct rinex_satellite_data **new_sv;
    int ii, n_sv, tot_sv, old_pos, old_n_sv;

    /* Where was this system before? */
    p_sys = &out->sys[sys_id & 31];
    old_pos = p_sys->sv.start;
    old_n_sv = p_sys->sv.end - old_pos;

    /* How many other satellites are already used? */
    for (ii = tot_sv = 0; ii < 32; ++ii)
    {
        tot_sv += out->sys[ii].sv.end - out->sys[ii].sv.start;
        if (out->sys[ii].sv.start > old_pos)
        {
            out->sys[ii].sv.start -= old_n_sv;
            out->sys[ii].sv.end -= old_n_sv;
        }
    }

    /* How many satellites do we want for this system afterwards? */
    if (old_n_sv == 0)
    {
        switch (sys_id)
        {
        case 'C': n_sv = 38; break; /* Beidou */
        case 'E': n_sv = 32; break; /* Galileo */
        case 'G': n_sv = 32; break; /* GPS */
        case 'I': n_sv = 8; break; /* NavIC */
        case 'J': n_sv = 10; break; /* QZSS */
        case 'R': n_sv = 32; break; /* GLONASS */
        case 'S': n_sv = 58; break; /* SBAS */
        default:
            snprintf(out->error, sizeof out->error,
                "unknown satellite system '%c' (0x%02x) for satellite %d",
                sys_id, (unsigned char)sys_id, svn + 1);
            return out->error;
        }
    }
    else
    {
        n_sv = old_n_sv;
    }
    while (n_sv <= svn)
        n_sv *= 2;

    /* Did this constellation already have entries? */
    if (old_n_sv > 0)
    {
        /* Reallocate out->sv. */
        new_sv = calloc(sizeof *new_sv, tot_sv + n_sv - old_n_sv);
        if (!new_sv)
            return "unable to grow satellite array";

        /* Copy old satellite data to the new positions. */
        memcpy(new_sv, out->sv, p_sys->sv.start * sizeof *new_sv);
        memcpy(new_sv + p_sys->sv.start, out->sv + p_sys->sv.end,
            (tot_sv - p_sys->sv.end) * sizeof *out->sv);
        memcpy(new_sv + tot_sv - old_n_sv, out->sv + p_sys->sv.start,
            old_n_sv * sizeof *out->sv);
        free(out->sv);
    }
    else if (tot_sv == 0)
    {
        /* Allocate initial satellite array. */
        new_sv = calloc(sizeof *new_sv, n_sv);
        if (!new_sv)
            return "unable to allocate satellite array";
    }
    else
    {
        /* Add new constellation at end of existing satellite array. */
        new_sv = realloc(out->sv, (tot_sv + n_sv) * sizeof *out->sv);
        if (!new_sv)
            return "unable to grow satellite array";
        memset(new_sv + tot_sv, 0, n_sv * sizeof *new_sv);
    }

    out->sv = new_sv;
    p_sys->sv.start = tot_sv - old_n_sv;
    p_sys->sv.end = p_sys->sv.start + n_sv;
    return NULL;
}

const char *rnx_load_alloc_satellite(struct rinex_data *out, char sys_id, int svn)
{
    struct rinex_satellite_data *p_sv;
    int n_obs, ii;

    /* Allocate *p_sv. */
    n_obs = out->sys[sys_id & 31].n_obs;
    p_sv = malloc(sizeof *p_sv + (n_obs - 1) * sizeof p_sv->start[0]);
    if (!p_sv)
        return "unable to allocate satellite data";

    /* Allocate initial when[] for the satellite. */
    p_sv->when_used = 1;
    p_sv->when_alloc = 4;
    p_sv->when = calloc(p_sv->when_alloc, sizeof *p_sv->when);
    if (!p_sv->when)
    {
        free(p_sv);
        return "unable to allocate initial epoch range for satellite";
    }
    p_sv->when[0].start = out->epoch_used - 1;
    p_sv->when[0].end = out->epoch_used - 1;

    /* Save the satellite's ID (1-based satellite number). */
    p_sv->id[0] = sys_id;
    p_sv->id[1] = '0' + ((svn + 1) / 10);
    p_sv->id[2] = '0' + ((svn + 1) % 10);
    p_sv->id[3] = '\0';

    /* Zero the satellite's observation ranges. */
    p_sv->obs_used = 0;
    p_sv->obs_alloc = 0;
    for (ii = 0; ii < n_obs; ++ii)
        p_sv->start[ii] = -1;

    out->sv[out->sys[sys_id & 31].sv.start + svn] = p_sv;
    return NULL;
}

const char *rnx_load_grow_when(struct rinex_satellite_data *p_sv)
{
    struct rinex_range *new_when;

    p_sv->when_alloc *= 2;
    new_when = realloc(p_sv->when, p_sv->when_alloc * sizeof *p_sv->when);
    if (!new_when)
        return "unable to grow satellite epoch range";
    p_sv->when = new_when;

    return NULL;
}

#define RNX_OBS_RESERVED 4

int rnx_load_realloc_obs(struct rinex_data *out, int start, int len, int req)
{
    int prev, curr, best, best_prev, best_size, alloc = 0;

    /* We need at least two words of space when we free a block. */
    if (req == 1)
    {
        req = 2;
    }

    /* Is this the very first allocation? */
    if (!out->obs)
    {
        alloc = RNX_OBS_RESERVED + req;
        if (alloc < 4096)
            alloc = 4096;
        out->obs = malloc(alloc * sizeof *out->obs);
        out->ssi = malloc(alloc);
        out->lli = malloc(alloc);
        if (!out->obs || !out->ssi || !out->lli)
            return -1;
        out->obs[0] = alloc;
        out->obs[1] = RNX_OBS_RESERVED;
        out->obs[2] = 0;
        out->obs[3] = 0;
        out->obs[RNX_OBS_RESERVED] = alloc - RNX_OBS_RESERVED;
        out->obs[RNX_OBS_RESERVED + 1] = 0;
        memset(out->ssi, ' ', alloc);
        memset(out->lli, ' ', alloc);
    }

    /* Find the first fit for `req` (first-fit avoids walking the full list
     * and reduces cache misses from pointer-chasing into the obs array). */
    best = best_prev = -1;
    best_size = 0;
    for (curr = (int)out->obs[1], prev = 0;
        curr > 0 && curr < out->obs[0];
        prev = curr, curr = (int)out->obs[curr + 1])
    {
        if (out->obs[curr] >= req)
        {
            best = curr;
            best_prev = prev;
            best_size = (int)out->obs[curr];
            break;
        }
    }

    /* If we found a best fit, use it. */
    if (best > 0)
    {
        /* If this block is bigger than we want, make a new block with
         * the leftover space.  Otherwise use the whole block.
         */
        if (best_size - req <= 2)
        {
            out->obs[best_prev + 1] = out->obs[best + 1];
        }
        /* Check that we have space for the new free block's header. */
        else if (best + req >= 0 && best + req + 1 < out->obs[0])
        {
            out->obs[best + req + 0] = out->obs[best + 0] - req;
            out->obs[best + req + 1] = out->obs[best + 1];
            out->obs[best_prev + 1] = best + req;
        }
        else /* Not enough space to split, so use the whole block. */
        {
            out->obs[best_prev + 1] = out->obs[best + 1];
        }

        /* If we are reallocating a block, copy the old data over
         * and mark the old block as free.
         */
        if (len > 0)
        {
            memcpy(out->obs + best, out->obs + start, len * sizeof *out->obs);
            memcpy(out->ssi + best, out->ssi + start, len);
            memcpy(out->lli + best, out->lli + start, len);

            out->obs[start + 0] = len;
            out->obs[start + 1] = out->obs[1];
            out->obs[1] = start;
        }

        return best;
    }

    /* Grow the observation arrays. */
    {
        int old_alloc = (int)out->obs[0];
        int64_t *new_obs;
        char *new_ssi, *new_lli;

        alloc = old_alloc * 2;
        while (alloc - old_alloc < req)
            alloc *= 2;

        new_obs = realloc(out->obs, alloc * sizeof *out->obs);
        if (!new_obs)
            return -1;
        out->obs = new_obs;
        new_ssi = realloc(out->ssi, alloc);
        if (!new_ssi)
            return -1;
        out->ssi = new_ssi;
        new_lli = realloc(out->lli, alloc);
        if (!new_lli)
            return -1;

        out->lli = new_lli;
        out->obs[0] = alloc;
        memset(new_ssi + old_alloc, ' ', alloc - old_alloc);
        memset(new_lli + old_alloc, ' ', alloc - old_alloc);

        /* Add the new space as a free block. */
        out->obs[old_alloc] = alloc - old_alloc;
        out->obs[old_alloc + 1] = out->obs[1];
        out->obs[1] = old_alloc;
    }

    /* Retry with the newly available space. */
    return rnx_load_realloc_obs(out, start, len, req);
}

const char *rnx_load_grow_obs(struct rinex_data *out, struct rinex_satellite_data *p_sv)
{
    struct rinex_system_data *p_sys;
    int ii, req, idx;

    p_sys = &out->sys[p_sv->id[0] & 31];
    req = p_sv->obs_alloc * 3 / 2;
    if (req < 256)
        req = 256;
    for (ii = 0; ii < p_sys->n_obs; ++ii)
    {
        /* Unused observables are easy. */
        if (p_sv->start[ii] < 0)
            continue;

        idx = rnx_load_realloc_obs(out, p_sv->start[ii], p_sv->obs_alloc, req);
        if (idx < 0)
            return "unable to grow observation array";
        p_sv->start[ii] = idx;
    }
    p_sv->obs_alloc = req;
    return NULL;
}

const char *rnx_load_alloc_obs(struct rinex_data *out, struct rinex_satellite_data *p_sv, int idx)
{
    int pos, ii;

    if (!p_sv->obs_alloc)
        p_sv->obs_alloc = 86400 / out->interval / 3;

    pos = rnx_load_realloc_obs(out, -1, 0, p_sv->obs_alloc);
    if (pos < 0)
        return "unable to allocate observation array";
    p_sv->start[idx] = pos;
    for (ii = 0; ii < p_sv->obs_used; ++ii)
    {
        out->obs[pos + ii] = INT64_MIN;
        out->lli[pos + ii] = ' ';
        out->ssi[pos + ii] = ' ';
    }
    return NULL;
}

/** Write a fixed-point value without floating-point rounding. */
static int event_fixed(FILE *file, int64_t value, int decimals, int width)
{
    char field[40];
    uint64_t magnitude = value < 0 ? -(uint64_t)value : (uint64_t)value;
    uint64_t unit = 1;
    int ii, length;
    for (ii = 0; ii < decimals; ++ii)
        unit *= 10;
    length = snprintf(field, sizeof field, "%s%"PRIu64".%0*"PRIu64,
        value < 0 ? "-" : "", magnitude / unit, decimals, magnitude % unit);
    if (length < 0 || length > width)
        return -1;
    return fprintf(file, "%*s", width, field) < 0 ? -1 : 0;
}

/** Preserve cycle slip records (flag 6, and flag 1 if the caller asked
 * for that) as ordinary RINEX text, including those decoded from CRINEX. These records never enter the columns. */
static const char *observation_event(const struct rinex_parser *p, int version,
    char **text, int *text_len)
{
    const struct rinex_epoch *ep = &p->epoch;
    size_t length = 0;
    FILE *file = open_memstream(text, &length);
    int ii, jj, count, failed = 0;
    if (!file)
        return "unable to allocate exceptional epoch text";

    if (version == 2)
        fprintf(file, " %02d %2d %2d %2d %2d", ep->yyyy_mm_dd / 10000 % 100,
            ep->yyyy_mm_dd / 100 % 100, ep->yyyy_mm_dd % 100,
            ep->hh_mm / 100, ep->hh_mm % 100);
    else
        fprintf(file, "> %04d %02d %02d %02d %02d", ep->yyyy_mm_dd / 10000,
            ep->yyyy_mm_dd / 100 % 100, ep->yyyy_mm_dd % 100,
            ep->hh_mm / 100, ep->hh_mm % 100);
    failed |= event_fixed(file, ep->sec_e7, 7, 11);
    fprintf(file, "  %c%3d", ep->flag, ep->n_sats);

    if (version == 2)
    {
        count = ep->n_sats < 12 ? ep->n_sats : 12;
        for (ii = 0; ii < count; ++ii)
            fprintf(file, "%c%02d", p->sats[ii].system, p->sats[ii].number);
        if (ep->clock_offset)
        {
            fprintf(file, "%*s", 36 - count * 3, "");
            failed |= event_fixed(file, ep->clock_offset / 1000, 9, 12);
        }
        fputc('\n', file);
        for (; ii < ep->n_sats; ++ii)
        {
            if (ii % 12 == 0) fprintf(file, "%32s", "");
            fprintf(file, "%c%02d", p->sats[ii].system, p->sats[ii].number);
            if (ii % 12 == 11 || ii + 1 == ep->n_sats) fputc('\n', file);
        }
    }
    else
    {
        if (ep->clock_offset)
        {
            fprintf(file, "%6s", "");
            failed |= event_fixed(file, ep->clock_offset, 12, 15);
        }
        else if (ep->has_ps)
            fprintf(file, "%21s", "");
        if (ep->has_ps)
            fprintf(file, " %05d", ep->sec_ps);
        fputc('\n', file);
    }

    for (ii = 0; ii < ep->n_sats; ++ii)
    {
        count = p->n_obs[version == 2 ? 0 : p->sats[ii].system & 31];
        if (version != 2)
            fprintf(file, "%c%02d", p->sats[ii].system, p->sats[ii].number);
        for (jj = 0; jj < count; ++jj)
        {
            int index = p->sats[ii].obs_0 + jj;
            if (p->obs[index] == INT64_MIN)
                fprintf(file, "%14s", "");
            else
                failed |= event_fixed(file, p->obs[index], 3, 14);
            fputc(p->lli[index], file);
            fputc(p->ssi[index], file);
            if (version == 2 && jj % 5 == 4 && jj + 1 < count)
                fputc('\n', file);
        }
        fputc('\n', file);
    }
    failed |= ferror(file);
    failed |= fclose(file) != 0;
    if (failed || length > INT_MAX)
    {
        free(*text);
        *text = NULL;
        return "unable to represent exceptional epoch as RINEX text";
    }
    *text_len = (int)length;
    return NULL;
}

/* Doc comment in rinex_load.h. */
void rinex_layout_free(struct rinex_layout *layout)
{
    int ii;

    for (ii = 0; ii < 32; ++ii)
    {
        free(layout->field[ii]);
        layout->field[ii] = NULL;
        layout->n_fields[ii] = 0;
    }
}

/* Doc comment in rinex_load.h. */
const char *rinex_layout_init(struct rinex_layout *layout,
    const struct rinex_data *data)
{
    int ii, kk, n_obs;

    memset(layout, 0, sizeof *layout);
    for (ii = 0; ii < 32; ++ii)
    {
        n_obs = data->sys[ii].n_obs;
        if (n_obs <= 0)
            continue;
        layout->field[ii] = malloc((size_t)n_obs * sizeof *layout->field[ii]);
        if (!layout->field[ii])
        {
            rinex_layout_free(layout);
            return "unable to allocate observation layout";
        }
        for (kk = 0; kk < n_obs; ++kk)
            layout->field[ii][kk] = kk;
        layout->n_fields[ii] = n_obs;
    }
    return NULL;
}

/** Reads the codes of the observation type record starting at \a line
 * (whose line ends at \a *p_eol, and the record before \a end) as
 * indices into \a p_sys->obs, into \a idx; advances \a *p_eol to the end
 * of the record's last line.  Returns the number of codes, or -1 after
 * describing the problem in \a layout->error.
 */
static int layout_read_codes(struct rinex_layout *layout, int version,
    const struct rinex_system_data *p_sys, char sys_id, const char *line,
    const char **p_eol, const char *end, short *idx)
{
    static const char v2_label[] = "# / TYPES OF OBSERV";
    static const char v3_label[] = "SYS / # / OBS TYPES";
    const char *label = (version == 2) ? v2_label : v3_label;
    const char *eol = *p_eol;
    int per_line = (version == 2) ? 9 : 13;
    int width = (version == 2) ? 6 : 4;
    int first = (version == 2) ? 10 : 7;
    int code_len = (version == 2) ? 2 : 3;
    int count, ii, jj, col;

    if ((version == 2 ? parse_uint(&count, line, 6) : parse_uint(&count, line + 3, 3))
        || count < 1)
    {
        snprintf(layout->error, sizeof layout->error,
            "bad observation type count in event: %.6s", line);
        return -1;
    }
    if (count > p_sys->n_obs)
    {
        snprintf(layout->error, sizeof layout->error,
            "event lists %d observation types for %c; the header has %d",
            count, sys_id, p_sys->n_obs);
        return -1;
    }

    for (ii = 0; ii < count; ++ii)
    {
        /* Each continuation line has the same label and a blank first
         * column (RINEX 3/4) or count (RINEX 2). */
        if (ii > 0 && ii % per_line == 0)
        {
            line = eol + 1;
            eol = (line < end) ? memchr(line, '\n', end - line) : NULL;
            if (!eol)
                eol = end;
            if (eol - line < 60 + (int)sizeof v2_label - 1
                || memcmp(line + 60, label, sizeof v2_label - 1)
                || line[version == 2 ? 5 : 0] != ' ')
            {
                snprintf(layout->error, sizeof layout->error,
                    "incomplete observation type record in event for %c", sys_id);
                return -1;
            }
        }

        col = first + width * (ii % per_line);
        for (jj = 0; jj < p_sys->n_obs; ++jj)
        {
            if (!memcmp(p_sys->obs[jj], line + col, code_len))
                break;
        }
        if (jj == p_sys->n_obs)
        {
            snprintf(layout->error, sizeof layout->error,
                "event adds observation type %.*s for %c, which is not in the header",
                code_len, line + col, sys_id);
            return -1;
        }
        idx[ii] = jj;
        for (jj = 0; jj < ii; ++jj)
        {
            if (idx[jj] == idx[ii])
            {
                snprintf(layout->error, sizeof layout->error,
                    "event lists observation type %.*s for %c twice",
                    code_len, line + col, sys_id);
                return -1;
            }
        }
    }

    *p_eol = eol;
    return count;
}

/* Doc comment in rinex_load.h. */
const char *rinex_layout_event(struct rinex_layout *layout,
    const struct rinex_data *data, const char *text, int text_len)
{
    static const char v2_label[] = "# / TYPES OF OBSERV";
    static const char v3_label[] = "SYS / # / OBS TYPES";
    int version = data->rinex_version;
    const char *label = (version == 2) ? v2_label : v3_label;
    const char *line, *eol, *end = text + text_len;
    short idx[1000];
    int ii, count, sys;

    for (line = text; line < end; line = eol + 1)
    {
        eol = memchr(line, '\n', end - line);
        if (!eol)
            eol = end;

        /* As for rnx_event_obs_types(), a record starts with a count in
         * RINEX 2, or a system letter in RINEX 3 and 4. */
        if (eol - line < 60 + (int)sizeof v2_label - 1
            || memcmp(line + 60, label, sizeof v2_label - 1)
            || line[version == 2 ? 5 : 0] == ' ')
        {
            continue;
        }

        sys = (version == 2) ? 0 : (line[0] & 31);
        if (data->sys[sys].n_obs <= 0)
        {
            snprintf(layout->error, sizeof layout->error,
                "event lists observation types for %c, which is not in the header",
                line[0]);
            return layout->error;
        }
        if (data->sys[sys].n_obs > (int)(sizeof idx / sizeof idx[0]))
        {
            snprintf(layout->error, sizeof layout->error,
                "too many observation types for %c", version == 2 ? 'G' : line[0]);
            return layout->error;
        }
        count = layout_read_codes(layout, version, &data->sys[sys],
            version == 2 ? 'G' : line[0], line, &eol, end, idx);
        if (count < 0)
            return layout->error;

        /* RINEX 2 lists one set of codes for every system. */
        for (ii = 0; ii < 32; ++ii)
        {
            if (layout->field[ii] && (version == 2 || ii == sys))
            {
                memcpy(layout->field[ii], idx, (size_t)count * sizeof idx[0]);
                layout->n_fields[ii] = count;
            }
        }
    }

    return NULL;
}

const char *rinex_load(struct rinex_stream *stream, struct rinex_data *out)
{
    return rinex_load_flags(stream, out, 0);
}

const char *rinex_load_flags(struct rinex_stream *stream,
    struct rinex_data *out, int flags)
{
    struct rinex_parser *p = NULL;
    struct rinex_range *p_range;
    struct rinex_system_data *p_sys;
    struct rinex_satellite_data *p_sv;
    struct rinex_layout layout;
    const char *errmsg;
    char sys_id, lli, ssi, *buf;
    int64_t obs;
    int ii, jj, kk, ll, ofs, res, svn, ver_ofs, n_fields;

    /* Initialize our output structure. */
    memset(&layout, 0, sizeof layout);
    memset(out, 0, sizeof *out);
    out->file_header = NULL;
    out->epoch = NULL;
    out->sv = NULL;
    out->obs = NULL;
    out->ssi = NULL;
    out->lli = NULL;
    out->event = NULL;
    for (ii = 0; ii < 32; ++ii)
    {
        out->sys[ii].obs = NULL;
    }

    /* Open the file. */
    errmsg = rinex_open(&p, stream);
    if (errmsg)
        return errmsg;

    /* Save the RINEX header. */
    out->file_header_len = p->buffer_len;
    buf = malloc(out->file_header_len + 1);
    if (!buf)
        return "unable to allocate file header";
    memcpy(buf, p->buffer, out->file_header_len);
    buf[out->file_header_len] = '\0';
    out->file_header = buf;

    /* What format version is the file?  Hatanaka-compressed files begin
     * with the CRINEX VERS / TYPE line, so the RINEX VERSION / TYPE line
     * may not be first.  rnx_find_header requires a preceding newline, so
     * check the first line separately before falling back to a search.
     */
    ver_ofs = -1;
    if (out->file_header_len >= 80
        && !memcmp(out->file_header + 60, rnx_version_type, 20))
    {
        ver_ofs = 0;
    }
    else
    {
        ver_ofs = rnx_find_header(out->file_header, out->file_header_len,
            rnx_version_type, 21);
    }
    if (ver_ofs < 0)
    {
        free((char *)out->file_header);
        return "unrecognized RINEX version";
    }
    out->rinex_version = strtol(out->file_header + ver_ofs, &buf, 10);
    if (out->rinex_version < 2 || out->rinex_version > 4 || *buf != '.')
    {
        free((char *)out->file_header);
        return "unrecognized RINEX version";
    }

    /* Initialize constellation and initial metadata. */
    errmsg = rnx_data_init_cons(out);
    if (errmsg)
        goto fail_errmsg;
    errmsg = rinex_layout_init(&layout, out);
    if (errmsg)
        goto fail_errmsg;

    /* Scan the records in the file. */
    while ((res = p->read(p)) > 0)
    {
        /* Flag 1 marks an ordinary epoch, the first after a restart, but
         * the caller may want its text too. */
        if (p->epoch.flag != '0'
            && (p->epoch.flag != '1' || (flags & RINEX_LOAD_RESTART_TEXT)))
        {
            if (p->epoch.flag >= '1' && p->epoch.flag <= '6')
            {
                struct rinex_event *ev;
                char *text = NULL;
                int text_len = p->buffer_len;

                /* Records after this one may hold different codes. */
                if (p->epoch.flag != '1' && p->epoch.flag != '6'
                    && rinex_layout_event(&layout, out, p->buffer, p->buffer_len))
                {
                    char when[64];
                    snprintf(out->error, sizeof out->error, "%s (at %s)",
                        layout.error, rnx_format_epoch(when, &p->epoch));
                    errmsg = out->error;
                    goto fail_errmsg;
                }

                if (out->event_used >= out->event_alloc)
                {
                    struct rinex_event *new_ev;
                    out->event_alloc = out->event_alloc ? out->event_alloc * 2 : 8;
                    new_ev = realloc(out->event,
                        out->event_alloc * sizeof *out->event);
                    if (!new_ev)
                    {
                        errmsg = "unable to grow event array";
                        goto fail_errmsg;
                    }
                    out->event = new_ev;
                }

                if (p->epoch.flag == '1' || p->epoch.flag == '6')
                {
                    errmsg = observation_event(p, out->rinex_version, &text, &text_len);
                    if (errmsg)
                        goto fail_errmsg;
                }
                else
                {
                    text = malloc(text_len);
                    if (!text)
                    {
                        errmsg = "unable to allocate event text";
                        goto fail_errmsg;
                    }
                    memcpy(text, p->buffer, text_len);
                }

                ev = &out->event[out->event_used++];
                ev->epoch_index = out->epoch_used;
                ev->text_len = text_len;
                ev->text = text;
            }
            if (p->epoch.flag != '1')
                continue;
        }

        /* Copy epoch timestamp, first growing out->epoch if needed. */
        if (out->epoch_used == out->epoch_alloc)
        {
            errmsg = rnx_load_grow_epochs(out);
            if (errmsg)
                goto fail_errmsg;
        }
        memcpy(&out->epoch[out->epoch_used], &p->epoch, sizeof p->epoch);
        ++out->epoch_used;

        /* Process each satellite observed during this epoch. */
        for (ii = 0; ii < p->epoch.n_sats; ++ii)
        {
            sys_id = p->sats[ii].system;
            if (sys_id == ' ')
                sys_id = 'G';
            p_sys = &out->sys[sys_id & 31];
            svn = p->sats[ii].number - 1;

            /* Do we have a slot for this satellite? */
            if (svn + p_sys->sv.start >= p_sys->sv.end)
            {
                errmsg = rnx_load_grow_system(out, sys_id, svn);
                if (errmsg)
                    goto fail_errmsg;
            }

            /* Do we have a struct for this satellite? */
            p_sv = out->sv[p_sys->sv.start + svn];
            if (!p_sv)
            {
                errmsg = rnx_load_alloc_satellite(out, sys_id, svn);
                if (errmsg)
                    goto fail_errmsg;
                p_sv = out->sv[p_sys->sv.start + svn];
            }

            /* Is this a new run of epochs? */
            p_range = &p_sv->when[p_sv->when_used - 1];
            if (p_range->end < out->epoch_used - 1)
            {
                if (p_sv->when_used >= p_sv->when_alloc)
                {
                    errmsg = rnx_load_grow_when(p_sv);
                    if (errmsg)
                        goto fail_errmsg;
                }

                p_range = &p_sv->when[p_sv->when_used++];
                p_range->start = out->epoch_used - 1;
            }
            p_range->end = out->epoch_used;

            /* Do we need to grow the observation array? */
            if (p_sv->obs_used >= p_sv->obs_alloc)
            {
                errmsg = rnx_load_grow_obs(out, p_sv);
                if (errmsg)
                    goto fail_errmsg;
            }

            /* Save the observations, each under its header code. */
            jj = p->sats[ii].obs_0;
            n_fields = layout.n_fields[sys_id & 31];
            if (n_fields != p->n_obs[p->sats[ii].system & 31])
            {
                snprintf(out->error, sizeof out->error,
                    "parser read %d observations for %s, but %d types are in effect",
                    p->n_obs[p->sats[ii].system & 31], p_sv->id, n_fields);
                errmsg = out->error;
                goto fail_errmsg;
            }
            if (n_fields < p_sys->n_obs)
            {
                /* Header codes no longer in effect are blank. */
                for (kk = 0; kk < p_sys->n_obs; ++kk)
                {
                    if (p_sv->start[kk] >= 0)
                    {
                        ofs = p_sv->start[kk] + p_sv->obs_used;
                        out->obs[ofs] = INT64_MIN;
                        out->lli[ofs] = ' ';
                        out->ssi[ofs] = ' ';
                    }
                }
            }
            for (ll = 0; ll < n_fields; ++ll)
            {
                kk = layout.field[sys_id & 31][ll];
                obs = p->obs[jj + ll];
                lli = p->lli[jj + ll];
                ssi = p->ssi[jj + ll];

                /* A signal gets a column once it has anything to hold.  A
                 * blank observation can still have indicators.  Values from
                 * SRNX may be beyond what RINEX text can hold. */
                if (p_sv->start[kk] < 0)
                {
                    if (obs == INT64_MIN && lli == ' ' && ssi == ' ')
                        continue;
                    errmsg = rnx_load_alloc_obs(out, p_sv, kk);
                    if (errmsg)
                        goto fail_errmsg;
                }
                ofs = p_sv->start[kk] + p_sv->obs_used;
                out->obs[ofs] = obs;
                out->lli[ofs] = lli;
                out->ssi[ofs] = ssi;
            }

            ++p_sv->obs_used;
        }
    }
    if (res < 0)
    {
        strncpy(out->error, p->errmsg, sizeof out->error - 1);
        errmsg = out->error;
        goto fail_errmsg;
    }

    /* Clean up and exit. */
    rinex_layout_free(&layout);
    p->destroy(p);
    return NULL;

fail_errmsg:
    rinex_layout_free(&layout);
    free_rinex_data(out);
    p->destroy(p);
    return errmsg;
}

/** Removes the text of flag-1 epochs from the events of \a data. */
static void drop_restart_events(struct rinex_data *data)
{
    int ii, used = 0;

    for (ii = 0; ii < data->event_used; ++ii)
    {
        if (rnx_event_is_restart(data->event[ii].text,
            (size_t)data->event[ii].text_len, data->rinex_version))
            free(data->event[ii].text);
        else
            data->event[used++] = data->event[ii];
    }
    data->event_used = used;
}

/** Removes from \a sv, one of the satellites of \a data, its observations
 * at flag-1 epochs.  \a new_idx[] maps epochs to their new indices. */
static void drop_restart_obs(struct rinex_data *data,
    struct rinex_satellite_data *sv, int n_obs, const int *new_idx)
{
    int ii, jj, ei, from = 0, to = 0, n_when = 0;

    for (ii = 0; ii < sv->when_used; ++ii)
    {
        struct rinex_range range = sv->when[ii];

        for (ei = range.start; ei < range.end; ++ei, ++from)
        {
            if (data->epoch[ei].flag == '1')
                continue;
            for (jj = 0; jj < n_obs; ++jj)
            {
                int start = sv->start[jj];
                if (start < 0)
                    continue;
                data->obs[start + to] = data->obs[start + from];
                data->lli[start + to] = data->lli[start + from];
                data->ssi[start + to] = data->ssi[start + from];
            }
            ++to;

            /* This never has more ranges than were read so far. */
            if (!n_when || sv->when[n_when - 1].end != new_idx[ei])
                sv->when[n_when++].start = new_idx[ei];
            sv->when[n_when - 1].end = new_idx[ei] + 1;
        }
    }
    sv->when_used = n_when;
    sv->obs_used = to;

    /* A signal without any values or indicators has no column. */
    for (jj = 0; jj < n_obs; ++jj)
    {
        int start = sv->start[jj];
        for (ii = 0; start >= 0 && ii < to; ++ii)
            if (data->obs[start + ii] != INT64_MIN
                || data->lli[start + ii] != ' ' || data->ssi[start + ii] != ' ')
                break;
        if (ii == to)
            sv->start[jj] = -1;
    }
}

int rinex_settle_restarts(struct rinex_data *data, int as_events)
{
    int *new_idx;
    int ii, sys, used = 0;

    if (!as_events)
    {
        drop_restart_events(data);
        return 0;
    }

    /* new_idx[] counts the epochs to keep before each old index. */
    new_idx = malloc(((size_t)data->epoch_used + 1) * sizeof *new_idx);
    if (!new_idx)
        return ENOMEM;
    for (ii = 0; ii < data->epoch_used; ++ii)
    {
        new_idx[ii] = used;
        used += data->epoch[ii].flag != '1';
    }
    new_idx[ii] = used;

    for (sys = 0; sys < 32; ++sys)
    {
        const struct rinex_system_data *p_sys = &data->sys[sys];
        for (ii = p_sys->sv.start; ii < p_sys->sv.end; ++ii)
            if (data->sv[ii])
                drop_restart_obs(data, data->sv[ii], p_sys->n_obs, new_idx);
    }
    for (ii = 0; ii < data->event_used; ++ii)
        data->event[ii].epoch_index = new_idx[data->event[ii].epoch_index];
    for (ii = 0; ii < data->epoch_used; ++ii)
        if (data->epoch[ii].flag != '1')
            data->epoch[new_idx[ii]] = data->epoch[ii];
    data->epoch_used = used;
    free(new_idx);
    return 0;
}

const char *rinex_load_file(const char *filename, struct rinex_data *out)
{
    return rinex_load_file_flags(filename, out, 0);
}

const char *rinex_load_file_flags(const char *filename, struct rinex_data *out,
    int flags)
{
    struct rinex_stream *stream;
    const char *err;
    char magic[4];
    int fd, res;

    /* Probe file type by reading the first 4 bytes. */
    fd = open(filename, O_RDONLY);
    if (fd < 0)
        return strerror(errno);
    /* Loading SRNX by column is faster, but supports no flags. */
    if (!flags && read(fd, magic, 4) == 4 && !memcmp(magic, "SRNX", 4))
    {
        static char msgbuf[300];
        close(fd);
        res = srnx_load(filename, out);
        if (!res) return NULL;
        snprintf(msgbuf, sizeof msgbuf, "%d: %s", res, out->error);
        return msgbuf;
    }
    close(fd);

    /* Load it one epoch at a time. */
    stream = rinex_mmap_stream(filename);
    if (!stream)
        return "unable to open file";
    err = rinex_load_flags(stream, out, flags);
    stream->destroy(stream);
    return err;
}
