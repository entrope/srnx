/** rnx_priv.c - Private utility functions for RINEX parsing.
 * Copyright 2020 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rnx_priv.h"
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Documentation comment in rnx_priv.h. */
const char *rnx_errorf(struct rinex_parser *p, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(p->errmsg, sizeof p->errmsg, fmt, ap);
    va_end(ap);
    return p->errmsg;
}

/* Documentation comment in rnx_priv.h. */
void *rnx_memmem
(
    const char *haystack, size_t h_size,
    const char *needle, size_t n_size
)
{
    const char *ptr;

    if (n_size == 0)
        return (void *)haystack;
    if (n_size > h_size)
        return NULL;

    for (ptr = haystack; ptr <= haystack + h_size - n_size; ++ptr)
    {
        ptr = memchr(ptr, needle[0], haystack + h_size - n_size - ptr + 1);
        if (!ptr)
        {
            return NULL;
        }

        if (!memcmp(ptr, needle, n_size))
        {
            return (void *)ptr;
        }
    }

    return NULL;
}

/* Documentation comment in rnx_priv.h. */
int rnx_copy_text(
    struct rnx_v234_parser *p,
    int eol_ofs
)
{
    p->base.buffer_len = eol_ofs - p->parse_ofs;

    while (p->buffer_alloc < p->base.buffer_len)
    {
        p->buffer_alloc <<= 1;
    }
    p->base.buffer = realloc(p->base.buffer, p->buffer_alloc);
    if (!p->base.buffer)
    {
        rnx_errorf(&p->base, "allocation failed for buffer of length %d", p->buffer_alloc);
        return RINEX_ERR_SYSTEM;
    }
    memcpy(p->base.buffer, p->base.stream->buffer + p->parse_ofs,
        p->base.buffer_len);
    return RINEX_SUCCESS;
}

/* Documentation comment in rnx_priv.h. */
int rnx_find_header
(
    const char in[],
    size_t in_size,
    const char header[],
    size_t sizeof_header
)
{
    char *pos;
    size_t ofs = 0, ii, pos_ofs;

    if (sizeof_header < 2 || sizeof_header > 21)
        return RINEX_ERR_BAD_FORMAT;

    while (1)
    {
        pos = rnx_memmem(in + ofs, in_size - ofs, header, sizeof_header - 1);
        if (!pos)
        {
            return RINEX_ERR_BAD_FORMAT;
        }
        pos_ofs = pos - in;
        if (pos_ofs < 60 || (pos_ofs > 60 && pos[-61] != '\n'))
        {
            ofs = (pos - in) + 1;
            continue;
        }

        for (ii = sizeof_header - 1; ii < 20 && ii < in_size - pos_ofs; ++ii)
        {
            if (pos[ii] != ' ')
            {
                break;
            }
        }
        if (ii >= in_size - pos_ofs || pos[ii] != '\n')
        {
            ofs = (pos - in) + ii;
            continue;
        }

        return pos - in - 60;
    }
}

RNX_RESOLVE(int, get_n_newlines,
    (struct rinex_parser *p, uint64_t whence, int n_lines),
    (p, whence, n_lines),
    avx2, neon)

/* Documentation comment in rnx_priv.h. */
int rnx_get_newlines(
    struct rinex_parser *p,
    uint64_t *p_whence,
    int *p_body_ofs,
    int n_header,
    int n_body
)
{
    int ii = *p_whence, jj, res;

    /* rnx_get_n_newlines() cannot find zero lines (it returns 0, the
     * same as for too few), so a part with no lines (such as an epoch
     * with no satellites, or an event with no records) ends where it
     * starts.
     */
    if (n_header > 0)
    {
        ii = rnx_get_n_newlines(p, ii, n_header);
        if (ii > 0)
        {
            *p_body_ofs = ii;
            jj = n_body > 0 ? rnx_get_n_newlines(p, ii, n_body) : ii;
        }
        else
        {
            jj = 0;
        }
    }
    else
    {
        jj = n_body > 0 ? rnx_get_n_newlines(p, ii, n_body) : ii;
    }
    if (jj > 0)
    {
        return jj;
    }

    /* We should advance the stream (reading more data) and try again,
     * but if there is no old data to discard, we must have hit EOF.
     */
    if (*p_whence == 0)
    {
        rnx_errorf(p, "EOF before reading %d+%d newlines, whence=0",
            n_header, n_body);
        return RINEX_EOF;
    }

    res = p->stream->advance(p->stream, BLOCK_SIZE, *p_whence);
    if (res)
    {
        rnx_errorf(p, "failed to advance stream for %d+%d newlines, whence="PRIu64,
            n_header, n_body, *p_whence);
        errno = res;
        return RINEX_ERR_SYSTEM;
    }
    *p_whence = 0;

    return rnx_get_newlines(p, p_whence, p_body_ofs, n_header, n_body);
}

