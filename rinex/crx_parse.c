/** crx_parse.c - Compressed RINEX parsing utilities.
 * Copyright 2023 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rnx_priv.h"

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/** crx_parse_int64 parses a signed decimal integer.
 * \param[out] p_out Receives the parsed value.
 * \param[in] s Input pointer, positioned at the first character.
 * \returns Pointer past the parsed number, or NULL if there are no
 *   digits or the value does not fit in 63 bits.
 */
static const char *crx_parse_int64(int64_t *p_out, const char *s)
{
    int64_t val = 0;
    int neg = 0;

    if (*s == '-') { neg = 1; s++; }
    if (*s < '0' || *s > '9') return NULL;
    while (*s >= '0' && *s <= '9')
    {
        if (val > (INT64_MAX - 9) / 10) return NULL;
        val = val * 10 + (*s++ - '0');
    }
    *p_out = neg ? -val : val;
    return s;
}

/** crx_ensure_obs ensures the CRX parser can hold at least \a n
 * observation slots in obs/lli/ssi/order/diff/sat_flags.
 *
 * \param[in,out] crx The compressed-RINEX object.
 * \param[in] n Minimum total number of observations to allow for \a crx.
 */
static rinex_error_t crx_ensure_obs(struct crx_v23_parser *crx, int n)
{
    struct rnx_v234_parser *p = &crx->base;
    int old_alloc, new_alloc;

    if (n <= p->obs_alloc)
        return RINEX_SUCCESS;

    old_alloc = p->obs_alloc;
    new_alloc = old_alloc ? old_alloc : 500;
    while (new_alloc < n)
        new_alloc *= 2;

    p->base.lli = realloc(p->base.lli, new_alloc);
    p->base.ssi = realloc(p->base.ssi, new_alloc);
    p->base.obs = realloc(p->base.obs, new_alloc * sizeof(int64_t));
    crx->state = realloc(crx->state, new_alloc * sizeof(struct obs_state));
    crx->prev_state = realloc(crx->prev_state, new_alloc * sizeof(struct obs_state));
    if (!p->base.lli || !p->base.ssi || !p->base.obs
        || !crx->state || !crx->prev_state)
    {
        rnx_errorf(&crx->base.base, "allocation failed for %d CRX observations", new_alloc);
        free(p->base.lli);
        free(p->base.ssi);
        free(p->base.obs);
        free(crx->state);
        free(crx->prev_state);
        return RINEX_ERR_SYSTEM;
    }
    p->obs_alloc = new_alloc;

    /* Zero-fill new slots. */
    memset(crx->state + old_alloc, 0, (new_alloc - old_alloc) * sizeof(struct obs_state));

    return RINEX_SUCCESS;
}

/** Return the length of \a s up to its line break, at most \a max, for
 * quoting in error messages.
 */
static int crx_quote_len(const char *s, int max)
{
    int len;

    for (len = 0; len < max && s[len] != '\n' && s[len] != '\0'; ++len)
        continue;
    return len;
}

/** crx_update_arc applies one CRX differential field, at \a s, to \a st.
 *
 * The field is either an arc initialization "N&value", with difference
 * order N from 0 to 5, or a difference that continues the current arc.
 * In an order-0 arc every value is absolute.  This is shared by the
 * observations and the receiver clock offset.
 *
 * \param[in,out] p Parser, for error messages.
 * \param[in,out] st Differential state for the field.
 * \param[in] s Start of the field (not a blank).
 * \returns Pointer past the field's digits, or NULL (with \a p->errmsg
 *   set) if the field is malformed, continues an arc that was never
 *   initialized, or makes a difference or the value overflow; \a st is
 *   then unchanged.
 */
static const char *crx_update_arc(
    struct rinex_parser *p,
    struct obs_state *st,
    const char *s)
{
    struct obs_state next;
    const char *end;
    int64_t val;
    int cur_order, overflow = 0;

    if (s[1] == '&')
    {
        end = crx_parse_int64(&val, s + 2);
        if (s[0] < '0' || s[0] > '5' || !end)
        {
            rnx_errorf(p, "bad arc initialization: %.*s",
                crx_quote_len(s, 24), s);
            return NULL;
        }
        st->order = s[0] - '0';
        st->used = 1;
        st->value = val;
        return end;
    }

    end = crx_parse_int64(&val, s);
    if (!end)
    {
        rnx_errorf(p, "bad arc continuation: %.*s", crx_quote_len(s, 24), s);
        return NULL;
    }
    if (st->used == 0)
    {
        rnx_errorf(p, "arc continuation without initialization: %.*s",
            crx_quote_len(s, 24), s);
        return NULL;
    }
    if (st->order == 0)
    {
        st->value = val;
        return end;
    }

    /* Fill the differences up to the arc's order, then keep replacing
     * the highest-order one; integrate back down to the value.  Work on
     * a copy, so that an overflow (only possible with values far beyond
     * any real observation) leaves the state unchanged.
     */
    next = *st;
    cur_order = next.used - 1;
    if (cur_order < next.order)
    {
        next.diff[cur_order] = val;
        next.used = cur_order + 2;
    }
    else
    {
        next.diff[next.order - 1] = val;
    }
    switch (next.used)
    {
    case 6: overflow |= __builtin_add_overflow(next.diff[3], next.diff[4], &next.diff[3]); /* fall through */
    case 5: overflow |= __builtin_add_overflow(next.diff[2], next.diff[3], &next.diff[2]); /* fall through */
    case 4: overflow |= __builtin_add_overflow(next.diff[1], next.diff[2], &next.diff[1]); /* fall through */
    case 3: overflow |= __builtin_add_overflow(next.diff[0], next.diff[1], &next.diff[0]); /* fall through */
    case 2: overflow |= __builtin_add_overflow(next.value, next.diff[0], &next.value);
    }
    if (overflow)
    {
        rnx_errorf(p, "arc value overflows: %.*s", crx_quote_len(s, 24), s);
        return NULL;
    }
    *st = next;
    return end;
}

