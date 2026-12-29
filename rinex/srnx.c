/** srnx.c - Succinct RINEX reader implementation.
 * Copyright 2020 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "srnx.h"
#include "srnx_nav.h"
#include "rinex/rnx_priv.h" /* rnx_page_size, rnx_find_header(), etc. */
#include "rinex/rinex_load.h"
#include "digest.h"
#include "transpose.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if !defined(O_CLOEXEC)
# define O_CLOEXEC 0
#endif

#define MATRIX_8X   0x00
#define MATRIX_16X  0x20
#define MATRIX_32X  0x40
#define MATRIX_64X  0x60
#define MATRIX_128X 0x80
#define BLOCK_ABSENT  0xFD
#define BLOCK_ZERO    0xFE
#define BLOCK_SLEB128 0xFF

/** srnx_system_info holds information about a satellite system's
 * observations in a file.
 */
struct srnx_system_info
{
    /** Observation codes for this system. */
    struct srnx_obs_code *code;

    /** Number of codes in #code. */
    int codes_len;
};

/** srnx_column is a fully decoded observation column, cached by its
 * reader so that chunks predicted from it need not decode it again.
 */
struct srnx_column
{
    /** Next cached column. */
    struct srnx_column *next;

    /** Satellite and observation index of this column. */
    struct srnx_satellite_name name;
    int obs_idx;

    /** Predictor kind of the column's chunk (0 for SOCD). */
    int kind;

    /** Number of values, and the values (INT64_MIN when absent). */
    uint64_t n_values;
    int64_t *values;
};

/* Doc comment in srnx.h. */
struct srnx_reader
{
    /** Pointer to the memory-mapped file data. */
    const char *data;

    /** Valid length of #data, excluding the file digest and one chunk
     * digest.  (This means it is just past the end of the last valid
     * chunk, simplifying bounds checking.)
     */
    size_t data_size;

    /** Mapped length of #data. */
    size_t data_mapped;

    /** SRNX major version number. */
    int major;

    /** SRNX minor version number. */
    int minor;

    /** Enumerated identifier for chunk digests. */
    int chunk_digest;

    /** Enumerated identifier for the file-level digest. */
    int file_digest;

    /** Offset of the RHDR chunk. */
    int rhdr_offset;

    /** Offset of the first chunk after SRNX, RHDR and SDIR. */
    int next_offset;

    /** Offset of the SDIR chunk, if any. */
    int64_t sdir_offset;

    /** Offset of the ADIR chunk, or zero if there is none.  Files from
     * older writers may have an arbitrary value here. */
    uint64_t adir_offset;

    /** Nonzero if the SRNX chunk has data after the fields that we know. */
    int header_extra;

    /** Offset of the EPOC or EPO2 chunk, if any; negative if unknown. */
    int64_t epoc_offset;

    /** Offset of the first EVTF chunk, if any; negative if unknown. */
    int64_t evtf_offset;

    /** Number of epochs that the epoch chunk says it has; negative until
     * srnx_count_epochs() reads it. */
    int64_t n_epochs;

    /** Index of satellite systems into #sys_info.
     * This is indexed by the LSBs of the satellite system letter.
     */
    uint8_t sys_idx[32];

    /** Information about the n'th satellite system(s).
     * \a sys_info[0] is reserved for unsupported systems.
     */
    struct srnx_system_info sys_info[33];

    /** Decoded columns cached for predictions and SSI references,
     * hashed by satellite and observation index. */
    struct srnx_column *columns[64];

    /** Chunks that srnx_prepare_columns() has started to decode. */
    struct soc_fields *prepared;

    /** Epoch timestamps in ticks (from rnx_epoch_ticks()) for rate
     * predictors, or NULL until first needed. */
    int64_t *epoch_ticks;

    /** Number of entries in #epoch_ticks. */
    size_t epoch_ticks_len;

    /** Receiver clock columns from the RCLK chunk, one after another with
     * #epoch_ticks_len values each, or NULL until first needed. */
    int64_t *clocks;

    /** Number of columns in #clocks. */
    int n_clocks;

    /** Nonzero if the epochs are in an EPO2 chunk (picosecond times)
     * rather than EPOC; valid after srnx_get_epochs() succeeds. */
    int epo2;

    /** errmsg describes why a read failed. */
    char errmsg[160];
};

/* Doc comment in srnx.h. */
struct srnx_obs_reader
{
    /** SRNX reader that this reader is associated with. */
    struct srnx_reader *parent;

    /** Number of valid elements in #obs. */
    unsigned short obs_valid;

    /** Order of delta coding (0 to 7 inclusive). */
    unsigned char order;

    /** When block_left > 0, what type is the block? */
    unsigned char block_code;

    /** Read pointer within #obs. */
    int obs_idx;

    /** Observation scaling value. */
    unsigned int scale;

    /** If we are in the middle of decoding a block of observations, how
     * many are left?
     */
    int block_left;

    /** Number of observation values in the SOCD chunk. */
    uint64_t n_values;

    /** Offset of (RLE-compressed) LLI indicator block, relative to \a parent->data. */
    uint64_t lli_offset;

    /** Offset of next observation read position, relative to \a parent->data. */
    uint64_t data_offset;

    /** End of SOCD payload. */
    uint64_t data_end;

    /** Delta coding state vector.
     *
     * \a delta[0] is the last raw value to be written to \a obs,
     * \a delta[1] is \a delta[0] minus the previous raw value written,
     * \a delta[2] is \a delta[1] minus the previous \a delta[1],
     * and so forth, up to \a delta[order] .
     */
    int64_t delta[8];

    /** For a SOC2 or SOC3 chunk: every decoded observation value (#n_values
     * entries, INT64_MIN when absent); NULL for a SOCD chunk, which is
     * decoded incrementally into #obs instead. */
    int64_t *column;

    /** For a SOC2 or SOC3 chunk: next index into #column. */
    uint64_t column_idx;

    /** For a SOC2 or SOC3 chunk: predictor kind. */
    int pred_kind;

    /** For a SOC2 or SOC3 chunk: 1 + the SSI reference's observation index, or 0. */
    int ssi_ref;

    /** For a SOC2 or SOC3 chunk: offset of the SSI RLE's length, relative to
     * \a parent->data. */
    uint64_t ssi_offset;

    /** Satellite whose observations this reader holds. */
    struct srnx_satellite_name name;

    /** Decoded observation values. */
    int64_t obs[256];
};

/* Doc comment in srnx.h. */
const char *srnx_error(const struct srnx_reader *srnx)
{
    return srnx->errmsg[0] ? srnx->errmsg : NULL;
}

/** Formats error text into \a srnx->errmsg, returning a pointer to it. */
static const char *srnx_errorf(struct srnx_reader *srnx, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(srnx->errmsg, sizeof srnx->errmsg, fmt, ap);
    va_end(ap);
    return srnx->errmsg;
}

/** Decodes a ULEB128 from \a *d, returning it and advancing \a *d.
 * This does not check bounds, but reads at most ten bytes, so a caller can
 * check \a *d after reading a few of these: RINEX_EXTRA bytes after the
 * file are readable.  Bits beyond the 64th of a corrupt value are ignored. */
static uint64_t uleb128(const char **d)
{
    uint64_t accum = 0;
    int shift = 0;
    unsigned char ch;

    do {
        ch = (unsigned char)*(*d)++;
        if (shift < 64)
            accum |= (uint64_t)(ch & 127) << shift;
        shift += 7;
    } while ((ch & 128) && shift < 70);

    return accum;
}

/** Decodes a SLEB128 from \a *d, returning it and advancing \a *d. */
static int64_t sleb128(const char **d)
{
    uint64_t ul = uleb128(d);
    return (int64_t)(ul >> 1) ^ -(int64_t)(ul & 1);
}

/** Decodes a ULEB128 at \a *p that must end by \a end, advancing \a *p.
 * Returns SRNX_CORRUPT if it does not, or does not fit in 64 bits. */
static int epoc_uleb128(const char **p, const char *end, uint64_t *value)
{
    uint64_t result = 0;
    unsigned int shift;
    for (shift = 0; shift <= 63 && *p < end; shift += 7)
    {
        unsigned char byte = (unsigned char)*(*p)++;
        if (shift == 63 && byte > 1)
            return SRNX_CORRUPT;
        result |= (uint64_t)(byte & 127) << shift;
        if (!(byte & 128))
        {
            *value = result;
            return 0;
        }
    }
    return SRNX_CORRUPT;
}

/** Like epoc_uleb128(), but for a SLEB128, which uses ZigZag encoding. */
static int epoc_sleb128(const char **p, const char *end, int64_t *value)
{
    uint64_t u;
    if (epoc_uleb128(p, end, &u))
        return SRNX_CORRUPT;
    *value = (int64_t)(u >> 1) ^ -(int64_t)(u & 1);
    return 0;
}

/** Verifies the per-chunk digest of the chunk with its FOURCC at \a chunk_start.
 *
 * \returns 0 if the digest matches (or the reader's digest id is 0);
 *   \a SRNX_BAD_DIGEST on mismatch; \a SRNX_CORRUPT if the reader's
 *   digest id is not supported by this build.
 */
static int verify_chunk_digest(
    struct srnx_reader *srnx,
    const char *chunk_start
)
{
    unsigned char computed[64];
    const char *rptr;
    int digest_len, payload_len;

    if (srnx->chunk_digest == 0)
        return 0;

    /* Skip the FOURCC + ULEB128 payload_len bytes. */
    rptr = chunk_start + 4;
    payload_len = uleb128(&rptr);
    rptr += payload_len;

    digest_len = rnx_digest(srnx->chunk_digest, chunk_start,
        rptr - chunk_start, computed);
    if (digest_len < 0)
    {
        srnx_errorf(srnx, "unsupported per-chunk digest type %d", srnx->chunk_digest);
        return SRNX_CORRUPT;
    }

    if (memcmp(computed, rptr, (size_t)digest_len))
    {
        srnx_errorf(srnx, "per-chunk digest mismatch");
        return SRNX_BAD_DIGEST;
    }

    return 0;
}

/* Doc comment in srnx.h. */
int srnx_verify_file_digest(struct srnx_reader *srnx)
{
    unsigned char computed[64];
    int file_dig_len, chunk_dig_len, digest_end;

    if (!srnx || !srnx->data)
        return SRNX_BAD_STATE;

    if (srnx->file_digest == 0)
        return 0;

    file_dig_len = rnx_digest_length(srnx->file_digest);
    chunk_dig_len = rnx_digest_length(srnx->chunk_digest);
    if (file_dig_len <= 0 || chunk_dig_len < 0
        || (size_t)file_dig_len > sizeof computed)
    {
        srnx_errorf(srnx, "unsupported file digest (%d) or chunk digest (%d)",
            srnx->file_digest, srnx->chunk_digest);
        return SRNX_CORRUPT;
    }

    digest_end = srnx->data_size + chunk_dig_len;
    if (rnx_digest(srnx->file_digest, srnx->data, digest_end, computed) < 0)
    {
        srnx_errorf(srnx, "file-level digest calc failed");
        return SRNX_CORRUPT;
    }

    if (memcmp(computed, srnx->data + digest_end, (size_t)file_dig_len))
    {
        srnx_errorf(srnx, "file-level digest mismatch");
        return SRNX_BAD_DIGEST;
    }
    return 0;
}

/* Parse a RINEX v2.xx file header. */
static int srnx_parse_rhdr_v2(
    struct srnx_reader *srnx,
    const char rhdr[],
    uint64_t rhdr_len
)
{
    static const char n_types_of_observ[] = "# / TYPES OF OBSERV";
    const char *line;
    int res, ii, jj, n_obs;
    char obs_type;

    /* Observation type should be 40th character of first line. */
    obs_type = rhdr[40];
    if (!strchr(" GRSEM", obs_type))
    {
        srnx_errorf(srnx, "unsupported RINEXv2 observation type '\\x%02x' (%c)",
            obs_type, obs_type);
        return SRNX_CORRUPT;
    }
    srnx->sys_idx[' ' & 31] = 1;
    srnx->sys_idx['G' & 31] = 1;
    srnx->sys_idx['C' & 31] = 1;
    srnx->sys_idx['R' & 31] = 1;
    srnx->sys_idx['S' & 31] = 1;
    srnx->sys_idx['E' & 31] = 1;
    srnx->sys_idx['J' & 31] = 1;

    /* Find the (first) # / TYPES OF OBSERV line. */
    res = rnx_find_header(rhdr, rhdr_len, n_types_of_observ, sizeof n_types_of_observ);
    if (res < 0)
    {
        srnx_errorf(srnx, "missing # / TYPES OF OBSERV");
        return SRNX_CORRUPT;
    }
    line = rhdr + res;

    /* How many observation types per satellite? */
    res = parse_uint(&n_obs, line, 6);
    if (res)
    {
        srnx_errorf(srnx, "unable to parse number of observations: %.6s", line);
        return res;
    }

    /* Allocate space for the observation code names. */
    srnx->sys_info[1].code = calloc(n_obs, sizeof *srnx->sys_info[1].code);
    if (!srnx->sys_info[1].code)
    {
        srnx_errorf(srnx, "allocation failed for observation names: %.6s", line);
        return ENOMEM;
    }

    /* Load the observation code names.
     * ii counts total observation codes loaded, jj counts per line.
     */
    for (ii = jj = 0; ii < n_obs; ++ii, ++jj)
    {
        memcpy(srnx->sys_info[1].code[ii].name, line + 10 + jj * 6, 2);
        srnx->sys_info[1].code[ii].name[2] = '\0';
        srnx->sys_info[1].code[ii].name[3] = '\0';

        /* If codes continue to next line, advance to it and check it. */
        if ((jj == 8) && (ii + 1 < n_obs))
        {
            line = strchr(line, '\n');
            if (!line || line >= rhdr + rhdr_len
                || memcmp(line + 61, n_types_of_observ, sizeof(n_types_of_observ) - 1))
            {
                srnx_errorf(srnx, "missing # / TYPES OF OBSERV continuation");
                return SRNX_CORRUPT;
            }
            ++line;
            jj = -1;
        }
    }

    srnx->sys_info[1].codes_len = n_obs;
    return 0;
}

/* Parse a RINEX v3.xx file header. */
static int srnx_parse_rhdr_v3(
    struct srnx_reader *srnx,
    const char rhdr[],
    uint64_t rhdr_len
)
{
    static const char sys_n_obs[] = "SYS / # / OBS TYPES";
    const char *line;
    int res, ii, jj, kk, n_obs;
    char sys_id;

    /* Find the (first) SYS / # / OBS TYPES line. */
    res = rnx_find_header(rhdr, rhdr_len, sys_n_obs, sizeof sys_n_obs);
    if (res < 0)
    {
        srnx_errorf(srnx, "missing SYS / # / OBS TYPES");
        return SRNX_CORRUPT;
    }
    line = rhdr + res;

    /* Keep going as long as we are processing the same headers.
     * kk counts the satellite system (srnx->sys_info[kk]).
     */
    for (kk = 1; !memcmp(line + 60, sys_n_obs, sizeof(sys_n_obs) - 1); ++kk)
    {
        if (kk > 32)
        {
            srnx_errorf(srnx, "too many satellite systems");
            return SRNX_CORRUPT;
        }

        /* How many observations for this system? */
        sys_id = line[0];
        res = parse_uint(&n_obs, line + 3, 3);
        if (res || (n_obs < 1))
        {
            srnx_errorf(srnx, "unable to aprse number of observations: %.6s", line);
            return SRNX_CORRUPT;
        }

        srnx->sys_info[kk].code = calloc(n_obs, sizeof(srnx->sys_info[0].code[0]));
        if (!srnx->sys_info[kk].code)
        {
            srnx_errorf(srnx, "allocation failed for observation names: %.6s", line);
            return ENOMEM;
        }

        /* Copy observation codes, continuing to following lines. */
        srnx->sys_idx[sys_id & 31] = kk;
        for (ii = jj = 0; ii < n_obs; ++ii, ++jj)
        {
            memcpy(srnx->sys_info[kk].code[ii].name, line + 7 + 4 * jj, 3);
            srnx->sys_info[kk].code[ii].name[3] = '\0';

            /* If codes continue to next line, advance to it and check it. */
            if ((jj == 12) && (ii + 1 < n_obs))
            {
                line = strchr(line, '\n');
                if (!line || line >= rhdr + rhdr_len
                    || memcmp(line + 61, sys_n_obs, sizeof(sys_n_obs) - 1))
                {
                    srnx_errorf(srnx, "missing SYS / # / OBS TYPES continuation");
                    return SRNX_CORRUPT;
                }
                ++line;
                jj = -1;
            }
        }

        /* Save codes_len for this system. */
        srnx->sys_info[kk].codes_len = n_obs;

        /* Advance to the next line for the outer loop check. */
        line = strchr(line, '\n');
        if (!line || line >= rhdr + rhdr_len)
            break;
        ++line;
    }

    return 0;
}

/** Parse the RINEX file header.
 *
 * \param[in] srnx SRNX reader to use.
 * \param[in] rhdr Pointer to the start of the RINEX header.
 * \param[in] rhdr_len Number of bytes in \a rhdr.
 * \returns 0 on success, positive \a errno or negative \a srnx_errno on
 *   error (setting \a srnx->errmsg).
 */
static int srnx_parse_rhdr(
    struct srnx_reader *srnx,
    const char rhdr[],
    uint64_t rhdr_len
)
{
    int ii;

    /* "RINEX VERSION / TYPE" line has RINEX version as F9.2 at 0. */
    if (memcmp(rhdr + 60, rnx_version_type, 20))
    {
        srnx_errorf(srnx, "first header should be %s", rnx_version_type);
        return SRNX_CORRUPT;
    }

    /* Initialize srnx->sys_info. */
    for (ii = 0; ii < 33; ++ii)
    {
        srnx->sys_info[ii].code = NULL;
    }

    if (!memcmp(rhdr, "     2.", 7))
    {
        return srnx_parse_rhdr_v2(srnx, rhdr, rhdr_len);
    }

    if (!memcmp(rhdr, "     3.", 7) || !memcmp(rhdr, "     4.", 7))
    {
        return srnx_parse_rhdr_v3(srnx, rhdr, rhdr_len);
    }

    srnx_errorf(srnx, "unsupported RINEX version: %.9s", rhdr);
    return SRNX_BAD_MAJOR;
}