/* Documentation comment in rnx_priv.h. */
int parse_fixed
(
    int64_t *p_out,
    const char *start,
    int width,
    int frac
)
{
    int64_t accum;
    int negate;
    int point;
    int ii;

    /* Skip leading whitespace. */
    ii = 0;
    point = width - frac;
    while ((ii < point - 1) && (start[ii] == ' '))
    {
        ++ii;
    }

    /* Is there a minus sign? */
    negate = 0;
    if ((ii < point - 1) && (start[ii] == '-'))
    {
        negate = 1;
        ++ii;
    }

    /* Get any remaining digits. */
    accum = 0;
    for (; ii < point - 1; ++ii)
    {
        if (!isdigit(start[ii]))
        {
            return EINVAL;
        }
        accum = (accum * 10) + (start[ii] - '0');
    }

    /* Check presence of decimal place. */
    if (start[ii++] != '.')
    {
        return EINVAL;
    }

    /* Add any additional digits. */
    for (; (ii < width) && isdigit(start[ii]); ++ii)
    {
        accum = (accum * 10) + (start[ii] - '0');
    }

    /* Check trailing spaces / newline. */
    while (ii < width)
    {
        accum *= 10;
        if (start[ii] == '\n')
        {
            /* stay at the newline */
        }
        else if (start[ii++] != ' ')
        {
            return EINVAL;
        }
    }

    /* All done. */
    *p_out = negate ? -accum : accum;
    return 0;
}

/* Documentation comment in rnx_priv.h. */
int parse_uint
(
    int *p_out,
    const char *start,
    int width
)
{
    int value = 0;

    /* Skip past leading whitespace. */
    for (; width > 0 && *start == ' '; width--, start++)
    {
        /* no operation */
    }

    for (; width > 0; width--, start++)
    {
        if (!isdigit(*start))
        {
            return EINVAL;
        }

        value = value * 10 + *start - '0';
    }

    *p_out = value;
    return 0;
}

/* Documentation comment in rnx_priv.h. */
int rnx_parse_satid
(
    struct rinex_parser *p,
    char *p_sys,
    unsigned char *p_num,
    const char satid[3]
)
{
    unsigned char sys = (unsigned char)satid[0];
    unsigned char d1 = (unsigned char)satid[1];
    unsigned char d2 = (unsigned char)satid[2];

    /* Valid system letters: ' ' (GPS-only v2), 'G', 'R', 'S', 'E', 'C', 'J', 'I'.
     * The number must be two decimal digits, except that some writers
     * leave the tens digit of 1 to 9 blank.
     */
    if (d1 == ' ' && d2 >= '1' && d2 <= '9')
        d1 = '0';
    if ((sys != ' ' && sys != 'G' && sys != 'R' && sys != 'S'
        && sys != 'E' && sys != 'C' && sys != 'J' && sys != 'I')
        || d1 < '0' || d1 > '9' || d2 < '0' || d2 > '9')
    {
        rnx_errorf(p, "bad satellite id '\\x%02x%02x%02x' (%.3s)",
            satid[0], satid[1], satid[2], satid);
        return EINVAL;
    }

    *p_sys = (char)sys;
    *p_num = (d1 - '0') * 10 + (d2 - '0');
    return 0;
}