/** crx_decompress_obs decompresses one satellite's observation line.
 *
 * Splits the line into n_obs fields separated by spaces, then applies
 * differential decompression.
 * The remainder of the line after n_obs fields is the flag string,
 * processed with repair semantics.
 *
 * \param[in,out] crx The compressed-RINEX object.
 * \param[in] line Start of the satellite's observation data line.
 * \param[in] base Index into diff/order arrays for this satellite's first obs.
 * \param[in] n_obs Number of observables for this satellite's system.
 * \param[in] is_init True if this is an initialization epoch.
 * \param[in] crinex1 True for CRINEX 1, where a blank field's flags are
 *   blank; CRINEX 3 keeps them independently of the field, as CRX2RNX
 *   4.2.0 does.
 * \returns Pointer past the newline, or NULL on parse error.
 */
static const char *crx_decompress_obs(
    struct crx_v23_parser *crx,
    const char *line,
    int base,
    int n_obs,
    int is_init,
    int crinex1)
{
    struct rinex_parser *p = &crx->base.base;
    int ii, d;
    const char *s = line;

    /* Split the line into n_obs fields using the reference convention:
     * walk character by character; each space or end-of-line terminates
     * a field.  Consecutive spaces produce empty fields (= missing obs).
     * After n_obs fields, remaining characters are the flag string.
     *
     * This matches crx2rnx.c getdiff() behavior exactly.
     */
    for (ii = 0, d = base; ii < n_obs; ++ii, ++d)
    {
        if (*s == ' ' || *s == '\n' || *s == '\0')
        {
            /* Empty field: observation is missing/blank. */
            crx->state[d].used = 0;
            p->obs[d] = INT64_MIN;
        }
        else
        {
            /* Arc initialization ("N&value") or continuation. */
            if (crinex1 && s[1] == '&' && crx->state[d].used == 0)
            {
                crx->state[d].lli = ' ';
                crx->state[d].ssi = ' ';
            }
            s = crx_update_arc(p, &crx->state[d], s);
            if (!s)
                return NULL;
            p->obs[d] = crx->state[d].value;
        }

        /* Advance past the field separator (space). */
        if (*s == ' ')
            s++;
    }

    /* Everything from s to next_line is the flag string, LLIs and SSIs. */
    for (ii = 0, d = base; ii < n_obs; ++ii, ++d)
    {
        if (*s == '\n' || *s == '\0')
        {
            if (is_init)
                crx->state[d].lli = ' ';
        }
        else
        {
            if (*s == '&')
                crx->state[d].lli = ' ';
            else if (is_init || *s != ' ')
                crx->state[d].lli = *s;
            s++;
        }

        if (*s == '\n' || *s == '\0')
        {
            if (is_init)
                crx->state[d].ssi = ' ';
        }
        else
        {
            if (*s == '&')
                crx->state[d].ssi = ' ';
            else if (is_init || *s != ' ')
                crx->state[d].ssi = *s;
            s++;
        }

        p->lli[d] = (crinex1 && crx->state[d].used == 0) ? ' ' : crx->state[d].lli;
        p->ssi[d] = (crinex1 && crx->state[d].used == 0) ? ' ' : crx->state[d].ssi;
    }

    while (*s != '\n' && *s != '\0')
        s++;
    if (*s == '\n')
        s++;
    return s;
}

/** crx_line_space ensures \a crx->epoch_text can hold \a line_len
 * characters and a NUL, keeping its contents (initially empty).
 */
static int crx_line_space(struct crx_v23_parser *crx, int line_len)
{
    char *text;

    if (crx->epoch_alloc <= line_len)
    {
        int new_len = crx->epoch_alloc * 2;
        if (new_len <= line_len)
            new_len = line_len + 1;
        text = realloc(crx->epoch_text, new_len);
        if (!text)
        {
            rnx_errorf(&crx->base.base, "allocation failed for epoch line of length %d", new_len);
            return RINEX_ERR_SYSTEM;
        }
        if (!crx->epoch_text)
            text[0] = '\0';
        crx->epoch_text = text;
        crx->epoch_alloc = new_len;
    }

    return 0;
}