/* Doc comment in rnx_priv.h. */
int srnx_open_buffer(
    struct srnx_reader *srnx,
    const char data[],
    size_t size,
    int flags
)
{
    const char *chunk, *rptr, *payload_end;
    size_t file_size;
    uint64_t ul, payload_len;
    int res, chunk_digest_length, file_digest_length;

    file_size = size;

    /* Check that first chunk is SRNX. */
    chunk = data;
    payload_len = 0;
    if (memcmp(chunk, "SRNX", 4))
    {
        srnx_errorf(srnx, "first chunk should be SRNX, got '\\x%02x%02x%02x%02x' (%.4s)",
            chunk[0], chunk[1], chunk[2], chunk[3], chunk);
        res = SRNX_NOT_SRNX;
        goto out;
    }
    rptr = chunk + 4;

    /* Read SRNX chunk length. */
    if (epoc_uleb128(&rptr, data + file_size, &payload_len)
        || payload_len > INT_MAX
        || payload_len >= (uint64_t)(data + file_size - rptr))
    {
        srnx_errorf(srnx, "first chunk had unreasonable length %"PRIu64, payload_len);
        res = SRNX_CORRUPT;
        goto out;
    }
    payload_end = rptr + payload_len;

    /* Read file major version number. */
    if (epoc_uleb128(&rptr, payload_end, &ul))
        goto bad_field;
    if (ul < 1 || ul > SRNX_MAX_MAJOR)
    {
        srnx_errorf(srnx, "unsupported major version %"PRIu64, ul);
        res = SRNX_BAD_MAJOR;
        goto out;
    }
    srnx->major = ul;

    /* Read file minor version number.  A newer one than we know is fine:
     * chunks that we do not recognize matter only if we need them.
     */
    if (epoc_uleb128(&rptr, payload_end, &ul))
        goto bad_field;
    if (ul > INT_MAX)
    {
        srnx_errorf(srnx, "too-large minor version %"PRIu64, ul);
        res = SRNX_CORRUPT;
        goto out;
    }
    srnx->minor = ul;

    /* Read per-chunk digest identifer. */
    if (epoc_uleb128(&rptr, payload_end, &ul))
        goto bad_field;
    if (ul > INT_MAX)
    {
        srnx_errorf(srnx, "too-large per-chunk digest %"PRIu64, ul);
        res = SRNX_CORRUPT;
        goto out;
    }
    srnx->chunk_digest = ul;
    chunk_digest_length = rnx_digest_length(srnx->chunk_digest);

    /* Read file digest identifer. */
    if (epoc_uleb128(&rptr, payload_end, &ul))
        goto bad_field;
    if (ul > INT_MAX)
    {
        srnx_errorf(srnx, "too-large file digest %"PRIu64, ul);
        res = SRNX_CORRUPT;
        goto out;
    }
    srnx->file_digest = ul;
    file_digest_length = rnx_digest_length(srnx->file_digest);
    if ((uint64_t)(rptr - data + file_digest_length
        + chunk_digest_length) > file_size)
    {
        srnx_errorf(srnx, "file too small for SRNX chunk + digest");
        res = SRNX_CORRUPT;
        goto out;
    }
    file_size -= file_digest_length + chunk_digest_length;

    /* Verify the SRNX chunk's own digest before trusting any payload
     * field we have not yet consumed (notably the SDIR offset).
     */
    res = verify_chunk_digest(srnx, data);
    if (res)
    {
        res = SRNX_CORRUPT;
        goto out;
    }

    /* Read the SDIR chunk offset (or 0 if absent). */
    if (rptr < payload_end)
    {
        if (epoc_uleb128(&rptr, payload_end, &ul)
            || ul > INT64_MAX) /* do not mistake it for "unknown" */
        {
            srnx_errorf(srnx, "SDIR offset was too large");
            res = SRNX_CORRUPT;
            goto out;
        }
        srnx->sdir_offset = (int64_t)ul;
    }

    /* Read the ADIR chunk offset.  It used to be padding, so a bad value
     * means only that there is no such chunk. */
    {
        const char *adir = rptr, *end = payload_end;
        if (epoc_uleb128(&adir, end, &srnx->adir_offset))
        {
            srnx->adir_offset = 0;
            adir = rptr;
        }
        while (adir < end)
            srnx->header_extra |= *adir++ != 0;
    }

    /* Check that the next chunk is RHDR. */
    chunk = payload_end + chunk_digest_length;
    if (!memcmp(chunk, "RHDZ", 4))
    {
        srnx_errorf(srnx, "unsupported draft of SRNX 2.0, with an RHDZ chunk");
        res = SRNX_CORRUPT;
        goto out;
    }
    if (memcmp(chunk, "RHDR", 4))
    {
        srnx_errorf(srnx, "second chunk should be RHDR, got '\\x%02x%02x%02x%02x' (%.4s)",
            chunk[0], chunk[1], chunk[2], chunk[3], chunk);
        res = SRNX_CORRUPT;
        goto out;
    }
    srnx->rhdr_offset = chunk - data;
    rptr = chunk + 4;

    /* Read RHDR chunk length. */
    if (rptr >= data + file_size
        || epoc_uleb128(&rptr, data + file_size, &payload_len)
        || payload_len > INT_MAX
        || payload_len > (uint64_t)(data + file_size - rptr))
    {
        srnx_errorf(srnx, "RHDR length too large");
        res = SRNX_CORRUPT;
        goto out;
    }

    /* Verify the RHDR chunk digest. */
    res = verify_chunk_digest(srnx, chunk);
    if (res)
    {
        goto out;
    }

    /* Parse the RINEX header. */
    res = srnx_parse_rhdr(srnx, rptr, payload_len);
    if (res)
    {
        goto out;
    }

    srnx->data = data;
    srnx->data_size = file_size;
    srnx->next_offset = (rptr - data)
        + payload_len + chunk_digest_length;

    /* Finally, check the file digest, unless suppressed. */
    if (!(flags & SRNX_OPEN_UNCHECKED) && srnx_verify_file_digest(srnx))
    {
        res = SRNX_CORRUPT;
    }

out:
    return res;

bad_field:
    srnx_errorf(srnx, "bad version or digest number in SRNX chunk");
    return SRNX_CORRUPT;
}

static void srnx_drop_prepared(struct srnx_reader *srnx);

/* Doc comment in rnx_priv.h. */
struct srnx_reader *srnx_reset(struct srnx_reader **p_srnx)
{
    struct srnx_reader *srnx;
    uint64_t ul;

    /* Either clean up old srnx_reader, or allocate a new one. */
    srnx = *p_srnx;
    if (srnx)
    {
        if (srnx->data && srnx->data_mapped)
        {
            munmap((void *)srnx->data, srnx->data_mapped);
        }

        for (ul = 0; ul < 33; ++ul)
        {
            free(srnx->sys_info[ul].code);
        }

        for (ul = 0; ul < 64; ++ul)
        {
            while (srnx->columns[ul])
            {
                struct srnx_column *col = srnx->columns[ul];
                srnx->columns[ul] = col->next;
                free(col->values);
                free(col);
            }
        }
        srnx_drop_prepared(srnx);
        free(srnx->epoch_ticks);
        free(srnx->clocks);
    }
    else
    {
        srnx = malloc(sizeof *srnx);
        if (!srnx)
        {
            return NULL;
        }
        *p_srnx = srnx;
    }
    memset(srnx, 0, sizeof *srnx);
    srnx->data = NULL;
    srnx->sdir_offset = -1;
    srnx->epoc_offset = -1;
    srnx->evtf_offset = -1;
    srnx->n_epochs = -1;
    return srnx;
}

/* Doc comment in srnx.h. */
void srnx_close(struct srnx_reader *srnx)
{
    if (srnx)
    {
        srnx_reset(&srnx);
        free(srnx);
    }
}

/* Doc comment in srnx.h. */
int srnx_open(struct srnx_reader **p_srnx, const char filename[], int flags)
{
    struct srnx_reader *srnx;
    struct stat sbuf;
    void *addr;
    size_t file_size, tot_len;
    int fd, res;

    srnx = srnx_reset(p_srnx);
    if (!srnx)
    {
        return ENOMEM;
    }

    /* Open the requested file. */
    fd = open(filename, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        srnx_errorf(srnx, "error opening file: %s", strerror(errno));
        return errno;
    }

    /* Find its size. */
    res = fstat(fd, &sbuf);
    if (res < 0)
    {
        res = errno;
        srnx_errorf(srnx, "unable to fstat file: %s", strerror(res));
        close(fd);
        return res;
    }
    file_size = sbuf.st_size;

    /* Memory-map the file. */
    tot_len = (file_size + RINEX_EXTRA + rnx_page_size - 1) & -rnx_page_size;
    addr = rnx_mmap_padded(fd, 0, file_size, tot_len);
    if (addr == MAP_FAILED)
    {
        res = errno;
        srnx_errorf(srnx, "mmap failed: %s", strerror(errno));
        close(fd);
        return res;
    }
    close(fd);

    res = srnx_open_buffer(srnx, addr, file_size, flags);
    if (res == 0)
    {
        srnx->data_mapped = tot_len;
    }
    else
    {
        munmap(addr, tot_len);
    }
    return res;
}

/* Doc comment in srnx.h. */
int srnx_peek_version(const char *data, size_t size, int *major, int *minor)
{
    const char *ptr, *end;
    uint64_t payload_len, ul_major, ul_minor;

    if (size < 4 || memcmp(data, "SRNX", 4))
        return SRNX_NOT_SRNX;
    ptr = data + 4;
    end = data + size;
    if (epoc_uleb128(&ptr, end, &payload_len)
        || epoc_uleb128(&ptr, end, &ul_major)
        || epoc_uleb128(&ptr, end, &ul_minor)
        || ul_major > INT_MAX || ul_minor > INT_MAX)
        return SRNX_CORRUPT;
    *major = (int)ul_major;
    *minor = (int)ul_minor;
    return 0;
}

/* Doc comment in srnx.h. */
int srnx_get_header(
    struct srnx_reader *srnx,
    const char **p_rhdr,
    size_t *rhdr_len
)
{
    if (!srnx->rhdr_offset)
    {
        srnx_errorf(srnx, "missing RHDR in file");
        return SRNX_BAD_STATE;
    }

    *p_rhdr = srnx->data + srnx->rhdr_offset + 4;
    *rhdr_len = uleb128(p_rhdr);
    return 0;
}

/** Reads the length of the chunk at \a offset, which can be any number.
 *
 * The format allows a payload of any length, but this library rejects one
 * of more than INT_MAX bytes, so that an int can hold any length within it.
 *
 * \param[in] srnx SRNX file to read.
 * \param[in] offset File offset of the chunk's FOURCC.
 * \param[out] p_payload Receives pointer to the chunk's payload.
 * \param[out] p_len Receives length of the chunk's payload.
 * \returns Zero if all of the chunk is in the file, else SRNX_CORRUPT.
 */
static int srnx_chunk_length(
    struct srnx_reader *srnx,
    uint64_t offset,
    const char **p_payload,
    uint64_t *p_len
)
{
    const char *ptr, *end = srnx->data + srnx->data_size;

    if (offset < srnx->data_size && srnx->data_size - offset >= 5)
    {
        ptr = srnx->data + offset + 4;
        if (!epoc_uleb128(&ptr, end, p_len) && *p_len <= (uint64_t)(end - ptr))
        {
            if (*p_len > INT_MAX)
            {
                srnx_errorf(srnx, "unsupported payload of more than 2 GiB in"
                    " chunk at %"PRIu64, offset);
                return SRNX_CORRUPT;
            }
            *p_payload = ptr;
            return 0;
        }
    }
    srnx_errorf(srnx, "overlong payload in chunk at %"PRIu64, offset);
    return SRNX_CORRUPT;
}

/** Return the next \a fourcc chunk after \a offset in \a srnx.
 *
 * \param[in] srnx SRNX file to read.
 * \param[in] fourcc Four-character code identifying the chunk type.
 * \param[in] whence Starting offset to search at.  Must be a chunk start.
 * \param[out] p_payload Receives pointer to target chunk's payload.
 * \param[out] p_len Receives length of chunk's payload.
 * \param[out] p_start If not NULL, receives the offset of the chunk start.
 * \param[out] p_next If not NULL, receives the offset of the next chunk.
 * \returns Zero on success, else \a SRNX_CORRUPT or \a SRNX_NO_CHUNK.
 */
static int srnx_find_chunk(
    struct srnx_reader *srnx,
    const char fourcc[4],
    uint64_t whence,
    const char **p_payload,
    uint64_t *p_len,
    int64_t *p_start,
    uint64_t *p_next
)
{
    const char *chunk, *rptr;
    uint64_t payload_len;
    int chunk_digest_length;

    chunk_digest_length = rnx_digest_length(srnx->chunk_digest);
    while (whence + 4 < srnx->data_size)
    {
        chunk = srnx->data + whence;
        if (srnx_chunk_length(srnx, whence, &rptr, &payload_len))
            return SRNX_CORRUPT;
        if (!memcmp(chunk, fourcc, 4))
        {
            int err = verify_chunk_digest(srnx, chunk);
            if (err)
                return err;
            *p_payload = rptr;
            *p_len = payload_len;
            if (p_start)
            {
                *p_start = whence;
            }
            if (p_next)
            {
                *p_next = rptr - srnx->data + payload_len + chunk_digest_length;
            }
            return 0;
        }
        whence = rptr - srnx->data + payload_len + chunk_digest_length;
    }

    srnx->errmsg[0] = '\0';
    return SRNX_NO_CHUNK;
}

/** Return the first \a fourcc chunk in in \a srnx, which may be at \a *p_start.
 *
 * \param[in] srnx SRNX file to read.
 * \param[in] fourcc Four-character code identifying the chunk type.
 * \param[in,out] p_start Pointer to the offset of the chunk start.
 * \param[out] p_payload Receives pointer to target chunk's payload.
 * \param[out] p_len Receives length of chunk's payload.
 * \param[out] p_next If not NULL, receives the offset of the next chunk.
 * \returns Zero on success, else \a SRNX_CORRUPT or \a SRNX_NO_CHUNK.
 */
static int srnx_find_chunk_cached(
    struct srnx_reader *srnx,
    const char fourcc[4],
    int64_t *p_start,
    const char **p_payload,
    uint64_t *p_len,
    uint64_t *p_next
)
{
    /* Is it known to be absent? */
    if (*p_start == 0)
    {
        return SRNX_NO_CHUNK;
    }

    /* Do we know where it is? */
    if (*p_start > 0)
    {
        const char *chunk;
        int err;

        if ((uint64_t)*p_start >= srnx->data_size)
        {
            srnx->errmsg[0] = '\0';
            return SRNX_NO_CHUNK;
        }

        chunk = srnx->data + *p_start;
        if (memcmp(chunk, fourcc, 4))
        {
            srnx_errorf(srnx, "expected %c%c%c%c at %"PRIi64", got %c%c%c%c",
                fourcc[0], fourcc[1], fourcc[2], fourcc[3], *p_start,
                chunk[0], chunk[1], chunk[2], chunk[3]);
            return SRNX_BAD_STATE;
        }
        if (srnx_chunk_length(srnx, (uint64_t)*p_start, &chunk, p_len))
            return SRNX_CORRUPT;

        err = verify_chunk_digest(srnx, srnx->data + *p_start);
        if (err)
            return err;

        if (p_next)
        {
            *p_next = chunk - srnx->data + *p_len
                + rnx_digest_length(srnx->chunk_digest);
        }
        *p_payload = chunk;
        return 0;
    }

    /* Search for it starting at \a srnx->next_offset. */
    return srnx_find_chunk(srnx, fourcc, srnx->next_offset, p_payload,
        p_len, p_start, p_next);
}

/** Finds a chunk whose offset came from the file.
 *
 * \param[in] srnx SRNX file to read.
 * \param[in] fourcc Four-character code that the chunk must have.
 * \param[in] offset File offset of the chunk.
 * \param[out] p_payload Receives pointer to the chunk's payload.
 * \param[out] p_len Receives length of the chunk's payload.
 * \returns Zero on success, SRNX_NO_CHUNK if there is no \a fourcc chunk
 *   at \a offset, or another non-zero error number on error.
 */
static int srnx_chunk_at(
    struct srnx_reader *srnx,
    const char fourcc[4],
    uint64_t offset,
    const char **p_payload,
    uint64_t *p_len
)
{
    const char *chunk;

    if (offset >= srnx->data_size || srnx->data_size - offset < 5)
        return SRNX_NO_CHUNK;
    chunk = srnx->data + offset;
    if (memcmp(chunk, fourcc, 4))
        return SRNX_NO_CHUNK;
    if (srnx_chunk_length(srnx, offset, p_payload, p_len))
        return SRNX_CORRUPT;
    return verify_chunk_digest(srnx, chunk);
}

/** Reads the ADIR entry at \a *p_entry and advances past it.
 *
 * \param[in] srnx SRNX file to read.
 * \param[in,out] p_entry Pointer to the entry.
 * \param[in] end End of the ADIR payload.
 * \param[out] aux Receives the chunk's FOURCC, key and offset.
 * \returns Zero on success, or SRNX_CORRUPT.
 */
static int srnx_read_adir_entry(
    struct srnx_reader *srnx,
    const char **p_entry,
    const char *end,
    struct srnx_aux *aux
)
{
    int64_t rel;

    memset(aux, 0, sizeof *aux);
    if (end - *p_entry >= 4)
    {
        memcpy(aux->fourcc, *p_entry, 4);
        *p_entry += 4;
        if (!epoc_uleb128(p_entry, end, &aux->key)
            && !epoc_sleb128(p_entry, end, &rel))
        {
            aux->offset = srnx->adir_offset + (uint64_t)rel;
            return 0;
        }
    }
    srnx_errorf(srnx, "bad auxiliary chunk directory");
    return SRNX_CORRUPT;
}

/* Doc comment in srnx.h. */
int srnx_get_aux(struct srnx_reader *srnx, int index, struct srnx_aux *aux)
{
    const char *entry, *end;
    uint64_t len;
    int res;

    memset(aux, 0, sizeof *aux);
    if (!srnx || !srnx->data || index < 0)
        return SRNX_BAD_STATE;
    srnx->errmsg[0] = '\0';
    if (!srnx->adir_offset)
        return SRNX_NO_CHUNK;
    res = srnx_chunk_at(srnx, "ADIR", srnx->adir_offset, &entry, &len);
    if (res)
        return res;

    for (end = entry + len; entry < end; )
    {
        res = srnx_read_adir_entry(srnx, &entry, end, aux);
        if (res)
            return res;
        if (index-- > 0)
            continue;
        res = srnx_chunk_at(srnx, aux->fourcc, aux->offset,
            &aux->payload, &len);
        if (res == SRNX_NO_CHUNK)
        {
            srnx_errorf(srnx, "no %.4s chunk where ADIR says it is",
                aux->fourcc);
            res = SRNX_CORRUPT;
        }
        if (res)
            return res;
        aux->payload_len = (size_t)len;
        aux->chunk = srnx->data + aux->offset;
        aux->chunk_len = (size_t)(aux->payload - aux->chunk) + (size_t)len
            + (size_t)rnx_digest_length(srnx->chunk_digest);
        aux->digest = srnx->chunk_digest;
        return 0;
    }
    return SRNX_NO_CHUNK;
}

/** Checks whether ADIR lists a chunk at \a offset. */
static int srnx_is_aux(struct srnx_reader *srnx, const char *adir,
    const char *adir_end, uint64_t offset)
{
    struct srnx_aux aux;

    while (adir < adir_end)
    {
        if (srnx_read_adir_entry(srnx, &adir, adir_end, &aux))
            return 0;
        if (aux.offset == offset)
            return 1;
    }
    return 0;
}

/** Looks for any chunk of the types in \a fourccs, which lists them one
 * right after another.  This does not check digests.
 *
 * \returns Nonzero if there is one.  A corrupt file might appear to have
 *   none.
 */
static int srnx_has_any_chunk(const struct srnx_reader *srnx,
    const char *fourccs)
{
    const char *end = srnx->data + srnx->data_size;
    const uint64_t digest_len = (uint64_t)rnx_digest_length(srnx->chunk_digest);
    uint64_t pos = (uint64_t)srnx->next_offset, len;

    while (pos < srnx->data_size && srnx->data_size - pos > 4)
    {
        const char *chunk = srnx->data + pos, *ptr = chunk + 4, *name;

        for (name = fourccs; *name; name += 4)
            if (!memcmp(chunk, name, 4))
                return 1;
        if (epoc_uleb128(&ptr, end, &len) || len > (uint64_t)(end - ptr))
            break;
        pos = (uint64_t)(ptr - srnx->data) + len + digest_len;
    }
    return 0;
}

/* Doc comment in srnx.h. */
const char *srnx_unaccounted(struct srnx_reader *srnx)
{
    static const char known[][5] = {
        "EPOC", "EPO2", "EVTF", "SATE", "SOCD", "SOC2", "SOC3", "SDIR",
        "RCLK"
    };
    const char *adir = NULL, *adir_end = NULL, *ptr;
    const char *end = srnx->data + srnx->data_size;
    uint64_t len, pos;
    size_t ii;
    int res;

    srnx->errmsg[0] = '\0';
    if (srnx->header_extra)
        return srnx_errorf(srnx, "unrecognized data in the SRNX chunk");
    if (srnx->adir_offset)
    {
        res = srnx_chunk_at(srnx, "ADIR", srnx->adir_offset, &adir, &len);
        if (res == SRNX_NO_CHUNK)
            return srnx_errorf(srnx, "unrecognized data in the SRNX chunk");
        if (res)
            return srnx->errmsg[0] ? srnx->errmsg
                : srnx_errorf(srnx, "bad ADIR chunk");
        adir_end = adir + len;
    }

    for (pos = (uint64_t)srnx->next_offset; pos < srnx->data_size;
        pos = (uint64_t)(ptr - srnx->data) + len
            + (uint64_t)rnx_digest_length(srnx->chunk_digest))
    {
        ptr = srnx->data + pos + 4;
        if (srnx->data_size - pos < 5 || epoc_uleb128(&ptr, end, &len)
            || len > (uint64_t)(end - ptr))
            return srnx_errorf(srnx, "bad chunk at %"PRIu64, pos);
        for (ii = 0; ii < sizeof known / sizeof known[0]; ++ii)
            if (!memcmp(srnx->data + pos, known[ii], 4))
                break;
        if (ii < sizeof known / sizeof known[0]
            || (adir && pos == srnx->adir_offset)
            || srnx_is_aux(srnx, adir, adir_end, pos))
            continue;
        return srnx_errorf(srnx, "unrecognized chunk at %"PRIu64
            " that ADIR does not list", pos);
    }
    return NULL;
}

/** Finds the \a index'th supported NAVM chunk of \a srnx.
 * See srnx_find_nav() for the results.
 */
static int srnx_locate_nav(
    struct srnx_reader *srnx,
    int index,
    struct srnx_aux *aux
)
{
    int ii, res;

    if (index < 0)
        return SRNX_BAD_STATE;
    for (ii = 0; !(res = srnx_get_aux(srnx, ii, aux)); ++ii)
        if (!memcmp(aux->fourcc, "NAVM", 4) && aux->key <= INT_MAX
            && srnx_nav_bits((int)aux->key) && index-- == 0)
            return 0;
    return res;
}