/** crx_repair_epoch applies the delta epoch line \a line (\a line_len
 * characters) to \a crx->epoch_text, as CRX2RNX's repair() does: a
 * space keeps the old character, '&' makes it a space, and anything
 * else replaces it.  Old text past the end of \a line is kept, and old
 * text shorter than \a line is first padded with spaces.  Trailing
 * spaces are then removed.
 */
static int crx_repair_epoch(struct crx_v23_parser *crx, const char *line,
    int line_len)
{
    int ii, old_len, err;

    err = crx_line_space(crx, line_len);
    if (err)
        return err;
    old_len = strlen(crx->epoch_text);
    if (old_len < line_len)
    {
        memset(crx->epoch_text + old_len, ' ', line_len - old_len);
        crx->epoch_text[line_len] = '\0';
        old_len = line_len;
    }

    for (ii = 0; ii < line_len; ++ii)
    {
        if (line[ii] == '&')
            crx->epoch_text[ii] = ' ';
        else if (line[ii] != ' ')
            crx->epoch_text[ii] = line[ii];
    }

    while (old_len > 0 && crx->epoch_text[old_len - 1] == ' ')
        old_len--;
    crx->epoch_text[old_len] = '\0';

    return 0;
}

/** crx_v2_build_sattbl builds a satellite reorder table.
 *
 * Compares the new satellite list (in epoch_text at offset 32) with the
 * previous one (in prev_svs), and fills sattbl[i] with the index of the
 * i-th new satellite in the old list, or -1 if it is new.
 *
 * \param[in,out] crx CRX parser.
 * \param[in] prev_svs Previous satellite list (2 bytes each: sys + PRN).
 * \param[in] n_prev Number of satellites in the previous epoch.
 * \param[out] sattbl Receives the reorder table, length n_new.
 * \param[in] n_new Number of satellites in the new epoch.
 * \returns Zero on success, non-zero on invalid satellite ID.
 */
static int crx_v2_build_sattbl(
    struct crx_v23_parser *crx,
    const char *prev_svs,
    int n_prev,
    int *sattbl,
    int n_new)
{
    const char *pos = crx->epoch_text + 32;
    int ii, jj;
    char sys;
    unsigned char svn;

    for (ii = 0; ii < n_new; ++ii, pos += 3)
    {
        if (rnx_parse_satid(&crx->base.base, &sys, &svn, pos))
        {
            return 1;
        }
        sattbl[ii] = -1;
        for (jj = 0; jj < n_prev; ++jj)
        {
            if (prev_svs[2 * jj + 0] == sys && prev_svs[2 * jj + 1] == svn)
            {
                sattbl[ii] = jj;
                break;
            }
        }
    }

    return 0;
}

/** crx_v2_read_obs reads and decompresses observations for a v2 CRX epoch.
 *
 * Reads the clock offset line plus n_sats observation lines from the
 * stream, handles satellite reordering via sattbl, and calls
 * crx_decompress_obs for each satellite.
 *
 * \param crx CRX parser.
 * \param is_init True for initialization epochs.
 * \param sattbl Satellite reorder table (or NULL for init epochs).
 * \returns rinex_error_t status code.
 */
static rinex_error_t crx_v2_read_obs(
    struct crx_v23_parser *crx,
    int is_init,
    const int *sattbl)
{
    struct rnx_v234_parser *p = &crx->base;
    struct rinex_parser *p_ = &p->base;
    const char *obs, *pos;
    int res, ii, nn, n_sats, n_obs;
    rinex_error_t err;

    n_sats = p_->epoch.n_sats;
    n_obs = p_->n_obs[' ' & 31]; /* v2: uniform observation count */

    /* Read n_sats observation lines (clock offset was already consumed
     * as part of the 2-line epoch header read in crx_read_v2).
     */
    res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, n_sats);
    if (res <= RINEX_EOF)
    {
        return res;
    }
    obs = p_->stream->buffer + p->parse_ofs;

    /* Ensure sats array capacity. */
    err = rnx_ensure_sats(p);
    if (err != RINEX_SUCCESS)
    {
        p->parse_ofs = res;
        return err;
    }

    /* Ensure obs/diff arrays capacity. */
    nn = n_sats * n_obs;
    err = crx_ensure_obs(crx, nn);
    if (err != RINEX_SUCCESS)
    {
        p->parse_ofs = res;
        return err;
    }

    /* Build satellite info and decompress each satellite's line.
     * For delta epochs with satellite reordering, we need to copy
     * diff state from old positions to new positions.
     */
    if (!is_init && sattbl)
    {
        /* Swap state and prev_state so we can read old data from
         * prev_state while writing the shuffled result into state.
         */
        struct obs_state *tmp = crx->prev_state;
        crx->prev_state = crx->state;
        crx->state = tmp;

        for (ii = 0; ii < n_sats; ++ii)
        {
            int new_base = ii * n_obs;
            if (sattbl[ii] >= 0)
            {
                int old_base = sattbl[ii] * n_obs;
                memcpy(crx->state + new_base, crx->prev_state + old_base, n_obs * sizeof(struct obs_state));
            }
            else
            {
                memset(crx->state + new_base, 0, n_obs * sizeof(struct obs_state));
            }
        }
    }
    else if (is_init)
    {
        /* Reset all diff state. */
        memset(crx->state, 0, p->obs_alloc * sizeof(struct obs_state));
    }

    /* Parse the satellite list from epoch_text and decompress. */
    pos = crx->epoch_text + 32;
    nn = 0;
    for (ii = 0; ii < n_sats; ++ii)
    {
        /* V2 epoch header has 12 SVs per line; continuation lines
         * start at position 32 after the epoch header line.
         * In the epoch_text, the full SV list is contiguous at pos 32+.
         */
        if (rnx_parse_satid(p_, &p_->sats[ii].system, &p_->sats[ii].number, pos))
        {
            p->parse_ofs = res;
            return RINEX_ERR_BAD_FORMAT;
        }
        p_->sats[ii].obs_0 = nn;
        pos += 3;

        obs = crx_decompress_obs(crx, obs, nn, n_obs, is_init, 1);
        if (!obs)
        {
            p->parse_ofs = res;
            return RINEX_ERR_BAD_FORMAT;
        }
        nn += n_obs;
    }

    /* Save the current satellite list for the next epoch's reordering.
     * Store in p->base.buffer as packed 2-byte entries (sys + binary PRN).
     */
    while (p->buffer_alloc < n_sats * 2)
        p->buffer_alloc <<= 1;
    p_->buffer = realloc(p_->buffer, p->buffer_alloc);
    if (!p_->buffer)
    {
        rnx_errorf(p_, "allocation failed for CRX reorder buffer of length %d", p->buffer_alloc);
        p->parse_ofs = res;
        return RINEX_ERR_SYSTEM;
    }
    for (ii = 0; ii < n_sats; ++ii)
    {
        p_->buffer[2 * ii + 0] = p_->sats[ii].system;
        p_->buffer[2 * ii + 1] = p_->sats[ii].number;
    }
    p_->buffer_len = n_sats * 2;

    p->parse_ofs = res;
    return RINEX_SUCCESS;
}