/* Doc comment in srnx_nav.h. */
int srnx_find_nav(
    struct srnx_reader *srnx,
    int index,
    int *p_format,
    int64_t *p_offset
)
{
    struct srnx_aux aux;
    int res;

    res = srnx_locate_nav(srnx, index, &aux);
    if (res)
        return res;
    if (p_format)
        *p_format = (int)aux.key;
    if (p_offset)
        *p_offset = (int64_t)aux.offset;
    return 0;
}

/* Doc comment in srnx_nav.h. */
int srnx_read_nav(struct srnx_reader *srnx, int index, struct srnx_nav *nav)
{
    struct srnx_aux aux;
    const char *err;
    int res;

    memset(nav, 0, sizeof *nav);
    res = srnx_locate_nav(srnx, index, &aux);
    if (res)
        return res;
    err = srnx_nav_decode(nav, aux.payload, aux.payload_len);
    if (!err && (uint64_t)nav->format != aux.key)
    {
        srnx_nav_free(nav);
        err = "NAVM chunk has a different message format than ADIR says";
    }
    if (err)
    {
        srnx_errorf(srnx, "%s", err);
        return SRNX_CORRUPT;
    }
    return 0;
}

/** Finds the EPOC or EPO2 chunk of \a srnx, setting \a srnx->epo2 to
 * say which it is.
 *
 * \param[in] srnx SRNX file to read.
 * \param[out] p_payload Receives pointer to the chunk's payload.
 * \param[out] p_len Receives length of the chunk's payload.
 * \returns Zero on success, else as for srnx_find_chunk_cached().
 */
static int srnx_find_epochs(
    struct srnx_reader *srnx,
    const char **p_payload,
    uint64_t *p_len
)
{
    int res;

    /* The SDIR chunk's offset may point at either kind. */
    srnx->epo2 = srnx->epoc_offset > 0
        && (uint64_t)srnx->epoc_offset + 4 <= srnx->data_size
        && !memcmp(srnx->data + srnx->epoc_offset, "EPO2", 4);
    res = srnx_find_chunk_cached(srnx, srnx->epo2 ? "EPO2" : "EPOC",
        &srnx->epoc_offset, p_payload, p_len, NULL);
    if (res == SRNX_NO_CHUNK && srnx->epoc_offset < 0)
    {
        res = srnx_find_chunk_cached(srnx, "EPO2", &srnx->epoc_offset,
            p_payload, p_len, NULL);
        srnx->epo2 = res == 0;
    }
    return res;
}

/* Doc comment in rnx_priv.h. */
int srnx_decode_epochs(
    struct srnx_reader *srnx,
    const char *epoc,
    const char *end,
    int epo2,
    struct rinex_epoch **p_epoch,
    size_t *p_epochs_len
)
{
    uint64_t len, idx, n_epoch, date, time, max_time;
    int64_t i64, sec, minute, day, tod, ticks;
    struct rinex_epoch *new_epochs, *epoch;
    int has_ps = 0;
    short hh_mm;

    *p_epochs_len = 0;

    /* EPOC counts time in ticks of 1e-7 seconds, EPO2 in picoseconds.
     * A time of day is (hours * 100 + minutes) * 100 seconds' worth of
     * ticks, plus seconds in ticks; it must not be after 24:60:61.
     */
    ticks = epo2 ? RNX_TICKS_PER_SEC_E12 : RNX_TICKS_PER_SEC_E7;
    minute = 60 * ticks;
    day = 1440 * minute;
    max_time = 2460 * (uint64_t)(100 * ticks) + 61 * (uint64_t)ticks;

    /* How many epochs are in this file? */
    if (epoc_uleb128(&epoc, end, &n_epoch)
        || n_epoch > INT_MAX || n_epoch > SIZE_MAX / sizeof(**p_epoch))
    {
        srnx_errorf(srnx, "over-long epoch count");
        return SRNX_CORRUPT;
    }

    /* Allocate memory for the epochs array.
     * XXX: Separately track used vs alloc'ed lengths?
     */
    if (n_epoch == 0)
    {
        if (epoc != end)
            goto corrupt;
        free(*p_epoch);
        *p_epoch = NULL;
        return 0;
    }
    new_epochs = *p_epoch
        ? realloc(*p_epoch, n_epoch * sizeof(**p_epoch))
        : calloc(n_epoch, sizeof(**p_epoch));
    if (!new_epochs)
    {
        srnx_errorf(srnx, "allocation failure for epoch array of length %"PRIu64, n_epoch);
        return ENOMEM;
    }
    *p_epoch = new_epochs;

    /* Walk over the epoch spans. */
    for (idx = 0; (idx < n_epoch) && (epoc < end); )
    {
        if (epoc_sleb128(&epoc, end, &i64) || epoc >= end)
        {
            srnx_errorf(srnx, "oversized EPOC increment");
            return SRNX_CORRUPT;
        }
        /* Convert to whole seconds? */
        if (i64 < 0)
        {
            if (i64 < -(INT64_MAX / ticks))
                goto corrupt;
            i64 *= -ticks;
        }

        if (epoc_uleb128(&epoc, end, &len)
            || epoc >= end || len >= n_epoch - idx)
        {
            srnx_errorf(srnx, "oversized EPOC count");
            return SRNX_CORRUPT;
        }

        ++len;
        if (epoc_uleb128(&epoc, end, &date) || epoc >= end || date > 99991231)
        {
            srnx_errorf(srnx, "oversize EPOC start date");
            return SRNX_CORRUPT;
        }
        /* Convert two-digit year? */
        if (date < 1000000)
        {
            date += (date < 800000) ? 20000000 : 19000000;
        }

        if (epoc_uleb128(&epoc, end, &time) || time > max_time)
        {
            srnx_errorf(srnx, "oversize EPOC start time");
            return SRNX_CORRUPT;
        }
        sec = time % (uint64_t)(100 * ticks);
        hh_mm = time / (uint64_t)(100 * ticks);
        tod = (hh_mm / 100 * 60 + hh_mm % 100) * minute + sec;

        /* Unpack this epoch span. */
        for (; len > 0; ++idx, --len)
        {
            epoch = (*p_epoch) + idx;
            epoch->yyyy_mm_dd = date;
            epoch->hh_mm = hh_mm;
            epoch->sec_e7 = sec / (ticks / RNX_TICKS_PER_SEC_E7);
            epoch->sec_ps = sec % (ticks / RNX_TICKS_PER_SEC_E7);
            has_ps |= epoch->sec_ps != 0;
            epoch->flag = '0';
            epoch->n_sats = 0;

            /* Advance the time of day.  The second after 23:59:59 is
             * the leap second 23:59:60, whatever minute the step started
             * in, and nothing in this day can follow that second, or an
             * initial time of 24:00:00.
             */
            if (len == 1)
                continue;
            if (hh_mm >= 2400 || i64 > INT64_MAX - tod || tod + i64 >= day + ticks)
                goto corrupt;
            tod += i64;
            sec = tod < day ? tod / minute : 1439;
            hh_mm = sec / 60 * 100 + sec % 60;
            sec = tod - sec * minute;
        }
    }

    if (idx != n_epoch)
        goto corrupt;

    /* Rate predictors need differences of EPO2 times to fit in 64 bits. */
    if (epo2 && !rnx_epoch_ps_span_ok(*p_epoch, n_epoch))
    {
        srnx_errorf(srnx, "EPO2 epochs span 2^63 picoseconds or more");
        return SRNX_CORRUPT;
    }

    /* RINEX either has picoseconds in every epoch or does not. */
    for (idx = 0; idx < n_epoch; ++idx)
    {
        (*p_epoch)[idx].has_ps = has_ps;
    }

    /* Walk over the receiver clock offset spans. */
    for (idx = 0; (epoc < end) && (idx < n_epoch); )
    {
        if (epoc_sleb128(&epoc, end, &i64))
        {
            srnx_errorf(srnx, "oversize EPOC clock offset value");
            return SRNX_CORRUPT;
        }

        if (epoc_uleb128(&epoc, end, &len) || len >= n_epoch - idx)
        {
            srnx_errorf(srnx, "oversize EPOC clock offset count");
            return SRNX_CORRUPT;
        }

        for (++len; len > 0; len--)
        {
            (*p_epoch)[idx++].clock_offset = i64;
        }
    }

    /* Zero the remaining receiver clock offsets. */
    for (; idx < n_epoch; ++idx)
    {
        (*p_epoch)[idx].clock_offset = 0;
    }

    /* Whatever follows a full set of clock offsets in EPO2 lists the
     * flag-1 epochs: the first one's index, then the number of epochs
     * between each and the next. */
    for (idx = 0; epo2 && epoc < end; ++idx)
    {
        if (epoc_uleb128(&epoc, end, &len) || len >= n_epoch - idx)
        {
            srnx_errorf(srnx, "invalid EPO2 list of flag-1 epochs");
            return SRNX_CORRUPT;
        }
        idx += len;
        (*p_epoch)[idx].flag = '1';
    }

    if (epoc != end)
        goto corrupt;
    *p_epochs_len = n_epoch;
    return 0;

corrupt:
    srnx_errorf(srnx, "invalid or incomplete %s payload", epo2 ? "EPO2" : "EPOC");
    return SRNX_CORRUPT;
}

/* Doc comment in srnx.h. */
int srnx_get_epochs(
    struct srnx_reader *srnx,
    struct rinex_epoch **p_epoch,
    size_t *p_epochs_len
)
{
    const char *payload;
    uint64_t len;
    int res;

    *p_epochs_len = 0;
    res = srnx_find_epochs(srnx, &payload, &len);
    if (res == SRNX_NO_CHUNK)
    {
        /* This means no epochs, if nothing depends on them. */
        if (srnx_has_any_chunk(srnx, "EPO2EPOCEVTFRCLKSATESOC3SOC2SOCD"))
        {
            srnx_errorf(srnx, "missing epoch chunk");
            return SRNX_CORRUPT;
        }
        free(*p_epoch);
        *p_epoch = NULL;
        return 0;
    }
    if (!res)
        res = srnx_decode_epochs(srnx, payload, payload + len, srnx->epo2,
            p_epoch, p_epochs_len);
    if (!res)
        srnx->n_epochs = (int64_t)*p_epochs_len;
    return res;
}

/** Reads how many epochs \a srnx has, without decoding them, into
 * \a srnx->n_epochs.  This is for chunks that refer to epochs by number, so
 * it is an error if there is no epoch chunk.
 *
 * \returns Zero on success, non-zero (but not SRNX_NO_CHUNK) on error.
 */
static int srnx_count_epochs(struct srnx_reader *srnx)
{
    const char *payload;
    uint64_t len, count;
    int res;

    if (srnx->n_epochs >= 0)
        return 0;
    res = srnx_find_epochs(srnx, &payload, &len);
    if (res == SRNX_NO_CHUNK)
    {
        srnx_errorf(srnx, "missing epoch chunk");
        return SRNX_CORRUPT;
    }
    if (res)
        return res;
    if (epoc_uleb128(&payload, payload + len, &count) || count > INT_MAX)
    {
        srnx_errorf(srnx, "over-long epoch count");
        return SRNX_CORRUPT;
    }
    srnx->n_epochs = (int64_t)count;
    return 0;
}

/* Doc comment in srnx.h. */
int srnx_next_special_event(
    struct srnx_reader *srnx,
    const char **p_event,
    size_t *event_len,
    uint64_t *epoch_index
)
{
    uint64_t payload_len, whence;
    const char *payload;
    int res;

    /* Search for the next EVTF chunk.  evtf_offset tracks where to
     * resume: negative = unknown, 0 = absent, positive = chunk start
     * before first call, and next-chunk start on subsequent calls.
     */
    if (*p_event)
    {
        res = srnx_find_chunk(srnx, "EVTF", (uint64_t)srnx->evtf_offset,
            &payload, &payload_len, NULL, &whence);
    }
    else
    {
        res = srnx_find_chunk_cached(srnx, "EVTF", &srnx->evtf_offset,
            &payload, &payload_len, &whence);
    }
    if (res)
    {
        return res;
    }

    /* Advance the cached offset to the start of the next chunk so that
     * the next call searches forward from the right place.
     */
    srnx->evtf_offset = (int64_t)whence;

    /* Decode the epoch index at the start of the chunk. */
    *p_event = payload;
    if (epoc_uleb128(p_event, payload + payload_len, epoch_index)
        || *p_event >= payload + payload_len)
    {
        srnx_errorf(srnx, "oversize EVTF epoch index");
        return SRNX_CORRUPT;
    }

    /* It may be the number of epochs, for an event after all of them. */
    res = srnx_count_epochs(srnx);
    if (res)
        return res;
    if (*epoch_index > (uint64_t)srnx->n_epochs)
    {
        srnx_errorf(srnx, "EVTF epoch index %"PRIu64" is past the last of %"
            PRIi64" epochs", *epoch_index, srnx->n_epochs);
        return SRNX_CORRUPT;
    }

    /* Report the event text (remaining payload after epoch_index). */
    *event_len = payload_len - (*p_event - payload);
    return 0;
}

/** Returns nonzero if \a offset, which is from the SDIR chunk and is zero if
 * there is no such chunk, does not lead to a chunk of either type in
 * \a fourccs. */
static int srnx_bad_offset(const struct srnx_reader *srnx, int64_t offset,
    const char fourccs[8])
{
    return offset && (offset < 0 || (uint64_t)offset >= srnx->data_size
        || srnx->data_size - (uint64_t)offset < 5
        || (memcmp(srnx->data + offset, fourccs, 4)
            && memcmp(srnx->data + offset, fourccs + 4, 4)));
}

/* Doc comment in srnx.h. */
int srnx_get_satellites(
    struct srnx_reader *srnx,
    struct srnx_satellite_name **p_name,
    uint64_t *p_names_len
)
{
    uint64_t names_alloc, payload_len, whence, epoc_offset, evtf_offset;
    struct srnx_satellite_name *next;
    const char *payload, *rptr, *end, *entry;
    int res, chunk_digest_length;

    if (*p_name)
    {
        names_alloc = *p_names_len;
    }
    else
    {
        *p_names_len = 0;
        names_alloc = 32;
        *p_name = calloc(names_alloc, sizeof **p_name);
        if (!*p_name)
        {
            srnx_errorf(srnx, "allocation failed for satellite names of length %"PRIu64, names_alloc);
            return ENOMEM;
        }
    }

    /* Can we look in the satellite directory? */
    if (srnx->sdir_offset > 0)
    {
        /* If it is not where it should be, that is an error: scanning would
         * hide the damage. */
        res = srnx_chunk_at(srnx, "SDIR", (uint64_t)srnx->sdir_offset,
            &payload, &payload_len);
        if (res == SRNX_NO_CHUNK)
        {
            srnx_errorf(srnx, "no SDIR chunk at %"PRIi64, srnx->sdir_offset);
            res = SRNX_CORRUPT;
        }
    }
    else
    {
        res = srnx_find_chunk_cached(srnx, "SDIR", &srnx->sdir_offset,
            &payload, &payload_len, NULL);
    }
    if (res && res != SRNX_NO_CHUNK)
        return res;
    if (res == 0)
    {
        rptr = payload;

        /* Read the EPOC and EVTF offsets at the start of SDIR. */
        end = payload + payload_len;
        if (epoc_uleb128(&rptr, end, &epoc_offset)
            || epoc_uleb128(&rptr, end, &evtf_offset))
        {
            srnx_errorf(srnx, "bad epoch or EVTF offset in SDIR");
            return SRNX_CORRUPT;
        }
        srnx->epoc_offset = (int64_t)epoc_offset;
        srnx->evtf_offset = (int64_t)evtf_offset;
        /* Do not mistake an offset that leads nowhere for a missing chunk. */
        if (srnx_bad_offset(srnx, srnx->epoc_offset, "EPO2EPOC"))
        {
            srnx_errorf(srnx, "SDIR has a bad offset for the epoch chunk");
            return SRNX_CORRUPT;
        }
        if (srnx_bad_offset(srnx, srnx->evtf_offset, "EVTFEVTF"))
        {
            srnx_errorf(srnx, "SDIR has a bad offset for the first EVTF chunk");
            return SRNX_CORRUPT;
        }

        while (rptr < end)
        {
            /* Do we need to grow the names list? */
            if (*p_names_len >= names_alloc)
            {
                names_alloc <<= 1;
                next = realloc(*p_name, names_alloc * sizeof(**p_name));
                if (!next)
                {
                    srnx_errorf(srnx, "allocation failed for satellite names of length %"PRIu64, names_alloc);
                    return ENOMEM;
                }
                *p_name = next;
            }

            /* srnx_find_sate() checks where the offset leads. */
            entry = rptr;
            rptr += 3;
            if (epoc_uleb128(&rptr, end, &whence))
            {
                srnx_errorf(srnx, "bad satellite entry in SDIR");
                return SRNX_CORRUPT;
            }
            next = (*p_name) + (*p_names_len)++;
            memcpy(next->name, entry, 3);
            next->name[3] = '\0';
        }

        return 0;
    }

    /* No satellite directory; must scan SATE chunks.  Only the draft's
     * SAT2 chunks could say that there are satellites without them. */
    if (srnx_has_any_chunk(srnx, "SAT2"))
    {
        srnx_errorf(srnx, "unsupported draft of SRNX 2.0, with SAT2 chunks");
        return SRNX_CORRUPT;
    }
    whence = srnx->next_offset;
    chunk_digest_length = rnx_digest_length(srnx->chunk_digest);
    while (!(res = srnx_find_chunk(srnx, "SATE", whence, &payload,
        &payload_len, NULL, &whence)))
    {
        if (payload_len < 4)
        {
            srnx_errorf(srnx, "undersized SATE at %d", payload - srnx->data);
            return SRNX_CORRUPT;
        }

        /* Do we need to grow the names list? */
        if (*p_names_len >= names_alloc)
        {
            names_alloc <<= 1;
            next = realloc(*p_name, names_alloc * sizeof(**p_name));
            if (!next)
            {
                srnx_errorf(srnx, "allocation failed for satellite names of length %"PRIu64, names_alloc);
                return ENOMEM;
            }
            *p_name = next;
        }

        /* Save this satellite name. */
        next = (*p_name) + (*p_names_len)++;
        memcpy(next->name, payload, sizeof next->name);

        /* Continue searching at next chunk in file. */
        whence = (payload - srnx->data) + payload_len + chunk_digest_length;
    }

    return res == SRNX_NO_CHUNK ? 0 : res;
}

/** Find the SATE chunk for \a name.
 *
 * \param[in] srnx SRNX reader to read from.
 * \param[in] name Name of satellite to search for.
 * \returns The positive offset of the SATE chunk in \a srnx->data, or
 *   a negative \a srnx_errno on failure.
 */
static int64_t srnx_find_sate(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name
)
{
    uint64_t whence, next, u64;
    int64_t start;
    const char *payload, *rptr;
    int res;

    /* Do we have a satellite directory? */
    if (srnx->sdir_offset > 0)
    {
        const char *end;

        res = srnx_chunk_at(srnx, "SDIR", (uint64_t)srnx->sdir_offset,
            &rptr, &u64);
        if (res)
        {
            if (res == SRNX_NO_CHUNK)
                srnx_errorf(srnx, "no SDIR chunk at %"PRIi64, srnx->sdir_offset);
            return res == SRNX_NO_CHUNK ? SRNX_CORRUPT : res;
        }
        end = rptr + u64;

        /* Skip the EPOC and EVTF chunk offsets. */
        if (epoc_uleb128(&rptr, end, &u64) || epoc_uleb128(&rptr, end, &u64))
        {
            srnx_errorf(srnx, "undersized SDIR");
            return SRNX_CORRUPT;
        }

        /* Scan through the satellite directory. */
        while (end - rptr > 3)
        {
            const char *entry = rptr;

            rptr += 3;
            if (epoc_uleb128(&rptr, end, &u64))
            {
                srnx_errorf(srnx, "bad offset of %.3s in SDIR", entry);
                return SRNX_CORRUPT;
            }
            if (memcmp(entry, name.name, 3))
                continue;

            /* Is there a SATE chunk for this satellite? */
            res = srnx_chunk_at(srnx, "SATE", u64, &payload, &next);
            if (res && res != SRNX_NO_CHUNK)
                return res;
            if (res || next < 4
                || memcmp(payload, name.name, sizeof name.name))
            {
                if (res && u64 < srnx->data_size && srnx->data_size - u64 >= 4
                    && !memcmp(srnx->data + u64, "SAT2", 4))
                    srnx_errorf(srnx, "unsupported draft of SRNX 2.0, with SAT2 chunks");
                else
                    srnx_errorf(srnx, "SDIR has a bad offset for %.3s", name.name);
                return SRNX_CORRUPT;
            }
            return (int64_t)u64;
        }
        if (rptr != end)
        {
            srnx_errorf(srnx, "bad satellite entry in SDIR");
            return SRNX_CORRUPT;
        }
    }
    else
    {
        /* Scan through SATE chunks to find the right one. */
        for (whence = srnx->next_offset; whence < srnx->data_size; whence = next)
        {
            /* Find the next SATE chunk. */
            res = srnx_find_chunk(srnx, "SATE", whence, &payload, &u64,
                &start, &next);
            if (res < 0)
            {
                return res;
            }
            if (u64 < 4)
            {
                return SRNX_CORRUPT;
            }

            /* Is this the right SATE chunk? */
            if (!memcmp(payload, name.name, sizeof name.name))
            {
                return start;
            }
        }
    }

    return SRNX_UNKNOWN_SATELLITE;
}