/** crx_parse_picosec applies the CRINEX 3.1 picosecond text difference
 * \a s (ending at a newline) to \a crx->picosec, as CRX2RNX's repair()
 * does: a space keeps the old character, '&' clears it, and any other
 * character replaces it.  The result must be five digits.
 *
 * \returns 0 on success, RINEX_ERR_BAD_FORMAT (with an error message)
 *   if the difference or the result is malformed.
 */
static int crx_parse_picosec(struct crx_v23_parser *crx, const char *s)
{
    struct rinex_parser *p_ = &crx->base.base;
    char *ps = crx->picosec;
    char field[6];
    int ii, len;

    for (len = 0; s[len] != '\n' && s[len] != '\0'; ++len)
    {
        /* no operation */
    }
    if (len > 5)
    {
        rnx_errorf(p_, "overlong picoseconds in clock offset line: %.*s",
            crx_quote_len(s, 24), s);
        return RINEX_ERR_BAD_FORMAT;
    }
    for (ii = 0; ii < len; ++ii)
    {
        if (ps[ii] == '\0')
        {
            ps[ii] = (s[ii] == '&') ? ' ' : s[ii];
            ps[ii + 1] = '\0';
        }
        else if (s[ii] == '&')
        {
            ps[ii] = ' ';
        }
        else if (s[ii] != ' ')
        {
            ps[ii] = s[ii];
        }
    }

    /* A shorter result copies its NUL, which rnx_v34_parse_ps() rejects. */
    field[0] = ' ';
    memcpy(field + 1, ps, 5);
    if (rnx_v34_parse_ps(&p_->epoch, field, 6))
    {
        rnx_errorf(p_, "bad picoseconds in clock offset line: %.*s",
            crx_quote_len(s, 24), s);
        return RINEX_ERR_BAD_FORMAT;
    }
    return 0;
}

/** crx_parse_clock parses a CRX receiver clock offset line.
 *
 * The clock line uses the same N&VALUE / delta format as individual
 * observations (see crx_update_arc()): an empty line means no clock
 * offset (zero), N&VALUE is an arc init at order N, and a bare integer
 * is a differential update.  The values count units of the last decimal
 * place that RINEX prints for the clock offset: 1e-9 s (F12.9) for
 * RINEX 2, so \a scale is 1000, and 1e-12 s (F15.12) for RINEX 3/4, so
 * \a scale is 1.
 *
 * In CRINEX 3.1, the clock offset (which may be empty) can be followed
 * by a space and a text difference of the epoch's picosecond digits
 * (see crx_parse_picosec()).  Once seen, those digits apply to each
 * later epoch until changed.
 *
 * \returns 0 on success, RINEX_ERR_BAD_FORMAT (with an error message)
 *   if the line is malformed.
 */