/** Find the SOCD chunk for \a name and \a code.
 *
 * \param[in] srnx SRNX reader to read from.
 * \param[in] name Name of satellite to search for.
 * \param[in] code Observation code to search for.
 * \returns The positive offset of the SOCD chunk in \a srnx->data, or a
 *   negative \a srnx_errno on failure.
 */
static int64_t srnx_find_socd(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    struct srnx_obs_code code
)
{
    uint64_t u64;
    int64_t sate_offset, s64;
    const char *rptr, *payload, *end;
    int s_idx, n_codes, ii, err;

    /* Do we have a SATE entry for this satellite? */
    sate_offset = srnx_find_sate(srnx, name);
    if (sate_offset < 0)
    {
        return sate_offset;
    }
    if (srnx_chunk_length(srnx, (uint64_t)sate_offset, &payload, &u64))
        return SRNX_CORRUPT;
    rptr = payload + 4; /* srnx_find_sate() confirms satellite name */
    end = payload + u64; /* and that payload length >= 4 */

    /* How many codes for this satellite? */
    s_idx = srnx->sys_idx[name.name[0] & 31];
    if (!s_idx)
    {
        srnx_errorf(srnx, "unsupported satellite system %c", name.name[0]);
        return SRNX_UNKNOWN_SYSTEM;
    }
    n_codes = srnx->sys_info[s_idx].codes_len;

    /* Search for the desired code. */
    for (ii = 0; ii < n_codes; ++ii)
    {
        if (epoc_sleb128(&rptr, end, &s64))
        {
            srnx_errorf(srnx, "corrupt SATE chunk: too few offsets for %.3s",
                name.name);
            return SRNX_CORRUPT;
        }

        /* If the code doesn't match, keep going. */
        if (memcmp(&code, srnx->sys_info[s_idx].code + ii, sizeof code))
        {
            continue;
        }

        /* If the offset was zero, the observation is absent. */
        if (!s64)
        {
            srnx_errorf(srnx, "satellite '\\x%02x%02x%02x%02x' (%.4s) has no observation code '\\x%02x%02x%02x%02x' (%.4s)",
                name.name[0], name.name[1], name.name[2], name.name[3], name.name,
                code.name[0], code.name[1], code.name[2], code.name[3], code.name);
            return SRNX_UNKNOWN_CODE;
        }

        /* Validate SOCD, SOC2 or SOC3 block is for the expected SV and observation. */
        if (s64 < -sate_offset
            || s64 > (int64_t)srnx->data_size - 5 - sate_offset)
        {
            srnx_errorf(srnx, "bad offset of %.3s for %.3s in SATE",
                code.name, name.name);
            return SRNX_CORRUPT;
        }
        s64 += sate_offset;
        payload = srnx->data + s64;
        if (memcmp(payload, "SOCD", 4) && memcmp(payload, "SOC2", 4)
            && memcmp(payload, "SOC3", 4))
        {
            srnx_errorf(srnx, "expected SOCD, SOC2 or SOC3 at %"PRId64" but got '\\x%02x%02x%02x%02x' (%.4s)",
                s64, payload[0], payload[1], payload[2], payload[3], payload);
            return SRNX_CORRUPT;
        }
        if (srnx_chunk_length(srnx, (uint64_t)s64, &payload, &u64))
            return SRNX_CORRUPT;
        if ((u64 < 8)
            || memcmp(payload, name.name, sizeof name)
            || memcmp(payload + 4, code.name, sizeof code))
        {
            srnx_errorf(srnx, "undersized SOCD at %"PRId64, s64);
            return SRNX_CORRUPT;
        }

        /* Verify the SOCD chunk digest. */
        err = verify_chunk_digest(srnx, srnx->data + s64);
        if (err)
        {
            return err;
        }

        return s64;
    }

    srnx_errorf(srnx, "found no observation code '\\x%02x%02x%02x%02x' (%.4s) for satellite '\\x%02x%02x%02x%02x' (%.4s)",
        code.name[0], code.name[1], code.name[2], code.name[3], code.name,
        name.name[0], name.name[1], name.name[2], name.name[3], name.name);
    return SRNX_UNKNOWN_CODE;
}

/** Reads the initial delta decoder state in \a *p_socd.
 *
 * This reads the first \a p_socd->order delta decoder values into
 * \a p_socd->delta, so that #undelta_and_scale() can be called.
 *
 * \param[in,out] p_socd Observation reader object to initialize.
 */
static int prime_delta_decoder(
    struct srnx_obs_reader *p_socd
)
{
    const char *end;
    const char *rptr;
    int ii;

    end = p_socd->parent->data + p_socd->data_end;
    rptr = p_socd->parent->data + p_socd->data_offset;
    for (ii = 0; ii < p_socd->order; ++ii)
    {
        p_socd->delta[ii] = sleb128(&rptr);
        if (rptr > end)
        {
            return SRNX_CORRUPT;
        }
    }

    /* Update data_offset and report success. */
    p_socd->data_offset = rptr - p_socd->parent->data;
    return 0;
}

static int decode_observations(struct srnx_obs_reader *p_socd);
static int srnx_open_obs_internal(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int obs_idx,
    int depth,
    struct soc_fields *parse,
    struct srnx_obs_reader **p_rdr
);

/** Allocates \a *p_rdr if it is NULL, else releases its column;
 * then zeroes it.
 */
static int obs_reader_reset(
    struct srnx_reader *srnx,
    struct srnx_obs_reader **p_rdr
)
{
    if (!*p_rdr)
    {
        *p_rdr = malloc(sizeof **p_rdr);
        if (!*p_rdr)
        {
            srnx_errorf(srnx, "allocation failed for obs reader");
            return ENOMEM;
        }
    }
    else
    {
        free((*p_rdr)->column);
    }
    memset(*p_rdr, 0, sizeof **p_rdr);
    return 0;
}

/** Predictor fields of a SOC2 or SOC3 chunk; see Succinct_RINEX.md. */
struct soc_pred
{
    int kind;
    int ref;
    int64_t num;
    uint64_t den;
    int stencil;
    uint64_t max_span;

    /** Computes predictions, reduced to the observation's scale. */
    struct rnx_predictor calc;

    /** Receiver clock to add to rate predictions, for each satellite
     * epoch, or NULL. */
    const int64_t *clock;

    /** Computes the clock's part of a rate prediction. */
    struct rnx_predictor clock_calc;
};

/** The packed values of a SOC3 chunk or of an RCLK column. */
struct soc3_values
{
    /** Number of values, including those in gaps. */
    uint64_t n_values;

    /** Where the list of gaps is, and how many there are. */
    const char *gaps;
    uint64_t n_gaps;

    /** Where the unpredicted values are, and how many there are. */
    const char *unpred;
    uint64_t n_unpred;

    /** Number of coded values: those neither in gaps nor unpredicted. */
    uint64_t n_coded;

    /** The blocks and then the tokens of the coded values. */
    const char *data, *data_end;

    struct rnx_rational scale;

    /** Is there a filter? */
    int filtered;
    struct rnx_filter filter;

    /** Delta coding order and decoder state. */
    int order;
    int64_t state[8];
};

/** The fields of a SOC2 or SOC3 chunk from soc_parse(). */
struct soc_fields
{
    /** Next in srnx_reader.prepared. */
    struct soc_fields *next;

    struct srnx_satellite_name name;
    int obs_idx;

    /** Is this a SOC3 chunk? */
    int soc3;

    /** File offsets of the chunk, its LLIs and its SSIs. */
    int64_t chunk_offset;
    uint64_t lli_offset, ssi_offset;

    /** 1 + the SSI reference's observation index, or 0. */
    int ssi_ref;

    /** The predictor, apart from its struct rnx_predictor members.  If
     * #clock_den is not zero, there is also a clock column, and then
     * kind 0 here is for predictor kind 3. */
    struct soc_pred pr;
    uint64_t clock_idx, clock_den;
    int64_t clock_num;

    /** Number of satellite epochs. */
    uint64_t n_values;

    /** For SOC2: the scale, delta coding order and decoder state, and
     * the blocks. */
    uint64_t scale;
    int order;
    int64_t state[8];
    const char *data, *data_end;

    /** For SOC3: the packed values. */
    struct soc3_values packed;

    /** NULL; or, for SOC3, the values from soc3_decode_coded(). */
    int64_t *column;
};

/** Computes the prediction for satellite epoch \a kk.
 *
 * \param[in,out] pr Predictor (kind SRNX_PRED_VALUE or SRNX_PRED_RATE).
 * \param[in] ref Reference values for all \a count satellite epochs.
 * \param[in] tt Satellite epoch times (in \a pr->calc.ticks per second); used
 *   by rate predictors.
 * \param[in] count Number of satellite epochs.
 * \param[in] kk Satellite epoch to predict.
 * \param[out] p_q Receives the prediction reduced to the scale.
 * \returns Nonzero if a prediction is available at \a kk.
 */
static inline int soc_predict(
    struct soc_pred *pr,
    const int64_t *ref,
    const int64_t *tt,
    uint64_t count,
    uint64_t kk,
    int64_t *p_q
)
{
    if (pr->kind == SRNX_PRED_VALUE)
    {
        if (ref[kk] == INT64_MIN)
            return 0;
        *p_q = rnx_predict_value(&pr->calc, ref[kk]);
        return 1;
    }
    else
    {
        uint64_t aa, bb;
        int64_t dt;

        if (pr->stencil != 2 && kk == 0)
            return 0;
        aa = pr->stencil == 2 ? kk : kk - 1;
        bb = pr->stencil == 0 ? kk : kk + 1;
        if (bb >= count || ref[aa] == INT64_MIN || ref[bb] == INT64_MIN)
            return 0;
        dt = tt[bb] - tt[aa];
        if (dt <= 0 || (pr->max_span && (uint64_t)dt > pr->max_span))
            return 0;
        if (!rnx_predict_rate(&pr->calc, ref[aa], ref[bb], dt, p_q))
            return 0;
        if (pr->clock)
        {
            if (pr->clock[kk] == INT64_MIN)
                return 0;
            *p_q = (int64_t)((uint64_t)*p_q
                + (uint64_t)rnx_predict_value(&pr->clock_calc, pr->clock[kk]));
        }
        return 1;
    }
}

/** Advances an order-\a order delta decoder by last-level delta \a delta
 * and returns the decoded value (as undelta_and_scale() does for SOCD).
 */
static int64_t soc2_undelta(int64_t *state, int order, int64_t delta)
{
    int jj;

    if (order == 0)
        return delta;
    state[order - 1] = (int64_t)((uint64_t)state[order - 1] + (uint64_t)delta);
    for (jj = order - 2; jj >= 0; --jj)
        state[jj] = (int64_t)((uint64_t)state[jj] + (uint64_t)state[jj + 1]);
    return state[0];
}

/** Converts \a n last-level deltas in \a vals[] to values in place,
 * advancing the order-\a order delta decoder \a state.
 */
static void soc_undelta_block(int64_t *state, int order, int64_t *vals, int n)
{
    uint64_t y0, y1, y2, y3, y4, y5, y6;
    int ii;

    if (order == 0)
        return;
    y0 = state[0];
    y1 = order > 1 ? (uint64_t)state[1] : 0;
    y2 = order > 2 ? (uint64_t)state[2] : 0;
    y3 = order > 3 ? (uint64_t)state[3] : 0;
    y4 = order > 4 ? (uint64_t)state[4] : 0;
    y5 = order > 5 ? (uint64_t)state[5] : 0;
    y6 = order > 6 ? (uint64_t)state[6] : 0;
    switch (order)
    {
    case 1:
        for (ii = 0; ii < n; ++ii)
            vals[ii] = (int64_t)(y0 += (uint64_t)vals[ii]);
        break;
    case 2:
        for (ii = 0; ii < n; ++ii)
        {
            y1 += (uint64_t)vals[ii];
            vals[ii] = (int64_t)(y0 += y1);
        }
        break;
    case 3:
        for (ii = 0; ii < n; ++ii)
        {
            y2 += (uint64_t)vals[ii];
            y1 += y2;
            vals[ii] = (int64_t)(y0 += y1);
        }
        break;
    case 4:
        for (ii = 0; ii < n; ++ii)
        {
            y3 += (uint64_t)vals[ii];
            y2 += y3; y1 += y2;
            vals[ii] = (int64_t)(y0 += y1);
        }
        break;
    case 5:
        for (ii = 0; ii < n; ++ii)
        {
            y4 += (uint64_t)vals[ii];
            y3 += y4; y2 += y3; y1 += y2;
            vals[ii] = (int64_t)(y0 += y1);
        }
        break;
    case 6:
        for (ii = 0; ii < n; ++ii)
        {
            y5 += (uint64_t)vals[ii];
            y4 += y5; y3 += y4; y2 += y3; y1 += y2;
            vals[ii] = (int64_t)(y0 += y1);
        }
        break;
    case 7:
        for (ii = 0; ii < n; ++ii)
        {
            y6 += (uint64_t)vals[ii];
            y5 += y6; y4 += y5; y3 += y4; y2 += y3; y1 += y2;
            vals[ii] = (int64_t)(y0 += y1);
        }
        break;
    }
    state[0] = (int64_t)y0;
    if (order > 1) state[1] = (int64_t)y1;
    if (order > 2) state[2] = (int64_t)y2;
    if (order > 3) state[3] = (int64_t)y3;
    if (order > 4) state[4] = (int64_t)y4;
    if (order > 5) state[5] = (int64_t)y5;
    if (order > 6) state[6] = (int64_t)y6;
}

/** Reads every value of an open SOCD reader into \a out[n_values]. */
static int read_socd_values(
    struct srnx_obs_reader *p_socd,
    int64_t *out,
    uint64_t n_values
)
{
    uint64_t jj, count;
    int res;

    for (jj = 0; jj < n_values; )
    {
        res = decode_observations(p_socd);
        if (res)
            return res;
        if (!p_socd->obs_valid)
        {
            srnx_errorf(p_socd->parent, "no valid observations");
            return SRNX_CORRUPT;
        }
        count = p_socd->obs_valid;
        if (count > n_values - jj)
            count = n_values - jj;
        memcpy(out + jj, p_socd->obs, sizeof(int64_t) * count);
        jj += count;
    }
    return 0;
}

/** Returns the column-cache bucket for satellite \a name, index \a obs_idx. */
static struct srnx_column **column_bucket(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int obs_idx
)
{
    unsigned hash = ((unsigned char)name.name[0] * 31u
        + (unsigned char)name.name[1]) * 31u + (unsigned char)name.name[2];
    return &srnx->columns[(hash * 7u + (unsigned)obs_idx) & 63];
}

/** Finds a cached column, or returns NULL. */
static struct srnx_column *column_lookup(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int obs_idx
)
{
    struct srnx_column *col;
    for (col = *column_bucket(srnx, name, obs_idx); col; col = col->next)
        if (col->obs_idx == obs_idx && !memcmp(col->name.name, name.name, 3))
            return col;
    return NULL;
}

/** Returns the decoded column \a obs_idx of satellite \a name, decoding
 * and caching it in \a srnx if necessary.
 *
 * \param[in] depth Prediction depth of the column (see
 *   srnx_open_obs_internal()); a column at depth 2 must not be predicted.
 */
static int srnx_column_values(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int obs_idx,
    int depth,
    const struct srnx_column **p_col
)
{
    struct srnx_obs_reader *rdr = NULL;
    struct srnx_column *col;
    int res;

    col = column_lookup(srnx, name, obs_idx);
    if (col)
    {
        if (depth >= 2 && col->kind != SRNX_PRED_NONE)
        {
            srnx_errorf(srnx, "prediction chain too long for %.3s",
                name.name);
            return SRNX_CORRUPT;
        }
        *p_col = col;
        return 0;
    }

    res = srnx_open_obs_internal(srnx, name, obs_idx, depth, NULL, &rdr);
    if (res)
    {
        srnx_free_obs_reader(rdr);
        return res;
    }

    col = calloc(1, sizeof *col);
    if (!col)
    {
        srnx_free_obs_reader(rdr);
        srnx_errorf(srnx, "allocation failed for column cache");
        return ENOMEM;
    }
    col->name = name;
    col->obs_idx = obs_idx;
    col->n_values = rdr->n_values;
    if (rdr->column)
    {
        col->kind = rdr->pred_kind;
        col->values = rdr->column;
        rdr->column = NULL;
    }
    else
    {
        col->values = malloc(rdr->n_values * sizeof *col->values);
        res = col->values
            ? read_socd_values(rdr, col->values, rdr->n_values)
            : ENOMEM;
        if (res)
        {
            if (res == ENOMEM)
                srnx_errorf(srnx, "allocation failed for column cache");
            free(col->values);
            free(col);
            srnx_free_obs_reader(rdr);
            return res;
        }
    }
    srnx_free_obs_reader(rdr);

    col->next = *column_bucket(srnx, name, obs_idx);
    *column_bucket(srnx, name, obs_idx) = col;
    *p_col = col;
    return 0;
}

/** Decodes the epochs into \a srnx->epoch_ticks, if that is not done. */
static int srnx_load_ticks(struct srnx_reader *srnx)
{
    int res;

    if (!srnx->epoch_ticks)
    {
        struct rinex_epoch *epochs = NULL;
        size_t n_epochs = 0, jj;
        __int128 t0_ps;

        res = srnx_get_epochs(srnx, &epochs, &n_epochs);
        if (res)
        {
            free(epochs);
            return res;
        }
        srnx->epoch_ticks = malloc((n_epochs ? n_epochs : 1) * sizeof *srnx->epoch_ticks);
        if (!srnx->epoch_ticks)
        {
            free(epochs);
            srnx_errorf(srnx, "allocation failed for epoch times");
            return ENOMEM;
        }
        t0_ps = n_epochs ? rnx_epoch_time_ps(&epochs[0]) : 0;
        for (jj = 0; jj < n_epochs; ++jj)
            srnx->epoch_ticks[jj] = rnx_epoch_ticks(&epochs[jj], srnx->epo2, t0_ps);
        srnx->epoch_ticks_len = n_epochs;
        free(epochs);
    }
    return 0;
}

/** Fills \a *p_vals with the entries of \a column, which has one for each
 * epoch (as many as \a srnx->epoch_ticks), at the \a n_values epochs in
 * which satellite \a name is present.  The caller frees \a *p_vals.
 */
static int srnx_satellite_epochs(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    uint64_t n_values,
    const int64_t *column,
    int64_t **p_vals
)
{
    struct rinex_range *runs = NULL;
    int64_t *vals;
    uint64_t kk;
    int res, n_runs = 0, alloc = 0, obs_count = 0, s_idx, ii, ei;

    s_idx = srnx->sys_idx[name.name[0] & 31];
    res = srnx_get_presence_runs(srnx, name,
        s_idx ? srnx->sys_info[s_idx].codes_len : 0,
        &runs, &n_runs, &alloc, &obs_count);
    if (res)
    {
        free(runs);
        return res;
    }
    if ((uint64_t)obs_count != n_values)
    {
        free(runs);
        srnx_errorf(srnx, "SATE presence for %.3s does not match its observations",
            name.name);
        return SRNX_CORRUPT;
    }

    vals = malloc(n_values * sizeof *vals);
    if (!vals)
    {
        free(runs);
        srnx_errorf(srnx, "allocation failed for satellite epochs");
        return ENOMEM;
    }
    for (ii = 0, kk = 0; ii < n_runs; ++ii)
    {
        for (ei = runs[ii].start; ei < runs[ii].end; ++ei)
        {
            if (ei < 0 || (size_t)ei >= srnx->epoch_ticks_len)
            {
                free(runs);
                free(vals);
                srnx_errorf(srnx, "SATE presence for %.3s exceeds EPOC", name.name);
                return SRNX_CORRUPT;
            }
            vals[kk++] = column[ei];
        }
    }
    free(runs);
    *p_vals = vals;
    return 0;
}

/** Fills \a *p_t7 with the times (in ticks from rnx_epoch_ticks()) of
 * the \a n_values epochs in which satellite \a name is present.  The
 * caller frees \a *p_t7.
 */
static int srnx_satellite_times(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    uint64_t n_values,
    int64_t **p_t7
)
{
    int res = srnx_load_ticks(srnx);
    return res ? res : srnx_satellite_epochs(srnx, name, n_values,
        srnx->epoch_ticks, p_t7);
}

/** Finds where the unary quotients of a split-Rice block end.
 *
 * Each quotient is that many one bits ended by a zero bit, most
 * significant bit first.  Rather than decode them one after another, this
 * lists the positions of the zero bits, 64 bits of input at a time; a
 * quotient is the distance between adjacent zeros, less one.
 *
 * \param[out] ends Receives the bit offsets from \a data of the first
 *   \a count zero bits.  Must have room for \a count + 63 entries,
 *   because this may write past the last zero that it needs.
 * \param[in] data Start of the quotients.
 * \param[in] end End of the packed data.
 * \param[in] count Number of quotients; must be positive.
 * \returns The byte after the last quotient (whose last byte is padded),
 *   or NULL if there are fewer than \a count quotients before \a end.
 */
static const char *soc2_quotient_ends(
    uint64_t *ends,
    const char *data,
    const char *end,
    int count
)
{
    const char *pos = data;
    uint64_t base = 0;
    int found = 0;

    while (found < count)
    {
        uint64_t word = UINT64_MAX;
        uint64_t *out = ends + found;
        size_t avail = (size_t)(end - pos);
        int ii;

        if (avail >= sizeof word)
            memcpy(&word, pos, sizeof word);
        else if (avail > 0)
            memcpy(&word, pos, avail); /* the rest stays one bits */
        else
            return NULL;

        /* Set a bit for each zero, with the first one least significant:
         * the word is little-endian, so reverse the bits of each byte. */
        word = ~word;
        word = (word >> 4 & 0x0F0F0F0F0F0F0F0F) | (word & 0x0F0F0F0F0F0F0F0F) << 4;
        word = (word >> 2 & 0x3333333333333333) | (word & 0x3333333333333333) << 2;
        word = (word >> 1 & 0x5555555555555555) | (word & 0x5555555555555555) << 1;

        /* Write eight positions per pass, whether or not there are that
         * many, to avoid a hard-to-predict branch.  Setting the top bit
         * keeps the operand nonzero and does not change a real position. */
        found += __builtin_popcountll(word);
        while (word)
        {
            for (ii = 0; ii < 8; ++ii)
            {
                *out++ = base + (unsigned)__builtin_ctzll(word | (uint64_t)1 << 63);
                word &= word - 1;
            }
        }

        base += 64;
        pos += avail < sizeof word ? avail : sizeof word;
    }

    return data + ends[count - 1] / 8 + 1;
}

/** Decodes a SOC2 chunk's packed observations into \a column.
 *
 * \a data and \a end delimit the blocks; \a order and \a state are the
 * initial delta decoder state.
 */
static int soc2_decode_blocks(
    struct srnx_reader *srnx,
    int64_t *column,
    uint64_t n_values,
    const char *data,
    const char *end,
    int order,
    int64_t *state,
    int64_t scale,
    struct soc_pred *pr,
    const int64_t *ref,
    const int64_t *t7
)
{
    int64_t rem[RNX_MAX_RICE_BLOCK];
    uint64_t ends[1 + RNX_MAX_RICE_BLOCK + 63];
    uint64_t kk = 0, count, jj;
    int64_t delta, qq_pred;
    int ii;

#define SOC2_EMIT(dd) do { \
        int64_t yy_ = (dd); \
        yy_ = soc2_undelta(state, order, yy_); \
        if (pr->kind != SRNX_PRED_NONE) \
        { \
            if (!soc_predict(pr, ref, t7, n_values, kk, &qq_pred)) \
                goto no_prediction; \
            yy_ = (int64_t)((uint64_t)yy_ + (uint64_t)qq_pred); \
        } \
        column[kk++] = (int64_t)((uint64_t)yy_ * (uint64_t)scale); \
    } while (0)

    while (data < end)
    {
        unsigned char ch = (unsigned char)*data++;

        if (ch == SRNX_BLOCK_RESET)
        {
            uint64_t new_order = uleb128(&data);
            if (new_order > 7 || data > end)
                goto corrupt;
            order = (int)new_order;
            for (ii = 0; ii < order; ++ii)
                state[ii] = sleb128(&data);
            if (data > end)
                goto corrupt;
            continue;
        }

        if (ch >= SRNX_BLOCK_UNPRED)
        {
            count = uleb128(&data) + 1;
            if (data > end || count > n_values - kk)
                goto corrupt;
            switch (ch)
            {
            case SRNX_BLOCK_UNPRED:
                if (pr->kind == SRNX_PRED_NONE)
                    goto corrupt;
                for (jj = 0; jj < count; ++jj)
                {
                    int64_t value = sleb128(&data);
                    if (data > end
                        || soc_predict(pr, ref, t7, n_values, kk, &qq_pred))
                        goto corrupt;
                    column[kk++] = (int64_t)((uint64_t)value * (uint64_t)scale);
                }
                break;
            case BLOCK_ABSENT:
                for (jj = 0; jj < count; ++jj)
                    column[kk++] = INT64_MIN;
                break;
            case BLOCK_ZERO:
                for (jj = 0; jj < count; ++jj)
                    SOC2_EMIT(0);
                break;
            case BLOCK_SLEB128:
                for (jj = 0; jj < count; ++jj)
                {
                    delta = sleb128(&data);
                    if (data > end)
                        goto corrupt;
                    SOC2_EMIT(delta);
                }
                break;
            }
            continue;
        }

        if ((ch >> 5) < RNX_N_BLOCK_SIZES)
        {
            int mm = rnx_rice_block_sizes[ch >> 5], rr = ch & 31;
            uint64_t mask = rr ? ((uint64_t)1 << rr) - 1 : 0, high;

            if ((uint64_t)mm > n_values - kk)
                goto corrupt;
            if (rr > 0)
            {
                if ((size_t)(end - data) < (size_t)rr * mm / 8)
                    goto corrupt;
                transpose(rem, data, rr, mm);
                data += (size_t)rr * mm / 8;
            }
            else
            {
                memset(rem, 0, (size_t)mm * sizeof rem[0]);
            }

            data = soc2_quotient_ends(ends + 1, data, end, mm);
            if (!data)
                goto corrupt;
            ends[0] = UINT64_MAX;
            for (ii = 0, high = 0; ii < mm; ++ii)
            {
                uint64_t qq = ends[ii + 1] - ends[ii] - 1;
                uint64_t uu = qq << rr | ((uint64_t)rem[ii] & mask);
                high |= qq;
                rem[ii] = (int64_t)(uu >> 1) ^ -(int64_t)(uu & 1);
            }
            if (rr && (high >> (64 - rr)))
                goto corrupt; /* value would not fit in 64 bits */

            /* Undelta the block, then add predictions and scale. */
            soc_undelta_block(state, order, rem, mm);
            if (pr->kind == SRNX_PRED_NONE)
            {
                for (ii = 0; ii < mm; ++ii)
                    column[kk + ii] = (int64_t)((uint64_t)rem[ii] * (uint64_t)scale);
            }
            else if (pr->kind == SRNX_PRED_VALUE)
            {
                ii = rnx_predict_values(&pr->calc, rem, ref + kk, mm);
                if (ii < mm)
                {
                    kk += ii;
                    goto no_prediction;
                }
                for (ii = 0; ii < mm; ++ii)
                    column[kk + ii] = (int64_t)((uint64_t)rem[ii] * (uint64_t)scale);
            }
            else
            {
                for (ii = 0; ii < mm; ++ii)
                {
                    if (!soc_predict(pr, ref, t7, n_values, kk + ii, &qq_pred))
                    {
                        kk += ii;
                        goto no_prediction;
                    }
                    column[kk + ii] = (int64_t)(((uint64_t)rem[ii]
                        + (uint64_t)qq_pred) * (uint64_t)scale);
                }
            }
            kk += mm;
            continue;
        }

        srnx_errorf(srnx, "unsupported SOC2 block code %d", ch);
        return SRNX_CORRUPT;
    }
#undef SOC2_EMIT

    if (data != end || kk != n_values)
        goto corrupt;
    return 0;

no_prediction:
    srnx_errorf(srnx, "SOC2 value at satellite epoch %"PRIu64" has no prediction", kk);
    return SRNX_CORRUPT;

corrupt:
    srnx_errorf(srnx, "corrupt SOC2 packed data near satellite epoch %"PRIu64, kk);
    return SRNX_CORRUPT;
}

/* ---- SOC3 packed values ----
 *
 * The coded values are decoded to the end of their column, then moved from
 * there to their places between the gaps, where any predictions and the
 * scale are applied.
 */

/** Reads the fields before the blocks of the packed values from \a rptr to
 * \a end into \a sv, whose n_values the caller has set.  Only a signal
 * with a predictor, as \a predicted says, can have unpredicted values.
 * Returns nonzero if the fields are invalid. */
static int soc3_read_fields(struct soc3_values *sv, const char *rptr,
    const char *end, int predicted)
{
    uint64_t schema, num, den, bits, val, ii;
    int64_t value;

    if (epoc_uleb128(&rptr, end, &schema) || schema >= SOC3_SCHEMA_LIMIT)
        return 1;
    sv->order = (int)(schema & 7);
    sv->scale.num = sv->scale.den = 1;
    if (schema & SOC3_SCHEMA_SCALE)
    {
        if (epoc_uleb128(&rptr, end, &num) || epoc_uleb128(&rptr, end, &den)
            || num == 0 || num > SOC3_SCALE_MAX_NUM
            || den < 2 || den / 2 > SOC3_SCALE_MAX_DEN)
            return 1;
        sv->scale.num = (int64_t)num;
        sv->scale.den = (int64_t)(den / 2);
        sv->scale.even = (int)(den & 1);
    }
    sv->filtered = (schema & SOC3_SCHEMA_FILTER) != 0;
    if (sv->filtered)
    {
        for (ii = 0; ii < 3; ++ii)
        {
            int64_t weight;
            if (epoc_sleb128(&rptr, end, &weight)
                || weight > RNX_FILTER_MAX_WEIGHT
                || weight < -RNX_FILTER_MAX_WEIGHT)
                return 1;
            sv->filter.weight[ii] = weight;
        }
        if (epoc_uleb128(&rptr, end, &bits) || bits > RNX_FILTER_MAX_BITS)
            return 1;
        sv->filter.bits = (int)bits;
    }

    /* Check the gaps, so that soc3_place() need not. */
    sv->n_coded = sv->n_values;
    if (epoc_uleb128(&rptr, end, &sv->n_gaps))
        return 1;
    sv->gaps = rptr;
    val = sv->n_values;
    for (ii = 0; ii < sv->n_gaps; ++ii)
    {
        uint64_t before, len;
        if (epoc_uleb128(&rptr, end, &before) || epoc_uleb128(&rptr, end, &len)
            || before >= val || len >= val - before)
            return 1;
        val -= before + len + 1;
        sv->n_coded -= len + 1;
    }

    if (predicted)
    {
        if (epoc_uleb128(&rptr, end, &sv->n_unpred) || sv->n_unpred > sv->n_coded)
            return 1;
        sv->n_coded -= sv->n_unpred;
        sv->unpred = rptr;
        for (ii = 0; ii < sv->n_unpred; ++ii)
            if (epoc_sleb128(&rptr, end, &value))
                return 1;
    }
    sv->data = rptr;
    sv->data_end = end;
    return 0;
}

/* Input position in the tokens of a column. */
struct tans_input
{
    const char *data;
    size_t len;     /* bytes at #data */
    uint64_t pos;   /* bits read; may exceed #len if the data is corrupt */
    uint32_t state[4];
};

/** Returns at least 57 bits at \a in's position, the first one least
 * significant, with zeros past the end of the data. */
static inline uint64_t tans_peek(const struct tans_input *in)
{
    size_t at = (size_t)(in->pos >> 3);
    uint64_t word = 0;

    if (at + sizeof word <= in->len)
        memcpy(&word, in->data + at, sizeof word);
    else if (at < in->len)
        memcpy(&word, in->data + at, in->len - at);
    return word >> (in->pos & 7);
}

/** Decodes the token in state \a st, updating it and the input \a word.
 * Uses at most RNX_TANS_LOG + 5 bits, which it adds to \a pos. */
#define TANS_STEP(out, st) do { \
        uint32_t ee_ = table[st]; \
        (out) = RNX_TANS_BASE(ee_) \
            + (uint32_t)(word & (((uint64_t)1 << RNX_TANS_RAW(ee_)) - 1)); \
        (st) = RNX_TANS_NEXT(ee_) + (uint32_t)(word >> RNX_TANS_RAW(ee_) \
            & (((uint64_t)1 << RNX_TANS_BITS(ee_)) - 1)); \
        word >>= RNX_TANS_TOTAL(ee_); \
        in->pos += RNX_TANS_TOTAL(ee_); \
    } while (0)

/** Decodes the \a count tokens of a block into \a out[], leaving
 * RNX_TANS_ESCAPED for each escape.  Returns nonzero if there were any. */
static int tans_decode_block(struct tans_input *in, const uint32_t *table,
    uint32_t *out, int count, int lanes)
{
    uint32_t s0 = in->state[0], s1 = in->state[1];
    uint32_t s2 = in->state[2], s3 = in->state[3], escapes = 0;
    int ii;

    /* Four tokens take at most 56 bits. */
    if (lanes == 4)
    {
        for (ii = 0; ii + 4 <= count; ii += 4)
        {
            uint64_t word = tans_peek(in);
            TANS_STEP(out[ii], s0);
            TANS_STEP(out[ii + 1], s1);
            TANS_STEP(out[ii + 2], s2);
            TANS_STEP(out[ii + 3], s3);
        }
    }
    else
    {
        for (ii = 0; ii + 4 <= count; ii += 4)
        {
            uint64_t word = tans_peek(in);
            TANS_STEP(out[ii], s0);
            TANS_STEP(out[ii + 1], s1);
            TANS_STEP(out[ii + 2], s0);
            TANS_STEP(out[ii + 3], s1);
        }
    }
    in->state[0] = s0;
    in->state[1] = s1;
    in->state[2] = s2;
    in->state[3] = s3;
    if (ii < count)
    {
        uint64_t word = tans_peek(in);
        for (; ii < count; ++ii)
            TANS_STEP(out[ii], in->state[ii & (lanes - 1)]);
    }
    for (ii = 0; ii < count; ++ii)
        escapes |= out[ii] == RNX_TANS_ESCAPED;
    return (int)escapes;
}

/** Decodes the coded values of \a sv into \a column[sv->n_coded], without
 * reversing any filter or, if there is one, delta coding. */
static int soc3_decode_tokens(struct srnx_reader *srnx, struct soc3_values *sv,
    int64_t *column)
{
    const uint32_t (*tables)[RNX_TANS_SIZE] = rnx_tans_tables();
    const char *data = sv->data, *end = sv->data_end;
    const uint64_t n_values = sv->n_coded;
    int64_t rem[RNX_MAX_RICE_BLOCK];
    uint32_t high[RNX_MAX_RICE_BLOCK];
    struct tans_input in;
    uint64_t kk = 0, len;
    int ii, lanes = RNX_TANS_LANES(n_values);

    if (epoc_uleb128(&data, end, &len) || len > (uint64_t)(end - data))
        goto corrupt;
    in.data = data + len;
    in.len = (size_t)(end - in.data);
    in.pos = 0;
    for (ii = 0; ii < 4; ++ii)
    {
        in.state[ii] = ii < lanes ? tans_peek(&in) & (RNX_TANS_SIZE - 1) : 0;
        in.pos += ii < lanes ? RNX_TANS_LOG : 0;
    }
    end = in.data;

    while (kk < n_values)
    {
        int size, shift, table, mm;
        size_t row;

        if (end - data < 2)
            goto corrupt;
        size = (unsigned char)data[0] >> 5;
        shift = data[0] & 31;
        table = (unsigned char)data[1];
        data += 2;
        if (size != RNX_TANS_REST)
            mm = rnx_rice_block_sizes[size];
        else if (n_values - kk <= RNX_MAX_RICE_BLOCK)
            mm = (int)(n_values - kk);
        else
            goto corrupt;
        row = ((size_t)mm + 7) / 8;
        if ((uint64_t)mm > n_values - kk || table >= RNX_TANS_TABLES
            || (size_t)(end - data) < shift * row)
            goto corrupt;
        if (shift)
        {
            transpose(rem, data, shift, (int)row * 8);
            data += shift * row;
        }

        if (tans_decode_block(&in, tables[table], high, mm, lanes))
        {
            uint64_t mask = ((uint64_t)1 << shift) - 1;
            for (ii = 0; ii < mm; ++ii)
            {
                uint64_t uu = high[ii], extra;
                if (uu == RNX_TANS_ESCAPED)
                {
                    if (epoc_uleb128(&data, end, &extra)
                        || extra > (UINT64_MAX >> shift) - uu)
                        goto corrupt;
                    uu += extra;
                }
                uu = uu << shift | (shift ? (uint64_t)rem[ii] & mask : 0);
                rem[ii] = (int64_t)(uu >> 1) ^ -(int64_t)(uu & 1);
            }
        }
        else if (shift)
        {
            uint64_t mask = ((uint64_t)1 << shift) - 1;
            for (ii = 0; ii < mm; ++ii)
            {
                uint64_t uu = (uint64_t)high[ii] << shift
                    | ((uint64_t)rem[ii] & mask);
                rem[ii] = (int64_t)(uu >> 1) ^ -(int64_t)(uu & 1);
            }
        }
        else
        {
            for (ii = 0; ii < mm; ++ii)
                rem[ii] = (int64_t)(high[ii] >> 1) ^ -(int64_t)(high[ii] & 1);
        }

        if (!sv->filtered)
            soc_undelta_block(sv->state, sv->order, rem, mm);
        memcpy(column + kk, rem, (size_t)mm * sizeof *rem);
        kk += (uint64_t)mm;
    }

    /* The encoder started from zero states, and wrote nothing else. */
    if (data != end || (in.pos + 7) / 8 != in.len
        || (in.state[0] | in.state[1] | in.state[2] | in.state[3]))
        goto corrupt;
    return 0;

corrupt:
    srnx_errorf(srnx, "corrupt SOC3 tokens or blocks near value %"PRIu64, kk);
    return SRNX_CORRUPT;
}

/* Each value that a filter yields depends on the last three, so one column's
 * filter keeps a processor waiting.  Filters for several columns do not
 * depend on each other, so running them in step costs little more. */

/* Most columns to filter in step, and values in each step's block. */
#define SOC3_MAX_LANES 4
#define SOC3_LANE_BLOCK 512

/** Reverses \a n_lanes filters on \a count values each. */
static inline __attribute__((always_inline)) void soc3_unfilter_n(
    struct rnx_filter *const *filter, int64_t *const *vals, int count,
    const int n_lanes)
{
    struct rnx_filter copy[SOC3_MAX_LANES];
    int64_t *ptr[SOC3_MAX_LANES];
    int ii, jj;

    for (jj = 0; jj < n_lanes; ++jj)
    {
        copy[jj] = *filter[jj];
        ptr[jj] = vals[jj];
    }
    for (ii = 0; ii < count; ++ii)
    {
        for (jj = 0; jj < n_lanes; ++jj)
        {
            int64_t val = (int64_t)((uint64_t)ptr[jj][ii]
                + (uint64_t)rnx_filter_predict(&copy[jj]));
            ptr[jj][ii] = val;
            rnx_filter_update(&copy[jj], val);
        }
    }
    for (jj = 0; jj < n_lanes; ++jj)
        *filter[jj] = copy[jj];
}

/** Reverses the filters and delta coding of the \a count columns \a sv[],
 * whose coded values are at \a coded[].  When one column ends, the next
 * takes its place, so they need not be equally long. */
static void soc3_unfilter_columns(struct soc3_values **sv, int64_t **coded,
    int count)
{
    struct soc3_values *lane[SOC3_MAX_LANES];
    struct rnx_filter *filter[SOC3_MAX_LANES];
    int64_t *vals[SOC3_MAX_LANES];
    uint64_t left[SOC3_MAX_LANES];
    int n_lanes = 0, next = 0, ii, len;

    for (;;)
    {
        for (; n_lanes < SOC3_MAX_LANES && next < count; ++next)
        {
            if (sv[next]->n_coded == 0)
                continue;
            lane[n_lanes] = sv[next];
            filter[n_lanes] = &sv[next]->filter;
            left[n_lanes] = sv[next]->n_coded;
            vals[n_lanes++] = coded[next];
        }
        if (n_lanes == 0)
            return;

        len = SOC3_LANE_BLOCK;
        for (ii = 0; ii < n_lanes; ++ii)
            if (left[ii] < (uint64_t)len)
                len = (int)left[ii];
        switch (n_lanes)
        {
        case 1: soc3_unfilter_n(filter, vals, len, 1); break;
        case 2: soc3_unfilter_n(filter, vals, len, 2); break;
        case 3: soc3_unfilter_n(filter, vals, len, 3); break;
        case 4: soc3_unfilter_n(filter, vals, len, 4); break;
        }

        for (ii = 0; ii < n_lanes; )
        {
            soc_undelta_block(lane[ii]->state, lane[ii]->order, vals[ii], len);
            vals[ii] += len;
            left[ii] -= (uint64_t)len;
            if (left[ii])
            {
                ii++;
                continue;
            }
            n_lanes--;
            lane[ii] = lane[n_lanes];
            filter[ii] = filter[n_lanes];
            vals[ii] = vals[n_lanes];
            left[ii] = left[n_lanes];
            /* The last lane, now here, still needs this step's deltas. */
        }
    }
}