static int crx_parse_clock(
    struct crx_v23_parser *crx,
    const char *s,
    int64_t scale
)
{
    struct rinex_parser *p_ = &crx->base.base;
    struct obs_state *clk = &crx->clk_state;
    const char *end;

    if (*s == '\n' || *s == '\0' || *s == ' ')
    {
        clk->used = 0;
        p_->epoch.clock_offset = 0;
        end = s;
        if (!crx->has_picosec)
        {
            return 0;
        }
    }
    else
    {
        end = crx_update_arc(p_, clk, s);
        if (!end)
        {
            return RINEX_ERR_BAD_FORMAT;
        }
        if (*end != '\n' && *end != '\0' && !(crx->has_picosec && *end == ' '))
        {
            rnx_errorf(p_, "unexpected text in clock offset line: %.*s",
                crx_quote_len(s, 24), s);
            return RINEX_ERR_BAD_FORMAT;
        }
        if (__builtin_mul_overflow(clk->value, scale, &p_->epoch.clock_offset))
        {
            rnx_errorf(p_, "clock offset overflows: %.*s", crx_quote_len(s, 24), s);
            return RINEX_ERR_BAD_FORMAT;
        }
    }

    if (*end == ' ')
    {
        return crx_parse_picosec(crx, end + 1);
    }
    if (crx->picosec[0] != '\0')
    {
        return crx_parse_picosec(crx, end);
    }
    return 0;
}

/** crx_read_v2 reads an observation data record from \a p_. */
static rinex_error_t crx_read_v2(struct rinex_parser *p_)
{
    struct crx_v23_parser *crx = (struct crx_v23_parser *)p_;
    struct rnx_v234_parser *p = &crx->base;
    const char *line;
    int res, err, line_len, ii;

    /* CRXv2 epoch headers have the full satellite list on a single line
     * (no 12-per-line continuation lines), followed by one clock line.
     * Read the first line; the clock is consumed separately below.
     */
    res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, 1);
    if (res <= RINEX_EOF)
        return res;
    line = p_->stream->buffer + p->parse_ofs;
    line_len = strchr(line, '\n') - line;

    /* What is the line format? */
    if (line[0] == ' ' && crx->need_init)
    {
        rnx_errorf(p_, "expected initialization line after special event, got %.*s",
            crx_quote_len(line, 40), line);
        return RINEX_ERR_BAD_FORMAT;
    }
    else if (line[0] == ' ') /* delta header line */
    {
        int old_n_sats = p_->epoch.n_sats;

        /* Apply the update(s) to the epoch header in epoch_text. */
        err = crx_repair_epoch(crx, line, line_len);
        if (err < 0)
            return err;

        /* Parse the timestamp, epoch flag, etc. */
        err = rnx_v2_parse_time(p, crx->epoch_text);
        if (err < 0)
        {
            return err;
        }

        /* Ensure sattab is large enough. */
        if (crx->sattab_alloc < p_->epoch.n_sats)
        {
            int new_alloc = crx->sattab_alloc ? crx->sattab_alloc : 64;
            while (new_alloc < p_->epoch.n_sats)
                new_alloc *= 2;
            crx->sattab = realloc(crx->sattab, new_alloc * sizeof(int));
            if (!crx->sattab)
            {
                rnx_errorf(p_, "allocation failed for satellite table of length %d", new_alloc);
                return RINEX_ERR_SYSTEM;
            }
            crx->sattab_alloc = new_alloc;
        }

        /* Build satellite reorder table for delta epochs. */
        if (crx_v2_build_sattbl(crx, p_->buffer, old_n_sats,
            crx->sattab, p_->epoch.n_sats))
        {
            return RINEX_ERR_BAD_FORMAT;
        }

        /* Advance past the epoch header line, parse the clock line. */
        p->parse_ofs = res;
        res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, 1);
        if (res <= RINEX_EOF)
        {
            return RINEX_ERR_BAD_FORMAT;
        }
        err = crx_parse_clock(crx, p_->stream->buffer + p->parse_ofs, 1000);
        p->parse_ofs = res;
        if (err < 0)
        {
            return err;
        }

        /* Read and decompress the observations. */
        return crx_v2_read_obs(crx, 0, crx->sattab);
    }
    else if (line[0] != '&' || line_len < 32) /* must be a full init header */
    {
        rnx_errorf(p_, "expected full initialization line, got %.*ds", line_len, line);
        return RINEX_ERR_BAD_FORMAT;
    }
    else if (line[28] == '6')
    {
        /* CRX2RNX passes cycle slip records (like special events) through
         * uncompressed, as RINEX text with '&' in column 1, and
         * rnx_v2_read_record() reads them as RINEX 2 (after making room
         * for the observations here).  RNX2CRX copies only n_sats lines,
         * which is the RINEX 2 layout when there are at most 12
         * satellites and 5 observation types; it fails for other files.
         */
        int n_obs = p_->n_obs[' ' & 31];

        crx->need_init = 1;
        if (parse_uint(&ii, line + 29, 3) == 0)
        {
            err = crx_ensure_obs(crx, ii * n_obs);
            if (err != RINEX_SUCCESS)
                return err;
        }
        return rnx_v2_read_record(p, res);
    }
    else if (line[28] == '0' || line[28] == '1')
    {
        /* Observation epoch: copy the header line to epoch_text. */
        crx->need_init = 0;
        err = crx_line_space(crx, line_len + 1);
        if (err < 0)
            return err;
        crx->epoch_text[0] = ' ';
        memcpy(crx->epoch_text + 1, line + 1, line_len - 1);
        crx->epoch_text[line_len] = '\0';

        /* Parse the timestamp, epoch flag, etc. */
        err = rnx_v2_parse_time(p, crx->epoch_text);
        if (err < 0)
        {
            return err;
        }

        /* Advance past the epoch header line, parse the clock line. */
        p->parse_ofs = res;
        res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, 1);
        if (res <= RINEX_EOF)
        {
            return RINEX_ERR_BAD_FORMAT;
        }
        err = crx_parse_clock(crx, p_->stream->buffer + p->parse_ofs, 1000);
        p->parse_ofs = res;
        if (err < 0)
        {
            return err;
        }

        /* Read and decompress observations (full initialization). */
        return crx_v2_read_obs(crx, 1, NULL);
    }
    else /* epoch flag 2-5: special event record */
    {
        int n_lines, eol;

        /* Reconstruct the header line into epoch_text, same as a full
         * initialization epoch, so the timestamp/flag/line-count fields
         * can be parsed exactly as rnx_read_v2() parses them for the
         * uncompressed sibling file.
         */
        err = crx_line_space(crx, line_len + 1);
        if (err < 0)
            return err;
        crx->epoch_text[0] = ' ';
        memcpy(crx->epoch_text + 1, line + 1, line_len - 1);
        crx->epoch_text[line_len] = '\0';

        /* Parse the timestamp, epoch flag and line-count fields. */
        err = rnx_v2_parse_time(p, crx->epoch_text);
        if (err < 0)
        {
            return err;
        }
        n_lines = p_->epoch.n_sats;

        /* Skip the marker line + n_lines following header records. */
        eol = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, n_lines + 1);
        if (eol <= RINEX_EOF)
        {
            return RINEX_ERR_BAD_FORMAT;
        }
        err = rnx_copy_text(p, eol);
        if (err == RINEX_SUCCESS)
        {
            /* Replace leading '&' with a space to be RINEX. */
            p->base.buffer[0] = ' ';
            p->parse_ofs = eol;
            crx->need_init = 1;
            err = rnx_event_obs_types(p);
        }
        return err;
    }
}