/** Decodes the coded values of \a sv to the last places in
 * \a column[sv->n_values], without any predictions or scale. */
static int soc3_decode_coded(struct srnx_reader *srnx, struct soc3_values *sv,
    int64_t *column)
{
    int64_t *coded = column + (sv->n_values - sv->n_coded);
    int res = soc3_decode_tokens(srnx, sv, coded);

    if (!res && sv->filtered)
        soc3_unfilter_columns(&sv, &coded, 1);
    return res;
}

/** Moves the coded values from the end of \a column, where
 * soc3_decode_coded() put them, to their places, applying predictions and
 * the scale, and fills in the gaps and unpredicted values.
 *
 * \param[in] pr Predictor.
 * \param[in] ref Reference value for each value in \a column, if \a pr
 *   needs them.
 * \param[in] tt Time of each value in \a column, for rate predictors.
 */
static int soc3_place(
    struct srnx_reader *srnx,
    const struct soc3_values *sv,
    int64_t *column,
    struct soc_pred *pr,
    const int64_t *ref,
    const int64_t *tt
)
{
    const uint64_t n_values = sv->n_values;
    const int64_t num = sv->scale.num, den = sv->scale.den;
    const char *gaps = sv->gaps, *unpred = sv->unpred;
    uint64_t kk = 0, stop, n_gaps = sv->n_gaps, n_unpred = sv->n_unpred;
    /* Moving values from first to last never overwrites one that has not
     * moved yet. */
    const int64_t *coded = column + (n_values - sv->n_coded);
    int64_t last = 0, qq;
    int len, ii;

    for (;;)
    {
        stop = n_gaps ? kk + uleb128(&gaps) : n_values;
        while (kk < stop)
        {
            int64_t *out = column + kk;
            const uint64_t left = (uint64_t)(column + n_values - coded);

            /* Find some values with predictions. */
            len = stop - kk < 256 ? (int)(stop - kk) : 256;
            if (pr->kind == SRNX_PRED_RATE)
            {
                for (ii = 0; ii < len && (uint64_t)ii < left
                    && soc_predict(pr, ref, tt, n_values, kk + ii, &qq); ++ii)
                    out[ii] = (int64_t)((uint64_t)coded[ii] + (uint64_t)qq);
                len = ii;
            }
            else
            {
                if (pr->kind == SRNX_PRED_VALUE && n_unpred)
                {
                    for (ii = 0; ii < len && ref[kk + ii] != INT64_MIN; )
                        ii++;
                    len = ii;
                }
                if ((uint64_t)len > left)
                    goto corrupt;
                if (out != coded)
                    memmove(out, coded, (size_t)len * sizeof *out);
                if (pr->kind == SRNX_PRED_VALUE
                    && rnx_predict_values(&pr->calc, out, ref + kk, len) < len)
                    goto corrupt;
            }
            coded += len;

            if (len == 0)
            {
                /* There is no prediction here. */
                if (n_unpred == 0 || (pr->kind == SRNX_PRED_RATE
                    && soc_predict(pr, ref, tt, n_values, kk, &qq)))
                    goto corrupt;
                n_unpred--;
                last = (int64_t)((uint64_t)last + (uint64_t)sleb128(&unpred));
                out[0] = last;
                len = 1;
            }

            if (den != 1)
                for (ii = 0; ii < len; ++ii)
                    out[ii] = rnx_rational_value(&sv->scale, out[ii]);
            else if (num != 1)
                for (ii = 0; ii < len; ++ii)
                    out[ii] = (int64_t)((uint64_t)out[ii] * (uint64_t)num);
            kk += (uint64_t)len;
        }
        if (!n_gaps)
            break;
        for (stop = kk + uleb128(&gaps) + 1; kk < stop; ++kk)
            column[kk] = INT64_MIN;
        n_gaps--;
    }
    if (n_unpred == 0)
        return 0;

corrupt:
    srnx_errorf(srnx, "corrupt SOC3 values near satellite epoch %"PRIu64, kk);
    return SRNX_CORRUPT;
}

/** Decodes the RCLK chunk into \a srnx->clocks, if that is not done. */
static int srnx_load_clocks(struct srnx_reader *srnx)
{
    const char *rptr, *end;
    uint64_t len, u64, n_columns;
    struct soc_pred none = { 0 };
    int64_t *clocks;
    size_t n_epochs, n_absent, kk;
    int res, ii;

    if (srnx->clocks)
        return 0;
    res = srnx_load_ticks(srnx);
    if (res)
        return res;
    n_epochs = srnx->epoch_ticks_len;

    res = srnx_find_chunk(srnx, "RCLK", (uint64_t)srnx->next_offset, &rptr,
        &len, NULL, NULL);
    if (res == SRNX_NO_CHUNK)
        srnx_errorf(srnx, "missing RCLK chunk");
    if (res)
        return res;
    end = rptr + len;
    if (epoc_uleb128(&rptr, end, &n_columns) || n_columns >= SRNX_MAX_CLOCKS)
    {
        srnx_errorf(srnx, "corrupt RCLK chunk");
        return SRNX_CORRUPT;
    }
    n_columns++;
    clocks = malloc((n_epochs ? n_epochs : 1) * n_columns * sizeof *clocks);
    if (!clocks)
    {
        srnx_errorf(srnx, "allocation failed for receiver clock");
        return ENOMEM;
    }

    for (ii = 0; ii < (int)n_columns; ++ii)
    {
        int64_t *column = clocks + (size_t)ii * n_epochs;
        struct soc3_values sv = { 0 };

        sv.n_values = n_epochs;
        if (epoc_uleb128(&rptr, end, &u64) || u64 > (uint64_t)(end - rptr)
            || soc3_read_fields(&sv, rptr, rptr + u64, 0))
            break;
        res = soc3_decode_coded(srnx, &sv, column);
        if (!res)
            res = soc3_place(srnx, &sv, column, &none, NULL, NULL);
        /* Only gaps may have INT64_MIN.  The format reserves it, so that it
         * can mark absent values. */
        for (n_absent = kk = 0; !res && kk < n_epochs; ++kk)
            n_absent += column[kk] == INT64_MIN;
        if (!res && n_absent != sv.n_values - sv.n_coded)
        {
            srnx_errorf(srnx, "reserved value -2^63 in RCLK column %d", ii);
            res = SRNX_CORRUPT;
        }
        if (res)
        {
            free(clocks);
            return res;
        }
        rptr += u64;
    }
    if (ii < (int)n_columns || rptr != end)
    {
        free(clocks);
        srnx_errorf(srnx, "corrupt RCLK chunk");
        return SRNX_CORRUPT;
    }
    srnx->clocks = clocks;
    srnx->n_clocks = (int)n_columns;
    return 0;
}

/** Reads the fields of a SOC2 or SOC3 chunk into \a ff.
 *
 * On entry, \a ff is zero except for its name, obs_idx, soc3, chunk_offset,
 * lli_offset and n_values.  \a rptr points just past the signal's LLIs, and
 * \a payload_end at the end of the chunk's payload.
 */
static int soc_parse(
    struct srnx_reader *srnx,
    struct soc_fields *ff,
    const char *rptr,
    const char *payload_end
)
{
    struct soc_pred *pr = &ff->pr;
    struct srnx_obs_code *codes;
    uint64_t mode, u64, ssi_ref;
    int sys_idx, n_codes, ii, kind;

    sys_idx = srnx->sys_idx[ff->name.name[0] & 31];
    codes = srnx->sys_info[sys_idx].code;
    n_codes = srnx->sys_info[sys_idx].codes_len;

    /* Mode value: SSI reference and predictor kind. */
    if (epoc_uleb128(&rptr, payload_end, &mode))
        goto corrupt;
    kind = (int)(mode & (ff->soc3 ? 7 : 3));
    ssi_ref = mode >> (ff->soc3 ? 3 : 2);
    if (kind > (ff->soc3 ? SRNX_PRED_RATE_CLOCK : SRNX_PRED_RATE))
    {
        srnx_errorf(srnx, "unsupported predictor kind %d at %"PRId64, kind,
            ff->chunk_offset);
        return SRNX_CORRUPT;
    }
    if (ssi_ref > (uint64_t)n_codes)
        goto corrupt;
    ff->ssi_ref = (int)ssi_ref;
    if (ff->ssi_ref && codes[ff->ssi_ref - 1].name[0] != 'S')
    {
        srnx_errorf(srnx, "SSI reference is not a signal strength at %"PRId64,
            ff->chunk_offset);
        return SRNX_CORRUPT;
    }
    /* Old versions of rnx2srnx wrote SOC2 chunks like this. */
    if (ff->soc3 && ff->ssi_ref == ff->obs_idx + 1)
    {
        srnx_errorf(srnx, "SOC3 chunk is its own SSI reference at %"PRId64,
            ff->chunk_offset);
        return SRNX_CORRUPT;
    }
    /* Apart from the clock, kinds 3 and 4 are like kinds 0 and 2. */
    pr->kind = kind == SRNX_PRED_CLOCK ? SRNX_PRED_NONE
        : kind == SRNX_PRED_RATE_CLOCK ? SRNX_PRED_RATE : kind;

    /* SSIs (decoded later by srnx_read_obs_ssi_lli()). */
    ff->ssi_offset = rptr - srnx->data;
    if (epoc_uleb128(&rptr, payload_end, &u64)
        || u64 > (uint64_t)(payload_end - rptr))
        goto corrupt;
    rptr += u64;

    /* Predictor fields. */
    if (pr->kind != SRNX_PRED_NONE)
    {
        if (epoc_uleb128(&rptr, payload_end, &u64)
            || epoc_sleb128(&rptr, payload_end, &pr->num)
            || epoc_uleb128(&rptr, payload_end, &pr->den))
            goto corrupt;
        if (pr->kind == SRNX_PRED_RATE)
        {
            uint64_t stencil;
            if (epoc_uleb128(&rptr, payload_end, &stencil) || stencil > 2
                || epoc_uleb128(&rptr, payload_end, &pr->max_span))
                goto corrupt;
            pr->stencil = (int)stencil;
        }
        if (u64 >= (uint64_t)n_codes
            || (int)u64 == ff->obs_idx || pr->den == 0)
            goto corrupt;
        pr->ref = (int)u64;
    }
    if (kind >= SRNX_PRED_CLOCK)
    {
        if (epoc_uleb128(&rptr, payload_end, &ff->clock_idx)
            || epoc_sleb128(&rptr, payload_end, &ff->clock_num)
            || epoc_uleb128(&rptr, payload_end, &ff->clock_den)
            || ff->clock_den == 0)
            goto corrupt;
    }

    if (ff->soc3)
    {
        const struct rnx_rational *rs = &ff->packed.scale;

        ff->packed.n_values = ff->n_values;
        if (soc3_read_fields(&ff->packed, rptr, payload_end, kind != 0))
            goto corrupt;
        ff->data_end = payload_end;
        /* Predictions are divided by the scale in the same rounding. */
        ff->scale = 1;
        if (__builtin_mul_overflow(pr->num, rs->den, &pr->num)
            || __builtin_mul_overflow(pr->den, rs->num, &pr->den)
            || __builtin_mul_overflow(ff->clock_num, rs->den, &ff->clock_num)
            || __builtin_mul_overflow(ff->clock_den, rs->num, &ff->clock_den))
            goto corrupt;
        return 0;
    }

    /* SOC2 packed observation data header. */
    if (epoc_uleb128(&rptr, payload_end, &u64)
        || u64 > (uint64_t)(payload_end - rptr))
        goto corrupt;
    ff->data_end = rptr + u64;
    u64 = uleb128(&rptr);
    if (u64 > 15 || rptr > ff->data_end)
        goto corrupt;
    ff->order = (int)(u64 & 7);
    ff->scale = u64 & 8 ? uleb128(&rptr) : 1;
    if (ff->scale == 0 || ff->scale > 1000000000 || rptr > ff->data_end)
        goto corrupt;
    for (ii = 0; ii < ff->order; ++ii)
        ff->state[ii] = sleb128(&rptr);
    if (rptr > ff->data_end)
        goto corrupt;
    ff->data = rptr;
    return 0;

corrupt:
    srnx_errorf(srnx, "corrupt %s chunk at %"PRId64, ff->soc3 ? "SOC3" : "SOC2",
        ff->chunk_offset);
    return SRNX_CORRUPT;
}

/** Completely decodes the signal that \a ff describes. */
static int soc_finish(
    struct srnx_reader *srnx,
    struct soc_fields *ff,
    int depth,
    struct srnx_obs_reader **p_rdr
)
{
    const struct srnx_column *ref_col = NULL;
    const struct srnx_satellite_name name = ff->name;
    const uint64_t n_values = ff->n_values;
    struct soc_pred *pr = &ff->pr;
    const int64_t *ref;
    int64_t *t7 = NULL, *clock = NULL, *column;
    int res;

    if (pr->kind != SRNX_PRED_NONE && depth >= 2)
    {
        srnx_errorf(srnx, "prediction chain too long at %"PRId64,
            ff->chunk_offset);
        return SRNX_CORRUPT;
    }

    res = obs_reader_reset(srnx, p_rdr);
    if (res)
        return res;
    (*p_rdr)->parent = srnx;
    (*p_rdr)->name = name;
    (*p_rdr)->n_values = n_values;
    (*p_rdr)->scale = (unsigned int)ff->scale;
    (*p_rdr)->lli_offset = ff->lli_offset;
    (*p_rdr)->ssi_offset = ff->ssi_offset;
    (*p_rdr)->ssi_ref = ff->ssi_ref;
    (*p_rdr)->pred_kind = pr->kind;
    (*p_rdr)->data_offset = ff->data_end - srnx->data;
    (*p_rdr)->data_end = ff->data_end - srnx->data;
    (*p_rdr)->column = column = ff->column ? ff->column
        : malloc(n_values * sizeof *column);
    if (!column)
    {
        srnx_errorf(srnx, "allocation failed for column of length %"PRIu64, n_values);
        return ENOMEM;
    }

    /* A column already decoded as a reference need not be decoded again. */
    {
        const struct srnx_column *col = column_lookup(srnx, name, ff->obs_idx);
        if (col && col->n_values == n_values)
        {
            memcpy(column, col->values, n_values * sizeof *col->values);
            return 0;
        }
    }

    /* Reference values and, for rate predictors, satellite epoch times. */
    if (pr->kind != SRNX_PRED_NONE)
    {
        res = srnx_column_values(srnx, name, pr->ref, depth + 1, &ref_col);
        if (res)
            return res;
        if (ref_col->n_values != n_values)
        {
            srnx_errorf(srnx, "wrong number of values in the reference for"
                " the chunk at %"PRId64, ff->chunk_offset);
            return SRNX_CORRUPT;
        }
        if (pr->kind == SRNX_PRED_RATE)
        {
            res = srnx_satellite_times(srnx, name, n_values, &t7);
            if (res)
                return res;
        }
        rnx_predictor_init(&pr->calc, pr->num, pr->den,
            srnx->epo2 ? RNX_TICKS_PER_SEC_E12 : RNX_TICKS_PER_SEC_E7,
            (int64_t)ff->scale);
    }
    if (ff->clock_den)
    {
        res = srnx_load_clocks(srnx);
        if (!res && ff->clock_idx >= (uint64_t)srnx->n_clocks)
        {
            srnx_errorf(srnx, "chunk at %"PRId64" uses a clock column"
                " that RCLK lacks", ff->chunk_offset);
            res = SRNX_CORRUPT;
        }
        if (!res)
            res = srnx_satellite_epochs(srnx, name, n_values, srnx->clocks
                + ff->clock_idx * srnx->epoch_ticks_len, &clock);
        if (res)
        {
            free(t7);
            return res;
        }
        if (pr->kind == SRNX_PRED_NONE)
        {
            /* The clock is the reference. */
            pr->kind = SRNX_PRED_VALUE;
            rnx_predictor_init(&pr->calc, ff->clock_num, ff->clock_den, 0, 1);
        }
        else
        {
            pr->clock = clock;
            rnx_predictor_init(&pr->clock_calc, ff->clock_num, ff->clock_den, 0, 1);
        }
    }

    ref = ref_col ? ref_col->values : clock;
    if (ff->soc3)
    {
        res = ff->column ? 0 : soc3_decode_coded(srnx, &ff->packed, column);
        if (!res)
            res = soc3_place(srnx, &ff->packed, column, pr, ref, t7);
    }
    else
    {
        res = soc2_decode_blocks(srnx, column, n_values, ff->data, ff->data_end,
            ff->order, ff->state, (int64_t)ff->scale, pr, ref, t7);
    }
    free(t7);
    free(clock);
    return res;
}

/** Opens a reader for observation index \a obs_idx of satellite \a name.
 *
 * If \a parse is not NULL, this only fills that in, and fails if the column
 * is not in a SOC2 or SOC3 chunk or is already prepared.
 *
 * \a depth is how many prediction steps lead to this column: 0 for a
 * column the caller asked for, 1 for its reference, 2 for the reference's
 * reference, which must not itself use a predictor.
 */
static int srnx_open_obs_internal(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int obs_idx,
    int depth,
    struct soc_fields *parse,
    struct srnx_obs_reader **p_rdr
)
{
    const char *rptr, *payload_end;
    uint64_t u64, n_values, lli_offset, data_end, scale_order, scale;
    int64_t socd_offset;
    struct srnx_obs_code code;
    int sys_idx, err;
    struct soc_fields **p_ready;

    /* Has srnx_prepare_columns() started on it? */
    for (p_ready = &srnx->prepared; *p_ready; p_ready = &(*p_ready)->next)
    {
        struct soc_fields *ff = *p_ready;
        if (ff->obs_idx != obs_idx || memcmp(ff->name.name, name.name, 3))
            continue;
        if (parse)
            return SRNX_UNKNOWN_CODE;
        *p_ready = ff->next;
        err = soc_finish(srnx, ff, depth, p_rdr);
        /* The reader has any ff->column now, unless there was none. */
        if (!*p_rdr || (*p_rdr)->column != ff->column)
            free(ff->column);
        free(ff);
        return err;
    }

    /* Is the satellite system known for this file? */
    sys_idx = srnx->sys_idx[name.name[0] & 31];
    if (!sys_idx)
    {
        srnx_errorf(srnx, "unsupported satellite system %c", name.name[0]);
        return SRNX_UNKNOWN_SYSTEM;
    }

    /* Is the observation index valid for the satellite system? */
    if (obs_idx < 0 || obs_idx >= srnx->sys_info[sys_idx].codes_len)
    {
        srnx_errorf(srnx, "observation index %d not valid for system %c", obs_idx, name.name[0]);
        return SRNX_UNKNOWN_CODE;
    }

    /* Grab the name of the observation code. */
    memcpy(&code, srnx->sys_info[sys_idx].code + obs_idx, sizeof code);

    /* Try to find the SOCD chunk. */
    socd_offset = srnx_find_socd(srnx, name, code);
    if (socd_offset < 0)
    {
        return socd_offset;
    }

    /* How big is the SOCD payload? */
    if (srnx_chunk_length(srnx, (uint64_t)socd_offset, &rptr, &u64))
        return SRNX_CORRUPT;
    payload_end = rptr + u64;
    rptr += 8; /* srnx_find_socd() verifies observation name */

    /* Read number of observations. */
    if (epoc_uleb128(&rptr, payload_end, &n_values) || n_values >= INT_MAX)
    {
        srnx_errorf(srnx, "oversize observation count at %"PRId64, socd_offset);
        return SRNX_CORRUPT;
    }

    ++n_values;

    /* Skip LLI indicators. */
    lli_offset = rptr - srnx->data;
    if (epoc_uleb128(&rptr, payload_end, &u64)
        || u64 > (uint64_t)(payload_end - rptr))
    {
        srnx_errorf(srnx, "oversize LLI set at %"PRId64, socd_offset);
        return SRNX_CORRUPT;
    }
    rptr += u64;

    /* SOC2 and SOC3 chunks are decoded completely here. */
    if (memcmp(srnx->data + socd_offset, "SOCD", 4))
    {
        struct soc_fields fields = { 0 };
        fields.name = name;
        fields.obs_idx = obs_idx;
        fields.soc3 = srnx->data[socd_offset + 3] == '3';
        fields.chunk_offset = socd_offset;
        fields.lli_offset = lli_offset;
        fields.n_values = n_values;
        err = soc_parse(srnx, &fields, rptr, payload_end);
        if (err || !parse)
            return err ? err : soc_finish(srnx, &fields, depth, p_rdr);
        *parse = fields;
        return 0;
    }
    if (parse)
        return SRNX_UNKNOWN_CODE; /* there is nothing to prepare */

    /* Then skip SSI indicators. */
    if (epoc_uleb128(&rptr, payload_end, &u64)
        || u64 > (uint64_t)(payload_end - rptr))
    {
        srnx_errorf(srnx, "oversize SSI set at %"PRId64, socd_offset);
        return SRNX_CORRUPT;
    }
    rptr += u64;

    /* How long is the packed observation data? */
    if (epoc_uleb128(&rptr, payload_end, &u64)
        || u64 > (uint64_t)(payload_end - rptr))
    {
        srnx_errorf(srnx, "oversize observation set at %"PRId64, socd_offset);
        return SRNX_CORRUPT;
    }
    data_end = rptr - srnx->data + u64;

    /* Read the scale-presence and order value. */
    if (epoc_uleb128(&rptr, srnx->data + data_end, &scale_order)
        || scale_order > 15)
    {
        srnx_errorf(srnx, "oversize order value at %"PRId64, socd_offset);
        return SRNX_CORRUPT;
    }

    /* Is there a scale value? */
    scale = 1;
    if (scale_order & 8)
    {
        if (epoc_uleb128(&rptr, srnx->data + data_end, &scale)
            || scale > 1000000000)
        {
            srnx_errorf(srnx, "oversize scale at %"PRId64, socd_offset);
            return SRNX_CORRUPT;
        }
    }

    /* Allocate (or reset) *p_rdr. */
    err = obs_reader_reset(srnx, p_rdr);
    if (err)
    {
        return err;
    }

    /* Store everything we need to keep. */
    (*p_rdr)->name = name;
    (*p_rdr)->order = scale_order & 7;
    (*p_rdr)->parent = srnx;
    (*p_rdr)->n_values = n_values;
    (*p_rdr)->scale = scale;
    (*p_rdr)->lli_offset = lli_offset;
    (*p_rdr)->data_offset = rptr - srnx->data;
    (*p_rdr)->data_end = data_end;

    /* Initialize the delta decoder. */
    err = prime_delta_decoder(*p_rdr);
    if (err)
    {
        srnx_errorf(srnx, "unable to initialize delta decoder at %"PRId64, socd_offset);
        return err;
    }

    return 0;
}