/** crx_v34_parse_epoch parses the epoch fields from crx->epoch_text.
 * \returns 0 on success, negative rinex_error_t on failure.
 */
static int crx_v34_parse_epoch(struct crx_v23_parser *crx)
{
    struct rnx_v234_parser *p = &crx->base;
    const char *line = crx->epoch_text;
    int n_sats, line_len;

    line_len = strlen(line);
    if (line_len < 35 || line[0] != '>'
        || line[31] < '0' || line[31] > '6'
        || parse_uint(&n_sats, line + 32, 3)
        || rnx_v34_parse_time(&p->base.epoch, line))
    {
        rnx_errorf(&crx->base.base, "failed to parse epoch line: %.*s",
            (line_len < 35) ? line_len : 35, line);
        return RINEX_ERR_BAD_FORMAT;
    }

    p->base.epoch.flag = line[31];
    p->base.epoch.n_sats = n_sats;

    /* Unlike a RINEX 3 epoch line, a CRX v3 epoch line holds the
     * satellite list from column 42, and the receiver clock offset is on
     * the following line (see crx_read_v34()).
     */
    p->base.epoch.clock_offset = 0;

    return 0;
}

/** crx_copy_event copies a CRX v3 special event record into
 * \a crx->base.base.buffer: the epoch line (from #epoch_text), then the
 * event's own lines, from the stream at #parse_ofs up to \a eol_ofs.
 * This matches what rnx_read_v34() leaves for the same record.
 */
static rinex_error_t crx_copy_event(struct crx_v23_parser *crx, int eol_ofs)
{
    struct rnx_v234_parser *p = &crx->base;
    int head_len = strlen(crx->epoch_text);
    int body_len = eol_ofs - (int)p->parse_ofs;
    int len = head_len + 1 + body_len;

    while (p->buffer_alloc < len)
    {
        p->buffer_alloc <<= 1;
    }
    p->base.buffer = realloc(p->base.buffer, p->buffer_alloc);
    if (!p->base.buffer)
    {
        rnx_errorf(&p->base, "allocation failed for buffer of length %d", p->buffer_alloc);
        return RINEX_ERR_SYSTEM;
    }
    memcpy(p->base.buffer, crx->epoch_text, head_len);
    p->base.buffer[head_len] = '\n';
    memcpy(p->base.buffer + head_len + 1,
        p->base.stream->buffer + p->parse_ofs, body_len);
    p->base.buffer_len = len;
    return RINEX_SUCCESS;
}