/* Doc comment in srnx.h. */
int srnx_open_obs_by_index(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int obs_idx,
    struct srnx_obs_reader **p_rdr
)
{
    return srnx_open_obs_internal(srnx, name, obs_idx, 0, NULL, p_rdr);
}

/* Doc comment in srnx.h. */
void srnx_free_obs_reader(struct srnx_obs_reader *p_socd)
{
    if (p_socd)
    {
        free(p_socd->column);
    }
    free(p_socd);
}

/** Decompresses indicators from [\a in, \a end) into \a out.
 *
 * \param[out] out Receives decompressed indicators.
 * \param[in] n_values Number of indicators to decompress.
 * \param[in] in Start of RLE-compressed indicators.
 * \param[in] end End-plus-1 of RLE-compressed indicators.
 * \returns Zero on success, else negative \a srnx_errno on failure.
 */
static int decompress_indicators(
    char *out,
    uint64_t n_values,
    const char *in,
    const char *end
)
{
    static const char alphabet[] = " 0123456789";
    uint64_t ii, val, count;

    /* Decompress the RLE-compressed data.
     * Each run is a single ULEB128: val = (count-1)*11 + idx, where
     * idx indexes alphabet[] (0=' ', 1..10='0'..'9'). */
    for (ii = 0; in < end; )
    {
        val = uleb128(&in);
        count = val / 11 + 1;
        if (ii + count > n_values)
        {
            return SRNX_CORRUPT;
        }
        memset(out + ii, alphabet[val % 11], count);
        ii += count;
    }
    if (in > end)
    {
        return SRNX_CORRUPT;
    }

    /* Fill any remaining indicators with spaces. */
    memset(out + ii, ' ', n_values - ii);
    return 0;
}

/** Decompresses SSIs coded against an SSI reference: a twelve-symbol
 * RLE whose symbol 11 means the SSI predicted from the reference.
 */
static int decompress_predicted_ssis(
    struct srnx_obs_reader *p_socd,
    char *out,
    const char *in,
    const char *end
)
{
    static const char alphabet[] = " 0123456789";
    const struct srnx_column *col;
    uint64_t ii, kk, val, count, n_values = p_socd->n_values;
    int res;

    /* An SSI reference is not a step of this chunk's prediction chain. */
    res = srnx_column_values(p_socd->parent, p_socd->name,
        p_socd->ssi_ref - 1, 0, &col);
    if (res)
        return res;
    if (col->n_values != n_values)
        return SRNX_CORRUPT;

    for (ii = 0; in < end; )
    {
        val = uleb128(&in);
        count = val / 12 + 1;
        if (ii + count > n_values)
            return SRNX_CORRUPT;
        if (val % 12 < 11)
        {
            memset(out + ii, alphabet[val % 12], count);
        }
        else
        {
            for (kk = ii; kk < ii + count; ++kk)
            {
                if (col->values[kk] == INT64_MIN)
                    return SRNX_CORRUPT;
                out[kk] = rnx_ssi_from_strength(col->values[kk]);
            }
        }
        ii += count;
    }
    if (in > end)
        return SRNX_CORRUPT;
    memset(out + ii, ' ', n_values - ii);
    return 0;
}

/* Doc comment in srnx.h. */
int srnx_read_obs_ssi_lli(
    struct srnx_obs_reader *p_socd,
    int *p_n_values,
    char **p_lli,
    char **p_ssi
)
{
    uint64_t u64, n_values;
    const char *inds;
    char *cp;
    int res;

    /* (Re-)Allocate the LLI and SSI arrays. */
    n_values = p_socd->n_values;
    cp = realloc(*p_lli, n_values);
    if (!cp)
    {
        srnx_errorf(p_socd->parent, "allocation failed for LLI array of length %"PRIu64, n_values);
        return ENOMEM;
    }
    *p_lli = cp;
    cp = realloc(*p_ssi, n_values);
    if (!cp)
    {
        srnx_errorf(p_socd->parent, "allocation failed for SSI array of length %"PRIu64, n_values);
        return ENOMEM;
    }
    *p_ssi = cp;
    *p_n_values = n_values;

    /* Decompress the LLIs. */
    inds = p_socd->parent->data + p_socd->lli_offset;
    u64 = uleb128(&inds);
    res = decompress_indicators(*p_lli, n_values, inds, inds + u64);
    if (res)
    {
        srnx_errorf(p_socd->parent, "unable to decompress LLIs at %"PRIu64, p_socd->lli_offset);
        return res;
    }
    inds += u64; /* bounds-checked by srnx_open_obs_by_index() */

    /* Decompress the SSIs. */
    if (p_socd->column)
    {
        inds = p_socd->parent->data + p_socd->ssi_offset;
    }
    u64 = uleb128(&inds);
    if (p_socd->ssi_ref)
    {
        res = decompress_predicted_ssis(p_socd, *p_ssi, inds, inds + u64);
    }
    else
    {
        res = decompress_indicators(*p_ssi, n_values, inds, inds + u64);
    }
    if (res)
    {
        srnx_errorf(p_socd->parent, "unable to decompress SSIs after LLIs at %"PRIu64, p_socd->lli_offset);
    }
    return res;
}

/** Reverses delta filtering and scales the outputs in \a p_socd.
 *
 * \param[in,out] p_socd Observation reader object.
 * \param[in] idx One past the last observation to decode.
 */
static void undelta_and_scale(
    struct srnx_obs_reader *p_socd,
    int idx
)
{
    unsigned int scale = p_socd->scale;
    uint64_t y0, y1, y2, y3, y4, y5, y6; /* sums are modulo 2^64 */
    int ii;

    /* Load current delta state. */
    switch (p_socd->order)
    {
    case 7: y6 = p_socd->delta[6]; /* fall through */
    case 6: y5 = p_socd->delta[5]; /* fall through */
    case 5: y4 = p_socd->delta[4]; /* fall through */
    case 4: y3 = p_socd->delta[3]; /* fall through */
    case 3: y2 = p_socd->delta[2]; /* fall through */
    case 2: y1 = p_socd->delta[1]; /* fall through */
    case 1: y0 = p_socd->delta[0]; break;
    }

    /* Do the delta decoding and scaling. */
    switch (p_socd->order)
    {
    case 0:
        /* values are encoded directly, just update y0 */
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y0 = p_socd->obs[ii];
            p_socd->obs[ii] = y0 * scale;
        }
        break;

    case 1:
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y0 += p_socd->obs[ii];
            p_socd->obs[ii] = y0 * scale;
        }
        break;

    case 2:
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y1 += p_socd->obs[ii];
            y0 += y1;
            p_socd->obs[ii] = y0 * scale;
        }
        break;

    case 3:
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y2 += p_socd->obs[ii];
            y1 += y2; y0 += y1;
            p_socd->obs[ii] = y0 * scale;
        }
        break;

    case 4:
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y3 += p_socd->obs[ii];
            y2 += y3; y1 += y2; y0 += y1;
            p_socd->obs[ii] = y0 * scale;
        }
        break;

    case 5:
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y4 += p_socd->obs[ii];
            y3 += y4; y2 += y3; y1 += y2; y0 += y1;
            p_socd->obs[ii] = y0 * scale;
        }
        break;

    case 6:
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y5 += p_socd->obs[ii];
            y4 += y5; y3 += y4; y2 += y3; y1 += y2; y0 += y1;
            p_socd->obs[ii] = y0 * scale;
        }
        break;

    case 7:
        for (ii = p_socd->obs_valid; ii < idx; ++ii)
        {
            y6 += p_socd->obs[ii];
            y5 += y6; y4 += y5; y3 += y4; y2 += y3; y1 += y2; y0 += y1;
            p_socd->obs[ii] = y0 * scale;
        }
        break;
    }

    /* Update *p_socd. */
    p_socd->obs_valid = idx;
    switch (p_socd->order)
    {
    case 7: p_socd->delta[6] = y6; /* fall through */
    case 6: p_socd->delta[5] = y5; /* fall through */
    case 5: p_socd->delta[4] = y4; /* fall through */
    case 4: p_socd->delta[3] = y3; /* fall through */
    case 3: p_socd->delta[2] = y2; /* fall through */
    case 2: p_socd->delta[1] = y1; /* fall through */
    case 1: p_socd->delta[0] = y0; break;
    }
}

/** Attempts to decode observations from the SRNX file into \a p_socd.
 *
 * This reads observations from \a p_socd->data_offset into
 * \a p_socd->obs, decompressing as indicated by the data.
 *
 * \param[in,out] p_socd Observation reader to update.
 * \returns Zero on success, including if \a p_socd->data_offset is at
 *   the end of the SOCD chunk's data.  Otherwise a negative
 *   \a srnx_errno.
 */
static int decode_observations(
    struct srnx_obs_reader *p_socd
)
{
    const char *data, *end;
    size_t avail;
    uint64_t u64;
    int count, bits, idx, res, ii;
    char ch;

    /* Pack down valid observations to the start. */
    if (p_socd->obs_idx > 0)
    {
        p_socd->obs_valid -= p_socd->obs_idx;
        if (p_socd->obs_valid > 0)
        {
            memmove(p_socd->obs, p_socd->obs + p_socd->obs_idx,
                p_socd->obs_valid * sizeof(p_socd->obs[0]));
        }
    }
    idx = p_socd->obs_valid;

    /* Try to read more until we cannot read any more. */
    data = p_socd->parent->data + p_socd->data_offset;
    end = p_socd->parent->data + p_socd->data_end;
    while (data < end || p_socd->block_left > 0)
    {
        /* How many observations can we read right now? */
        avail = sizeof(p_socd->obs) / sizeof(p_socd->obs[0]) - idx;

        /* Do we have block-coded observations to read? */
    try_block:
        if ((count = p_socd->block_left) > 0)
        {
            /* Don't overrun our observation array. */
            if ((size_t)count > avail)
            {
                count = avail;
            }

            /* Decode according to block encoding scheme. */
            if (p_socd->block_code == BLOCK_SLEB128)
            {
                for (ii = 0; ii < count; ++ii)
                {
                    p_socd->obs[idx++] = sleb128(&data);
                    if (data > end)
                    {
                        p_socd->block_left -= ii;
                        srnx_errorf(p_socd->parent, "oversize SLEB128 block");
                        res = SRNX_CORRUPT;
                        goto out;
                    }
                }
            }
            else if (p_socd->block_code == BLOCK_ZERO)
            {
                ii = count;
                memset(p_socd->obs + idx, 0, ii * sizeof(p_socd->obs[0]));
                idx += ii;
            }
            else if (p_socd->block_code == BLOCK_ABSENT)
            {
                /* Finalize pending delta-coded values before inserting absent
                 * markers; the delta accumulator must not advance for absent
                 * values. */
                undelta_and_scale(p_socd, idx);
                ii = count;
                while (count-- > 0)
                    p_socd->obs[idx++] = INT64_MIN;
                p_socd->obs_valid = idx;
            }
            else
            {
                srnx_errorf(p_socd->parent, "unexpected block code %d", p_socd->block_code);
                res = SRNX_IMPLEMENTATION_ERROR;
                goto out;
            }

            /* Update bookkeeping. */
            p_socd->block_left -= ii;
            avail -= ii;
        }

        /* After a partial-block decode (block_left > 0 and obs buffer full),
         * or after consuming all packed data exactly, stop here. */
        if (p_socd->block_left > 0 || data >= end)
            break;

        /* The next byte indicates the encoding scheme. */
        ch = *data++;
        if ((unsigned char)ch == BLOCK_ABSENT
            || (unsigned char)ch == BLOCK_ZERO
            || (unsigned char)ch == BLOCK_SLEB128)
        {
            u64 = uleb128(&data);
            if (u64 > INT_MAX || data > end)
            {
                srnx_errorf(p_socd->parent, "oversize block count");
                res = SRNX_CORRUPT;
                goto out;
            }
            /* Store count (not count-1) in block_left. */
            p_socd->block_left = (int)u64 + 1;
            p_socd->block_code = ch;
            goto try_block;
        }

        /* It looks like a transposed bit matrix.
         * Top three bits select width: 000=8, 001=16, 010=24, 011=32,
         *   100=40, 101=48, 110=112.
         * Bottom five bits are k; bits per value = k+1 (1..32).
         * Cast to unsigned char before shifting to avoid sign-extension UB. */
        if ((unsigned char)ch >> 5 == RNX_N_BLOCK_SIZES)   /* 0xE0-0xFC are reserved */
        {
            srnx_errorf(p_socd->parent, "unsupported block code %d", ch);
            res = SRNX_CORRUPT;
            goto out;
        }
        count = rnx_block_sizes[(unsigned char)ch >> 5];
        bits = ((unsigned char)ch & 31) + 1; /* bits per output value: 1..32 */

        /* Do we have enough data? */
        if (data + (count >> 3) * bits > end)
        {
            srnx_errorf(p_socd->parent, "oversize bit matrix");
            res = SRNX_CORRUPT;
            goto out;
        }

        /* Would this overflow the observation buffer? */
        if (avail < (size_t)count)
        {
            data--;  /* put back the block header byte */
            break;
        }

        /* Transpose the matrix.  The block is a K-rows × (count/8)-bytes
         * row-major bit matrix; transpose() handles all supported widths. */
        transpose(p_socd->obs + idx, data, bits, count);

        /* Update bookkeeping. */
        data += (count >> 3) * bits;
        idx += count;
    }

    /* Decode deltas and scale observations. */
    undelta_and_scale(p_socd, idx);
    res = 0;

out:
    p_socd->data_offset = data - p_socd->parent->data;
    p_socd->obs_idx = idx;
    return res;
}

/* Doc comment in srnx.h. */
int srnx_read_obs_value(
    struct srnx_obs_reader *p_socd,
    int64_t *p_value
)
{
    int res;

    /* SOC2 and SOC3 readers hold every value already. */
    if (p_socd->column)
    {
        if (p_socd->column_idx >= p_socd->n_values)
            return SRNX_END_OF_DATA;
        *p_value = p_socd->column[p_socd->column_idx++];
        return 0;
    }

    /* Do we need more observations? */
    if (p_socd->obs_idx >= p_socd->obs_valid)
    {
        /* A pending BLOCK_ABSENT/BLOCK_ZERO run can still produce more
         * values with no further bytes to read (see decode_observations()'s
         * own "while (data < end || p_socd->block_left > 0)" loop
         * condition); block_left must be checked here too, or a block
         * that hits the end of the packed data mid-run is reported as
         * SRNX_END_OF_DATA one call early.
         */
        if (p_socd->data_offset < p_socd->data_end || p_socd->block_left > 0)
        {
            res = decode_observations(p_socd);
            if (res)
            {
                return res;
            }

            /* decode_observations() leaves obs_idx == obs_valid, on
             * the assumption (true for srnx_get_obs_by_index(), which
             * always drains obs[] via memcpy() before decoding more)
             * that everything just decoded has already been consumed.
             * For incremental single-value reads, rewind to the start
             * of the freshly decoded batch.
             */
            p_socd->obs_idx = 0;
        }
        else
        {
            p_socd->obs_valid = 0;
        }

        if (!p_socd->obs_valid)
        {
            return SRNX_END_OF_DATA;
        }
    }

    *p_value = p_socd->obs[p_socd->obs_idx++];
    return 0;
}

/** Looks up the index for a satellite and observation code combination.
 *
 * \param[in] srnx SRNX reader to use.
 * \param[in] name Satellite name to look up.
 * \param[in] code Observation code name to look up.
 * \returns Non-negative index on success, or else \a SRNX_UNKNOWN_NAME
 *   or \a SRNX_UNKNOWN_SYSTEM on failure.
 */
static int srnx_obs_name_to_idx(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    struct srnx_obs_code code
)
{
    int ii, sys_idx, n_codes;

    /* Find the satellite's system index. */
    sys_idx = srnx->sys_idx[name.name[0] & 31];
    if (!sys_idx || !(n_codes = srnx->sys_info[sys_idx].codes_len))
    {
        srnx_errorf(srnx, "unsupported satellite system for '\\x%02x%02x%02x%02x' (%.4x)",
            name.name[0], name.name[1], name.name[2], name.name[3], name.name);
        return SRNX_UNKNOWN_SYSTEM;
    }

    for (ii = 0; ii < n_codes; ++ii)
    {
        if (!memcmp(srnx->sys_info[sys_idx].code[ii].name, code.name, sizeof code.name))
        {
            break;
        }
    }

    if (ii == n_codes)
    {
        srnx_errorf(srnx, "found no observation code '\\x%02x%02x%02x%02x' (%.4s) for satellite '\\x%02x%02x%02x%02x' (%.4s)",
            code.name[0], code.name[1], code.name[2], code.name[3], code.name,
            name.name[0], name.name[1], name.name[2], name.name[3], name.name);
        return SRNX_UNKNOWN_CODE;
    }

    return ii;
}

/* ---- Decoding several columns together ---- */

/** Frees everything left from srnx_prepare_columns(). */
static void srnx_drop_prepared(struct srnx_reader *srnx)
{
    while (srnx->prepared)
    {
        struct soc_fields *ff = srnx->prepared;
        srnx->prepared = ff->next;
        free(ff->column);
        free(ff);
    }
}

/* Doc comment in rnx_priv.h. */
int srnx_has_old_columns(struct srnx_reader *srnx)
{
    return srnx_has_any_chunk(srnx, "SOCDSOC2");
}

/* Doc comment in rnx_priv.h. */
int srnx_get_coded_values(struct srnx_reader *srnx,
    struct srnx_satellite_name name, int obs_idx, int64_t **p_vals,
    uint64_t *p_count)
{
    struct soc_fields fields = { 0 };
    int64_t *vals;
    int res;

    *p_count = 0;
    res = srnx_open_obs_internal(srnx, name, obs_idx, 0, &fields, NULL);
    if (res)
        return res;
    if (!fields.soc3)
        return SRNX_UNKNOWN_CODE;
    vals = realloc(*p_vals, (fields.packed.n_coded + 1) * sizeof *vals);
    if (!vals)
        return ENOMEM;
    *p_vals = vals;
    fields.packed.order = 0; /* keep deltas as they are */
    res = soc3_decode_tokens(srnx, &fields.packed, vals);
    if (!res)
        *p_count = fields.packed.n_coded;
    return res;
}

/* Most columns to prepare at once. */
#define SRNX_MAX_PREPARED 32

/** Starts to decode the \a count columns \a idx[] of satellite \a name, and
 * those that they refer to, for srnx_open_obs_internal() to finish.
 *
 * This is only for speed: a column that is not prepared, such as one with an
 * error, is decoded when it is opened.  The columns that others refer to are
 * decoded completely and cached.
 */
static void srnx_prepare_columns(struct srnx_reader *srnx,
    struct srnx_satellite_name name, int count, const int *idx)
{
    struct soc3_values *ready[SRNX_MAX_PREPARED];
    int64_t *coded[SRNX_MAX_PREPARED];
    int want[SRNX_MAX_PREPARED], is_ref[SRNX_MAX_PREPARED] = { 0 };
    int n_want = 0, n_ready = 0, ii, jj, kk;