/** crx_read_v34 reads an observation data record from \a p_. */
static rinex_error_t crx_read_v34(struct rinex_parser *p_)
{
    struct crx_v23_parser *crx = (struct crx_v23_parser *)p_;
    struct rnx_v234_parser *p = &crx->base;
    const char *line, *obs;
    int res, line_len, ii, nn, n_sats, n_obs_sys, is_init, old_n_sats;
    rinex_error_t err;

    /* Get the epoch header line, skipping escape lines ('&' in column 1),
     * which CRINEX 3 allows (and CRX2RNX skips) before any epoch line. */
    for (;;)
    {
        res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, 1);
        if (res <= RINEX_EOF)
            return res;
        line = p_->stream->buffer + p->parse_ofs;
        if (line[0] != '&')
            break;
        p->parse_ofs = res;
    }
    line_len = strchr(line, '\n') - line;

    if (line_len < 2)
    {
        rnx_errorf(&crx->base.base, "line too short: %.*s", line_len, line);
        p->parse_ofs = res;
        return RINEX_ERR_BAD_FORMAT;
    }

    is_init = (line[0] == '>');
    old_n_sats = p_->epoch.n_sats;

    if (!is_init && crx->need_init)
    {
        rnx_errorf(p_, "expected initialization line after special event, got %.*s",
            crx_quote_len(line, 40), line);
        p->parse_ofs = res;
        return RINEX_ERR_BAD_FORMAT;
    }
    else if (is_init && line_len >= 35 && line[31] == '6')
    {
        /* CRX2RNX passes cycle slip records (like special events) through
         * as RINEX text, so read this one as RINEX, after making room
         * for its observations.
         */
        int max_obs = 0;

        crx->need_init = 1;
        for (ii = 0; ii < 32; ++ii)
        {
            if (max_obs < p_->n_obs[ii])
                max_obs = p_->n_obs[ii];
        }
        if (parse_uint(&n_sats, line + 32, 3) == 0)
        {
            err = crx_ensure_obs(crx, n_sats * max_obs);
            if (err != RINEX_SUCCESS)
                return err;
        }
        return rnx_v34_read_record(p, res);
    }

    if (is_init)
    {
        crx->need_init = 0;
        /* Full initialization: copy entire epoch line to epoch_text. */
        err = crx_line_space(crx, line_len);
        if (err < 0)
        {
            p->parse_ofs = res;
            return err;
        }
        memcpy(crx->epoch_text, line, line_len);
        crx->epoch_text[line_len] = '\0';
    }
    else
    {
        /* Delta: apply repair to epoch_text. */
        err = crx_repair_epoch(crx, line, line_len);
        if (err < 0)
        {
            p->parse_ofs = res;
            return err;
        }
    }

    /* Parse epoch fields from epoch_text. */
    err = crx_v34_parse_epoch(crx);
    if (err < 0)
    {
        p->parse_ofs = res;
        return err;
    }
    n_sats = p_->epoch.n_sats;
    p->parse_ofs = res;

    /* Handle special events (flag 2-5).  As for rnx_read_v34(), the
     * buffer holds the epoch line and then the event's n_sats lines.
     */
    if (p_->epoch.flag >= '2' && p_->epoch.flag <= '5')
    {
        /* An event's epoch line is plain RINEX, so any picosecond digits
         * are in it rather than on a clock offset line. */
        line_len = strlen(crx->epoch_text);
        if (rnx_v34_parse_ps(&p_->epoch, crx->epoch_text + 56,
            line_len > 56 ? line_len - 56 : 0))
        {
            rnx_errorf(p_, "picoseconds have bad format: %s", crx->epoch_text);
            return RINEX_ERR_BAD_FORMAT;
        }
        res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, n_sats);
        if (res <= RINEX_EOF)
        {
            return RINEX_ERR_BAD_FORMAT;
        }
        err = crx_copy_event(crx, res);
        p->parse_ofs = res;
        crx->need_init = 1;
        if (err == RINEX_SUCCESS)
            err = rnx_event_obs_types(p);
        return err;
    }

    /* Read clock offset line + n_sats observation lines. */
    res = rnx_get_newlines(p_, &p->parse_ofs, NULL, 0, 1 + n_sats);
    if (res <= RINEX_EOF)
    {
        return RINEX_ERR_BAD_FORMAT;
    }
    obs = p_->stream->buffer + p->parse_ofs;

    /* Decode the clock offset line, then skip past it. */
    if (crx_parse_clock(crx, obs, 1) < 0)
    {
        p->parse_ofs = res;
        return RINEX_ERR_BAD_FORMAT;
    }
    obs = memchr(obs, '\n', res - p->parse_ofs);
    if (!obs)
    {
        rnx_errorf(p_, "missing EOL for clock offset line");
        p->parse_ofs = res;
        return RINEX_ERR_BAD_FORMAT;
    }
    obs++;

    /* Ensure sats array is large enough. */
    err = rnx_ensure_sats(p);
    if (err != RINEX_SUCCESS)
    {
        p->parse_ofs = res;
        return err;
    }

    /* Count total observation slots needed (and validate satellite IDs). */
    nn = 0;
    for (ii = 0; ii < n_sats; ++ii)
    {
        const char *pos = crx->epoch_text + 41 + 3 * ii;
        char sys;
        unsigned char num;
        if (rnx_parse_satid(&crx->base.base, &sys, &num, pos))
        {
            p->parse_ofs = res;
            return RINEX_ERR_BAD_FORMAT;
        }
        nn += p_->n_obs[sys & 31];
    }

    /* Ensure observation arrays are large enough. */
    err = crx_ensure_obs(crx, nn);
    if (err != RINEX_SUCCESS)
    {
        p->parse_ofs = res;
        return err;
    }

    /* On init epochs, reset diff state for all slots.
     * On delta epochs, shuffle diff state to match the new satellite
     * order.  p_->sats[] still holds the previous epoch's satellites.
     */
    if (is_init)
    {
        memset(crx->state, 0, p->obs_alloc * sizeof(struct obs_state));
    }
    else
    {
        int new_nn, jj, old_nn, old_n_obs;
        struct obs_state *tmp;

        /* Swap state and prev_state so we can read old data from
         * prev_state while writing the shuffled result into state.
         */
        tmp = crx->prev_state;
        crx->prev_state = crx->state;
        crx->state = tmp;

        new_nn = 0;
        for (ii = 0; ii < n_sats; ++ii)
        {
            char sys = crx->epoch_text[41 + 3 * ii];
            unsigned char svn = (crx->epoch_text[42 + 3 * ii] - '0') * 10
                              + (crx->epoch_text[43 + 3 * ii] - '0');
            n_obs_sys = p_->n_obs[sys & 31];

            /* Find this satellite in the old list. */
            old_nn = 0;
            for (jj = 0; jj < old_n_sats; ++jj)
            {
                old_n_obs = p_->n_obs[p_->sats[jj].system & 31];
                if (p_->sats[jj].system == sys
                    && p_->sats[jj].number == svn)
                {
                    memcpy(crx->state + new_nn,
                           crx->prev_state + old_nn,
                           n_obs_sys * sizeof(struct obs_state));
                    break;
                }
                old_nn += old_n_obs;
            }
            if (jj == old_n_sats)
            {
                memset(crx->state + new_nn, 0,
                       n_obs_sys * sizeof(struct obs_state));
            }
            new_nn += n_obs_sys;
        }
    }

    /* Decompress each satellite's observation line. */
    nn = 0;
    for (ii = 0; ii < n_sats; ++ii)
    {
        char sys = crx->epoch_text[41 + 3 * ii];
        unsigned char svn = (crx->epoch_text[42 + 3 * ii] - '0') * 10
                          + (crx->epoch_text[43 + 3 * ii] - '0');
        n_obs_sys = p_->n_obs[sys & 31];

        p_->sats[ii].system = sys;
        p_->sats[ii].number = svn;
        p_->sats[ii].obs_0 = nn;

        obs = crx_decompress_obs(crx, obs, nn, n_obs_sys, is_init, 0);
        if (!obs)
        {
            p->parse_ofs = res;
            return RINEX_ERR_BAD_FORMAT;
        }
        nn += n_obs_sys;
    }

    p->parse_ofs = res;
    return RINEX_SUCCESS;
}

/** crx_free_v23 deallocates \a p_, which must be a crx_v23_parser. */
void crx_free_v23(struct rinex_parser *p_)
{
    struct crx_v23_parser *p = (struct crx_v23_parser *)p_;

    free(p->sattab);
    free(p->prev_state);
    free(p->state);
    free(p->epoch_text);
    rnx_free_v23(p_);
}

const char *crx_open_v23(
    struct crx_v23_parser *crx,
    struct rinex_stream *stream)
{
    const char *err;
    int ofs;

    /* Sanity check the format. */
    if (memcmp("COMPACT RINEX FORMAT", stream->buffer + 20, 20))
    {
        return "Unexpected CRX header line";
    }

    /* Find the RINEX VERSION / TYPE line to get the RINEX version. */
    ofs = rnx_find_header(stream->buffer, stream->size, rnx_version_type, 21);
    if (ofs < 1)
    {
        return "Could not find RINEX VERSION / TYPE";
    }

    err = rnx_open_v23(&crx->base, stream, ofs);
    if (err)
    {
        return err;
    }
    else if (crx->base.base.read == rnx_read_v2)
    {
        if (memcmp("1.0 ", stream->buffer, 4))
        {
            err = "Expected CRINEX 1.0 for RINEX v2.x";
        }
        else
        {
            crx->base.base.read = crx_read_v2;
        }
    }
    else if (crx->base.base.read == rnx_read_v34)
    {
        if (memcmp("3.0 ", stream->buffer, 4) && memcmp("3.1 ", stream->buffer, 4))
        {
            err = "Expected CRINEX 3.0 or 3.1 for RINEX v3.x/v4.x";
        }
        else
        {
            crx->has_picosec = stream->buffer[2] == '1';
            crx->base.base.read = crx_read_v34;
        }
    }
    else
    {
        err = "Unsupported RINEX version for CRX";
    }

    /* Allocate decompression fields when we successfully set a CRX reader. */
    if (!err)
    {
        crx->epoch_alloc = 200;
        crx->epoch_text = calloc(crx->epoch_alloc, 1);
        crx->state = calloc(crx->base.obs_alloc, sizeof(struct obs_state));
        crx->prev_state = calloc(crx->base.obs_alloc, sizeof(struct obs_state));
        if (!crx->epoch_text || !crx->state || !crx->prev_state)
        {
            err = "Memory allocation failed";
        }
    }

    return err;
}