    srnx_drop_prepared(srnx);
    for (ii = 0; ii < count && n_want < SRNX_MAX_PREPARED; ++ii)
        want[n_want++] = idx[ii];

    /* This list grows as columns turn out to refer to others. */
    for (ii = 0; ii < n_want; ++ii)
    {
        struct soc_fields *ff;
        int refs[2];

        if (column_lookup(srnx, name, want[ii]))
            continue;
        ff = calloc(1, sizeof *ff);
        if (!ff)
            break;
        if (srnx_open_obs_internal(srnx, name, want[ii], 0, ff, NULL))
        {
            free(ff);
            continue;
        }
        ff->next = srnx->prepared;
        srnx->prepared = ff;

        refs[0] = ff->pr.kind != SRNX_PRED_NONE ? ff->pr.ref : -1;
        refs[1] = ff->ssi_ref - 1;
        for (jj = 0; jj < 2; ++jj)
        {
            if (refs[jj] < 0)
                continue;
            for (kk = 0; kk < n_want && want[kk] != refs[jj]; )
                kk++;
            if (kk == SRNX_MAX_PREPARED)
                continue;
            if (kk == n_want)
                want[n_want++] = refs[jj];
            is_ref[kk] |= 1 << jj;
        }

        if (ff->soc3 && ff->packed.filtered)
        {
            ff->column = malloc(ff->n_values * sizeof *ff->column);
            if (!ff->column)
                continue;
            coded[n_ready] = ff->column + (ff->n_values - ff->packed.n_coded);
            if (soc3_decode_tokens(srnx, &ff->packed, coded[n_ready]))
            {
                free(ff->column);
                ff->column = NULL;
                continue;
            }
            ready[n_ready++] = &ff->packed;
        }
    }

    soc3_unfilter_columns(ready, coded, n_ready);

    for (ii = 0; ii < n_want; ++ii)
    {
        const struct srnx_column *col;
        /* A predictor's reference has a limited depth, but an SSI
         * reference does not. */
        if (is_ref[ii])
            srnx_column_values(srnx, name, want[ii], is_ref[ii] & 1, &col);
    }
    srnx->errmsg[0] = '\0'; /* opening a column will report its errors */
}

/* Doc comment in srnx.h. */
int srnx_get_obs_by_name(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int codes_len,
    struct srnx_obs_code code[],
    struct srnx_load_slot slots[]
)
{
    int ii, c_idx, *idx, res;

    /* Allocate an index for each requested name. */
    idx = calloc((size_t)codes_len, sizeof *idx);
    if (!idx)
    {
        srnx_errorf(srnx, "allocation failed for code array of length %d", codes_len);
        return ENOMEM;
    }

    /* Translate names to indices. */
    for (ii = 0; ii < codes_len; ++ii)
    {
        c_idx = srnx_obs_name_to_idx(srnx, name, code[ii]);
        if (c_idx < 0)
        {
            free(idx);
            return c_idx;
        }
        idx[ii] = c_idx;
    }

    res = srnx_get_obs_by_index(srnx, name, codes_len, idx, slots);
    free(idx);
    return res;
}

/* Doc comment in srnx.h. */
int srnx_open_obs_by_name(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    struct srnx_obs_code code,
    struct srnx_obs_reader **p_rdr
)
{
    int c_idx;

    /* Translate name to index. */
    c_idx = srnx_obs_name_to_idx(srnx, name, code);
    if (c_idx < 0)
    {
        return c_idx;
    }

    return srnx_open_obs_by_index(srnx, name, c_idx, p_rdr);
}

/* Doc comment in srnx.h. */
int srnx_get_obs_by_index(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int idx_len,
    int idx[],
    struct srnx_load_slot slots[]
)
{
    struct srnx_obs_reader *p_socd;
    int64_t *obs;
    int ii, jj, res;

    p_socd = NULL;
    if (idx_len > 1)
        srnx_prepare_columns(srnx, name, idx_len, idx);
    for (ii = 0; ii < idx_len; ++ii)
    {
        /* Open the ii'th observation. */
        res = srnx_open_obs_by_index(srnx, name, idx[ii], &p_socd);
        if (res)
            goto fail;

        /* Read the SSIs and LLIs. */
        res = srnx_read_obs_ssi_lli(p_socd, &slots[ii].n_values,
            &slots[ii].lli, &slots[ii].ssi);
        if (res)
            goto fail;

        /* Reallocate memory for the observations. */
        obs = realloc(slots[ii].obs, slots[ii].n_values * (size_t)8);
        if (!obs)
        {
            srnx_errorf(srnx, "allocation failed for obs array of length %d", slots[ii].n_values);
            res = ENOMEM;
            goto fail;
        }
        slots[ii].obs = obs;

        /* Read observation values into slots[ii].obs. */
        if (p_socd->column)
        {
            memcpy(slots[ii].obs, p_socd->column,
                sizeof(int64_t) * slots[ii].n_values);
        }
        else
        {
            res = read_socd_values(p_socd, slots[ii].obs, slots[ii].n_values);
            if (res)
                goto fail;
        }
    }

    /* Deallocate the reader. */
    srnx_free_obs_reader(p_socd);

    return 0;

fail:
    /* Clean up any slots already populated in this call, including the
     * one being processed when the error occurred. */
    srnx_free_obs_reader(p_socd);
    for (jj = 0; jj <= ii && jj < idx_len; ++jj)
    {
        free(slots[jj].obs);
        free(slots[jj].lli);
        free(slots[jj].ssi);
        slots[jj].obs = NULL;
        slots[jj].lli = NULL;
        slots[jj].ssi = NULL;
        slots[jj].n_values = 0;
    }
    return res;
}

/* Doc comment in rnx_priv.h. */
int srnx_get_presence_runs(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int n_signals,
    struct rinex_range **p_runs,
    int *p_n_runs,
    int *p_alloc,
    int *p_obs_count
)
{
    int64_t sate_offset;
    uint64_t payload_len, n_runs;
    const char *rptr, *payload_end;
    int ii, epoch, obs_count, res;

    /* Find the SATE chunk. */
    sate_offset = srnx_find_sate(srnx, name);
    if (sate_offset < 0)
        return sate_offset;
    res = srnx_count_epochs(srnx);
    if (res)
        return res;

    /* Read SATE payload. */
    if (srnx_chunk_length(srnx, (uint64_t)sate_offset, &rptr, &payload_len))
        return SRNX_CORRUPT;
    payload_end = rptr + payload_len;

    /* Skip satellite name (4 bytes). */
    rptr += 4;

    /* Skip SLEB128 signal offsets. */
    for (ii = 0; ii < n_signals && rptr < payload_end; ++ii)
        sleb128(&rptr);

    if (ii < n_signals || epoc_uleb128(&rptr, payload_end, &n_runs))
    {
        srnx_errorf(srnx, "corrupt SATE chunk: no epoch presence data");
        return SRNX_CORRUPT;
    }

    /* Parse epoch presence RLE. */
    ++n_runs;
    if (n_runs == 0 || n_runs > (uint64_t)(payload_end - rptr) / 2)
    {
        srnx_errorf(srnx, "too many runs of epoch presence");
        return SRNX_CORRUPT;
    }

    /* Allocate *p_runs with enough capacity. */
    *p_alloc = (n_runs > 4) ? (int)n_runs : 4;
    *p_runs = calloc(*p_alloc, sizeof **p_runs);
    if (!*p_runs)
    {
        srnx_errorf(srnx, "allocation failed for epoch array of length %d", *p_alloc);
        return ENOMEM;
    }
    *p_n_runs = 0;

    epoch = 0;
    obs_count = 0;
    for (ii = 0; ii < (int)n_runs; ++ii)
    {
        uint64_t absent_val, present_val;
        if (epoc_uleb128(&rptr, payload_end, &absent_val)
            || epoc_uleb128(&rptr, payload_end, &present_val))
        {
            srnx_errorf(srnx, "corrupt SATE chunk: too few runs of epochs");
            return SRNX_CORRUPT;
        }
        if (absent_val >= (uint64_t)(srnx->n_epochs - epoch)
            || present_val >= (uint64_t)(srnx->n_epochs - epoch) - absent_val)
        {
            srnx_errorf(srnx, "epoch presence for %.3s goes past the last of %"
                PRIi64" epochs", name.name, srnx->n_epochs);
            return SRNX_CORRUPT;
        }
        int present = (int)present_val + 1;

        epoch += (int)absent_val;

        /* Grow *p_runs if needed. */
        if (*p_n_runs >= *p_alloc)
        {
            struct rinex_range *new_runs;
            *p_alloc *= 2;
            new_runs = realloc(*p_runs, *p_alloc * sizeof **p_runs);
            if (!new_runs)
            {
                srnx_errorf(srnx, "allocation failed for epoch array of length %d", *p_alloc);
                return ENOMEM;
            }
            *p_runs = new_runs;
        }

        (*p_runs)[*p_n_runs].start = epoch;
        (*p_runs)[*p_n_runs].end = epoch + present;
        ++*p_n_runs;
        obs_count += present;
        epoch += present;
    }

    *p_obs_count = obs_count;
    return 0;
}

/** Parses epoch presence from a SATE chunk into \a sv->when[].
 *
 * \param[in] srnx SRNX reader.
 * \param[in] name Satellite name to find.
 * \param[in] n_signals Number of signal offsets to skip in the SATE payload.
 * \param[out] sv Satellite data to populate (when[], when_used, obs_used).
 * \returns Zero on success, non-zero on error.
 */
static int srnx_load_epoch_presence(
    struct srnx_reader *srnx,
    struct srnx_satellite_name name,
    int n_signals,
    struct rinex_satellite_data *sv
)
{
    return srnx_get_presence_runs(srnx, name, n_signals,
        &sv->when, &sv->when_used, &sv->when_alloc, &sv->obs_used);
}

/* Doc comment in rnx_priv.h. */
void srnx_fill_n_obs(struct srnx_reader *srnx, unsigned char n_obs[32])
{
    int ii, s_idx;

    for (ii = 0; ii < 32; ++ii)
    {
        s_idx = srnx->sys_idx[ii];
        n_obs[ii] = s_idx ? (unsigned char)srnx->sys_info[s_idx].codes_len : 0;
    }
}

/** Loads \a filename one epoch at a time.  This is slower than loading
 * its columns, but puts any flag-1 records in EVTF among the other
 * epochs. */
static int srnx_load_by_epoch(const char *filename, struct rinex_data *out)
{
    struct rinex_stream *stream;
    const char *err;
    char msg[sizeof out->error];

    stream = rinex_mmap_stream(filename);
    if (!stream)
    {
        snprintf(out->error, sizeof out->error, "unable to open file");
        return errno ? errno : EIO;
    }
    err = rinex_load(stream, out);
    if (err)
    {
        snprintf(msg, sizeof msg, "%s", err);
        memcpy(out->error, msg, sizeof msg);
    }
    stream->destroy(stream);
    return err ? SRNX_CORRUPT : 0;
}

/* How many of a satellite's columns load_columns() prepares at once. */
#define LOAD_BATCH 8

/** Implements srnx_load(), or srnx_load_as_stored() if \a as_stored. */
static int load_columns(const char *filename, struct rinex_data *out,
    int as_stored)
{
    struct srnx_reader *srnx = NULL;
    struct srnx_satellite_name *sat_names = NULL;
    struct rinex_epoch *epochs = NULL;
    uint64_t n_sat_names = 0, kk, epoch_index;
    size_t n_epochs = 0;
    const char *rhdr, *errmsg, *event_text;
    size_t rhdr_len, event_len;
    char *buf;
    int res, ii;

    /* Initialize output. */
    memset(out, 0, sizeof *out);

    /* Open the SRNX file. */
    res = srnx_open(&srnx, filename, 0);
    if (res)
    {
        const char *err = srnx ? srnx_error(srnx) : NULL;
        if (err)
            snprintf(out->error, sizeof out->error, "%s", err);
        else
            snprintf(out->error, sizeof out->error, "srnx_open failed: %d", res);
        srnx_close(srnx);
        return res;
    }

    /* Get the RINEX header. */
    res = srnx_get_header(srnx, &rhdr, &rhdr_len);
    if (res)
    {
        goto out;
    }

    /* Copy header to out->file_header. */
    buf = malloc(rhdr_len + 1);
    if (!buf)
    {
        srnx_errorf(srnx, "allocation failed for file header");
        res = ENOMEM;
        goto out;
    }
    memcpy(buf, rhdr, rhdr_len);
    buf[rhdr_len] = '\0';
    out->file_header = buf;
    out->file_header_len = rhdr_len;

    /* Determine RINEX version. */
    out->rinex_version = strtol(out->file_header, &buf, 10);
    if (out->rinex_version < 2 || out->rinex_version > 4 || *buf != '.')
    {
        srnx_errorf(srnx, "unrecognized RINEX version %.11s", out->file_header);
        res = SRNX_BAD_MAJOR;
        goto out;
    }

    /* Initialize constellation metadata from the header. */
    errmsg = rnx_data_init_cons(out);
    if (errmsg)
    {
        strncpy(srnx->errmsg, errmsg, sizeof srnx->errmsg - 1);
        res = SRNX_CORRUPT;
        goto out;
    }

    /* Load all epochs. */
    res = srnx_get_epochs(srnx, &epochs, &n_epochs);
    if (res)
    {
        goto out;
    }
    out->epoch = epochs;
    out->epoch_used = n_epochs;
    out->epoch_alloc = n_epochs;
    epochs = NULL; /* ownership transferred */

    /* Load special events from EVTF chunks. */
    event_text = NULL;
    while ((res = srnx_next_special_event(srnx, &event_text,
            &event_len, &epoch_index)) == 0)
    {
        struct rinex_event *ev;
        char *text;

        /* Before SRNX 2.0, flag-1 epochs were kept apart in EVTF. */
        if (!as_stored
            && rnx_event_is_restart(event_text, event_len, out->rinex_version))
        {
            srnx_close(srnx);
            free_rinex_data(out);
            return srnx_load_by_epoch(filename, out);
        }

        if (out->event_used >= out->event_alloc)
        {
            struct rinex_event *new_ev;
            out->event_alloc = out->event_alloc ? out->event_alloc * 2 : 8;
            new_ev = realloc(out->event, out->event_alloc * sizeof *out->event);
            if (!new_ev)
            {
                srnx_errorf(srnx, "allocation failed for event array of length %d", out->event_alloc);
                res = ENOMEM;
                goto out;
            }
            out->event = new_ev;
        }

        text = malloc(event_len);
        if (!text)
        {
            srnx_errorf(srnx, "allocation failed for event text of length %zu", event_len);
            res = ENOMEM;
            goto out;
        }
        memcpy(text, event_text, event_len);

        ev = &out->event[out->event_used++];
        ev->epoch_index = (int)epoch_index;
        ev->text_len = (int)event_len;
        ev->text = text;
    }
    if (res != SRNX_NO_CHUNK)
    {
        goto out;
    }

    /* Load satellite list. */
    res = srnx_get_satellites(srnx, &sat_names, &n_sat_names);
    if (res)
    {
        goto out;
    }

    /* Process each satellite. */
    for (ii = 0; ii < (int)n_sat_names; ++ii)
    {
        struct srnx_satellite_name name = sat_names[ii];
        struct rinex_system_data *p_sys;
        struct rinex_satellite_data *p_sv;
        char sys_id = name.name[0];
        int svn = (name.name[1] - '0') * 10 + (name.name[2] - '0') - 1;
        int n_obs, jj, sys_idx;

        if (sys_id == ' ')
            sys_id = 'G';
        p_sys = &out->sys[sys_id & 31];
        n_obs = p_sys->n_obs;
        if (n_obs <= 0 || svn < 0)
            continue; /* unknown system or SV ID, skip */

        /* Ensure there is room for this satellite. */
        if (svn + p_sys->sv.start >= p_sys->sv.end)
        {
            errmsg = rnx_load_grow_system(out, sys_id, svn);
            if (errmsg)
            {
                strncpy(srnx->errmsg, errmsg, sizeof srnx->errmsg - 1);
                res = ENOMEM;
                goto out;
            }
            p_sys = &out->sys[sys_id & 31];
        }

        /* Allocate the satellite data structure. */
        p_sv = malloc(sizeof *p_sv + (n_obs - 1) * sizeof p_sv->start[0]);
        if (!p_sv)
        {
            srnx_errorf(srnx, "allocation failed for satellite with %d observations", n_obs);
            res = ENOMEM;
            goto out;
        }
        memcpy(p_sv->id, name.name, 4);
        p_sv->obs_used = 0;
        p_sv->obs_alloc = 0;
        p_sv->when = NULL;
        p_sv->when_used = 0;
        p_sv->when_alloc = 0;
        for (jj = 0; jj < n_obs; ++jj)
            p_sv->start[jj] = -1;
        out->sv[p_sys->sv.start + svn] = p_sv;

        /* Parse epoch presence from the SATE chunk. */
        sys_idx = srnx->sys_idx[sys_id & 31];
        res = srnx_load_epoch_presence(srnx, name,
            sys_idx ? srnx->sys_info[sys_idx].codes_len : 0, p_sv);
        if (res)
            goto out;

        if (p_sv->obs_used == 0)
            continue;

        /* Load observations for all signals, one at a time so that each
         * is decoded once and signals the satellite lacks are skipped.
         * Missing signals (SRNX_UNKNOWN_CODE) leave their slots zeroed;
         * srnx_get_obs_by_index() frees its own slot on failure.  Other
         * errors are fatal.
         */
        {
            int *idx;
            struct srnx_load_slot *slots;

            idx = calloc((size_t)n_obs, sizeof *idx);
            slots = calloc((size_t)n_obs, sizeof *slots);
            if (!idx || !slots)
            {
                free(idx);
                free(slots);
                srnx_errorf(srnx, "allocation failed for signal load state of length %d", n_obs);
                res = ENOMEM;
                goto out;
            }

            for (jj = 0; jj < n_obs; ++jj)
                idx[jj] = jj;
            for (jj = 0; jj < n_obs; ++jj)
            {
                if (jj % LOAD_BATCH == 0)
                    srnx_prepare_columns(srnx, name,
                        n_obs - jj < LOAD_BATCH ? n_obs - jj : LOAD_BATCH,
                        &idx[jj]);
                res = srnx_get_obs_by_index(srnx, name, 1, &idx[jj], &slots[jj]);
                if (res && res != SRNX_UNKNOWN_CODE)
                {
                    while (--jj >= 0)
                    {
                        free(slots[jj].obs);
                        free(slots[jj].lli);
                        free(slots[jj].ssi);
                    }
                    free(idx);
                    free(slots);
                    goto out;
                }
            }

            /* Copy observations into the rinex_data allocator. */
            p_sv->obs_alloc = p_sv->obs_used;
            for (jj = 0; jj < n_obs; ++jj)
            {
                int pos, kk;

                if (!slots[jj].obs || slots[jj].n_values <= 0)
                {
                    free(slots[jj].obs);
                    free(slots[jj].lli);
                    free(slots[jj].ssi);
                    continue;
                }

                pos = rnx_load_realloc_obs(out, -1, 0, p_sv->obs_alloc);
                if (pos < 0)
                {
                    for (; jj < n_obs; ++jj)
                    {
                        free(slots[jj].obs);
                        free(slots[jj].lli);
                        free(slots[jj].ssi);
                    }
                    free(idx);
                    free(slots);
                    srnx_errorf(srnx, "allocation failed for observation block");
                    res = ENOMEM;
                    goto out;
                }
                p_sv->start[jj] = pos;

                /* Missing observations can still have indicators. */
                for (kk = 0; kk < slots[jj].n_values && kk < p_sv->obs_used; ++kk)
                {
                    out->obs[pos + kk] = slots[jj].obs[kk];
                    out->lli[pos + kk] = slots[jj].lli[kk];
                    out->ssi[pos + kk] = slots[jj].ssi[kk];
                }
                /* Fill any remaining slots with missing markers. */
                for (; kk < p_sv->obs_used; ++kk)
                {
                    out->obs[pos + kk] = INT64_MIN;
                    out->lli[pos + kk] = ' ';
                    out->ssi[pos + kk] = ' ';
                }

                free(slots[jj].obs);
                free(slots[jj].lli);
                free(slots[jj].ssi);
            }

            free(idx);
            free(slots);
        }
    }
    res = 0;

out:
    free(sat_names);
    free(epochs);
    if (srnx)
    {
        if (res && !srnx->errmsg[0])
            srnx_errorf(srnx, "SRNX error %d", res);
        strncpy(out->error, srnx->errmsg, sizeof out->error);
        srnx_close(srnx);
    }
    return res;
}

/* Doc comment in srnx.h. */
int srnx_load(const char *filename, struct rinex_data *out)
{
    return load_columns(filename, out, 0);
}

/* Doc comment in srnx.h. */
int srnx_load_as_stored(const char *filename, struct rinex_data *out)
{
    return load_columns(filename, out, 1);
}
