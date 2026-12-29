/** srnx_scan.c - Summarize the contents of an SRNX file.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/srnx_nav.h"
#include "rinex/digest.h"
#include "rinex/rnx_priv.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(O_CLOEXEC)
# define O_CLOEXEC 0
#endif

/** Reads a ULEB128 value that must end before \a end into \a *value.
 * Returns zero on success, or -1 if it does not end there or does not fit
 * in 64 bits. */
static int next_uleb128(const char **p, const char *end, uint64_t *value)
{
    uint64_t result = 0;
    int shift;

    for (shift = 0; shift < 64 && *p < end; shift += 7)
    {
        unsigned char byte = (unsigned char)*(*p)++;
        if (shift == 63 && byte > 1)
            return -1;
        result |= (uint64_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80))
        {
            *value = result;
            return 0;
        }
    }
    return -1;
}

/** Skips \a count ULEB128 or SLEB128 values that must end before \a end.
 * Returns zero on success, or -1 as for next_uleb128(). */
static int skip_leb128(const char **p, const char *end, uint64_t count)
{
    uint64_t value;

    for (; count > 0; --count)
    {
        if (next_uleb128(p, end, &value))
            return -1;
    }
    return 0;
}

/** Skips \a count bytes.  Returns zero, or -1 if \a end comes first. */
static int skip_bytes(const char **p, const char *end, uint64_t count)
{
    if (count > (uint64_t)(end - *p))
        return -1;
    *p += count;
    return 0;
}

/** Skips a ULEB128 length and that many bytes.  Returns zero, or -1 if
 * they do not end by \a end. */
static int skip_sized(const char **p, const char *end)
{
    uint64_t length;

    return next_uleb128(p, end, &length) || skip_bytes(p, end, length)
        ? -1 : 0;
}

/** Reads the header of the chunk at \a chunk, checking that all of the
 * chunk, with a digest of \a digest_length bytes, ends by \a end.
 * \returns The chunk's payload, whose length is written to \a *p_len, or
 *   NULL (having reported it) if the chunk does not fit.
 */
static const char *read_chunk_header(const char *data, const char *chunk,
    const char *end, int digest_length, uint64_t *p_len)
{
    const char *rptr = chunk + 4;

    if (next_uleb128(&rptr, end, p_len))
    {
        printf("  WARNING: chunk at offset %td (%.4s) has a bad length\n",
            chunk - data, chunk);
        return NULL;
    }
    if (end - rptr < digest_length
        || *p_len > (uint64_t)(end - rptr - digest_length))
    {
        printf("  WARNING: chunk at offset %td (%.4s) would extend past"
            " end of file\n", chunk - data, chunk);
        return NULL;
    }
    return rptr;
}

/** Prints the epoch count and first span of the EPOC payload from
 * \a payload to \a end, or of an EPO2 payload (with times in picoseconds
 * rather than 1e-7 s) if \a epo2.
 * \returns Zero, or -1 (having reported it) if the payload is too short.
 */
static int print_first_span(const char *payload, const char *end, int epo2,
    uint64_t *p_total_epochs)
{
    const char *rptr = payload;
    uint64_t ticks = epo2 ? 1000000000000ULL : 10000000ULL;
    uint64_t total_epochs, zigzag, count_minus_1, date, time_of_day;
    double interval;

    if (next_uleb128(&rptr, end, &total_epochs))
        goto invalid;
    *p_total_epochs = total_epochs;
    if (!total_epochs)
    {
        printf("  Epochs: 0\n");
        return 0;
    }
    if (next_uleb128(&rptr, end, &zigzag)
        || next_uleb128(&rptr, end, &count_minus_1)
        || next_uleb128(&rptr, end, &date)
        || next_uleb128(&rptr, end, &time_of_day))
        goto invalid;

    /* Negative interval = seconds; positive = in ticks. */
    interval = (zigzag & 1) ? (double)(zigzag >> 1) + 1
        : (double)(zigzag >> 1) / (double)ticks;

    int yyyy;
    if (date < 1000000)
    {
        int yy = (int)(date / 10000);
        yyyy = (yy >= 80) ? 1900 + yy : 2000 + yy;
    }
    else
    {
        yyyy = (int)(date / 10000);
    }

    int mm = (int)((date % 10000) / 100);
    int dd = (int)(date % 100);

    int hh = (int)(time_of_day / (10000 * ticks));
    int mi = (int)((time_of_day % (10000 * ticks)) / (100 * ticks));
    uint64_t sec = time_of_day % (100 * ticks);
    int ss = (int)(sec / ticks);
    uint64_t frac = sec % ticks;

    printf("  Epochs: %" PRIu64
        ", Span: interval=%.*f s, count=%" PRIu64
        ", %04d-%02d-%02d %02d:%02d:%02d.%0*" PRIu64 "\n",
        total_epochs, epo2 ? 12 : 7,
        interval, count_minus_1 + 1,
        yyyy, mm, dd, hh, mi, ss, epo2 ? 12 : 7, frac);
    return 0;

invalid:
    printf("  Invalid epochs: truncated or overlong number\n");
    return -1;
}

/** Prints how many epochs have flag 1 in the EPO2 payload from \a payload to
 * \a end, using the library's decoder, which checks the whole payload. */
static void print_restarts(const char *payload, const char *end)
{
    struct srnx_reader *srnx = NULL;
    struct rinex_epoch *epochs = NULL;
    size_t n_epochs = 0, ii, count = 0;

    if (!srnx_reset(&srnx))
        return;
    if (srnx_decode_epochs(srnx, payload, end, 1, &epochs, &n_epochs))
    {
        printf("  Invalid epochs: %s\n", srnx_error(srnx));
        n_epochs = 0;
    }
    for (ii = 0; ii < n_epochs; ++ii)
        count += epochs[ii].flag == '1';
    if (count)
        printf("  Restarts (flag 1): %zu\n", count);
    free(epochs);
    srnx_close(srnx);
}

typedef struct {
    uint64_t scale_value;
    uint64_t count;
} scale_entry;

/* Counts for SOC2 or SOC3 chunks. */
typedef struct {
    uint64_t    count;
    uint64_t    kind_count[5];      /* by predictor kind */
    uint64_t    ssi_ref_count;
    uint64_t    scale_count;        /* chunks with a scale */
    uint64_t    filter_count;       /* chunks with a filter */
    uint64_t    order_count[5][8];  /* [predictor kind][delta order] */
} soc_stats_t;

typedef struct {
    int         epoc_count;
    int         epo2_count;
    int         sdir_count;
    int         evtf_count;
    int         rclk_count;
    int         sate_count;
    uint64_t    socd_count;
    soc_stats_t soc2, soc3;
    uint64_t    total_epochs;
    scale_entry scales[256];
    int         n_scales;
    uint64_t    delta_order_count[8];
    uint64_t    block_header_count[256];
    /* sleb_run_hist[n] = count of 0xFF blocks with run length n (1..128, >128). */
    uint64_t    sleb_run_hist[130]; /* index 0 unused; index 129 = ">128" */
} file_stats_t;

/** Summarizes a NAVM chunk. */
static void print_nav(int64_t offset, const char *payload, uint64_t len)
{
    struct srnx_nav nav;
    const char *err;
    size_t ii, streams = 0, failed = 0, flagged = 0;

    err = srnx_nav_decode(&nav, payload, len);
    if (err)
    {
        printf("NAVM: %" PRId64 " offset, %" PRIu64 " bytes: %s\n",
            offset, len, err);
        return;
    }
    for (ii = 0; ii < nav.n_msgs; ++ii)
    {
        const struct srnx_nav_msg *msg = &nav.msg[ii];
        streams += !ii || strcmp(msg->sv, msg[-1].sv)
            || strcmp(msg->sig, msg[-1].sig);
        failed += !msg->check_ok;
        flagged += !msg->rx_ok;
    }
    printf("NAVM: %" PRId64 " offset, %" PRIu64 " bytes, format %d,"
        " %zu messages in %zu streams, %zu failed their check",
        offset, len, (int)nav.format, nav.n_msgs, streams, failed);
    if (!(nav.qualifiers & SRNX_NAV_FLAGS_UNKNOWN))
        printf(", %zu flagged by receiver", flagged);
    printf("\n");
    srnx_nav_free(&nav);
}

/** Counts the modes and schema of a SOC2 chunk, or a SOC3 chunk if \a soc3,
 * with the payload \a rptr to \a end, but does not walk its blocks.
 * \returns Zero, or -1 (having counted nothing) if the payload is invalid.
 */
static int scan_soc(const char *rptr, const char *end, int soc3,
    soc_stats_t *stats)
{
    uint64_t mode, kind, packed_len, schema;

    if (skip_bytes(&rptr, end, 8)           /* observation name */
        || skip_leb128(&rptr, end, 1)       /* count-minus-1 */
        || skip_sized(&rptr, end)           /* LLIs */
        || next_uleb128(&rptr, end, &mode))
        return -1;
    kind = mode & (soc3 ? 7 : 3);
    if (kind > (soc3 ? SRNX_PRED_RATE_CLOCK : SRNX_PRED_RATE))
    {
        printf("  WARNING: unknown predictor kind %" PRIu64 "\n", kind);
        return -1;
    }

    /* Skip the SSIs and predictor fields to the delta order. */
    if (skip_sized(&rptr, end))
        return -1;
    if (kind != SRNX_PRED_NONE && kind != SRNX_PRED_CLOCK)
    {
        /* Reference, num and den, and maybe stencil and max_span. */
        if (skip_leb128(&rptr, end, kind != SRNX_PRED_VALUE ? 5 : 3))
            return -1;
    }
    if (kind >= SRNX_PRED_CLOCK)
    {
        /* Clock column, num and den. */
        if (skip_leb128(&rptr, end, 3))
            return -1;
    }
    if (!soc3)
    {
        if (next_uleb128(&rptr, end, &packed_len)
            || packed_len > (uint64_t)(end - rptr))
            return -1;
        end = rptr + packed_len;
    }
    if (next_uleb128(&rptr, end, &schema))
        return -1;

    if (mode >> (soc3 ? 3 : 2))
        stats->ssi_ref_count++;
    stats->kind_count[kind]++;
    stats->order_count[kind][schema & 7]++;
    if (schema & 8)
        stats->scale_count++;
    if (soc3 && (schema & SOC3_SCHEMA_FILTER))
        stats->filter_count++;
    return 0;
}

/** Counts the satellites in a SDIR chunk with the payload \a rptr to
 * \a end into \a *n_sat.  Returns zero, or -1 if the payload is invalid. */
static int scan_sdir(const char *rptr, const char *end, int *n_sat)
{
    *n_sat = 0;
    if (skip_leb128(&rptr, end, 2))         /* EPOC and EVTF offsets */
        return -1;
    for (; rptr < end; ++*n_sat)
    {
        /* Each entry is a three-character name and a ULEB128 offset. */
        if (skip_bytes(&rptr, end, 3) || skip_leb128(&rptr, end, 1))
            return -1;
    }
    return 0;
}

/** Counts the schema, scale and blocks of a SOCD chunk with the payload
 * \a rptr to \a end.  Returns zero, or -1 if the payload is invalid. */
static int scan_socd(const char *rptr, const char *end, file_stats_t *stats)
{
    uint64_t packed_len, schema, scale_value = 1000, run_count;
    int ii;

    if (skip_bytes(&rptr, end, 8)           /* observation name */
        || skip_leb128(&rptr, end, 1)       /* count-minus-1 */
        || skip_sized(&rptr, end)           /* LLIs */
        || skip_sized(&rptr, end)           /* SSIs */
        || next_uleb128(&rptr, end, &packed_len)
        || packed_len > (uint64_t)(end - rptr))
        return -1;
    end = rptr + packed_len;
    if (next_uleb128(&rptr, end, &schema)
        || ((schema & 8) && next_uleb128(&rptr, end, &scale_value))
        || skip_leb128(&rptr, end, schema & 7)) /* initial state */
        return -1;

    stats->delta_order_count[schema & 7]++;
    for (ii = 0; ii < stats->n_scales; ++ii)
    {
        if (stats->scales[ii].scale_value == scale_value)
            break;
    }
    if (ii < stats->n_scales)
        stats->scales[ii].count++;
    else if (ii < 256)
    {
        stats->scales[ii].scale_value = scale_value;
        stats->scales[ii].count = 1;
        stats->n_scales++;
    }

    while (rptr < end)
    {
        uint8_t header = *(const uint8_t *)rptr++;
        int res = 0;

        stats->block_header_count[header]++;
        if (header >> 5 < RNX_N_BLOCK_SIZES)
        {
            /* Bit matrix: (k+1) rows × (m/8) bytes each.
             * bits per value = (header & 0x1F) + 1
             * m ∈ rnx_block_sizes[] per high-3-bit index */
            res = skip_bytes(&rptr, end, (uint64_t)((header & 0x1F) + 1)
                * (uint64_t)(rnx_block_sizes[header >> 5] / 8));
        }
        else if (header == 0xFD || header == 0xFE)
        {
            /* Absent or zero run: ULEB128 count-minus-1. */
            res = skip_leb128(&rptr, end, 1);
        }
        else if (header == 0xFF)
        {
            /* SLEB128 run: ULEB128 count-minus-1, then values, which take
             * at least a byte each. */
            if (next_uleb128(&rptr, end, &run_count)
                || run_count >= (uint64_t)(end - rptr))
                return -1;
            stats->sleb_run_hist[run_count < 128 ? run_count + 1 : 129]++;
            res = skip_leb128(&rptr, end, run_count + 1);
        }
        /* 0xE0–0xFC: reserved, no payload to skip. */
        if (res)
            return -1;
    }
    return 0;
}

static void scan_file(const char *filename, file_stats_t *stats)
{
    int fd = open(filename, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        fprintf(stderr, "Cannot open %s: %s\n", filename, strerror(errno));
        return;
    }

    struct stat st;
    fstat(fd, &st);
    size_t file_size = st.st_size;

    void *addr = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (addr == MAP_FAILED)
    {
        fprintf(stderr, "mmap failed: %s\n", strerror(errno));
        return;
    }

    const char *data = addr;
    const char *rptr;
    uint64_t payload_len;
    int chunk_digest_length = 0;

    /* --- Parse SRNX header chunk --- */
    if (file_size < 5 || memcmp(data, "SRNX", 4) != 0)
    {
        fprintf(stderr, "Not an SRNX file\n");
        munmap(addr, file_size);
        return;
    }
    /* The digest's length is not known yet. */
    const char *srnx_payload = read_chunk_header(data, data,
        data + file_size, 0, &payload_len);
    const char *srnx_end = srnx_payload ? srnx_payload + payload_len : NULL;
    uint64_t major_ver, minor_ver, chunk_digest_id, file_digest_id;
    uint64_t sdir_offset_uleb;
    rptr = srnx_payload;
    if (!srnx_payload
        || next_uleb128(&rptr, srnx_end, &major_ver)
        || next_uleb128(&rptr, srnx_end, &minor_ver)
        || next_uleb128(&rptr, srnx_end, &chunk_digest_id)
        || next_uleb128(&rptr, srnx_end, &file_digest_id)
        || next_uleb128(&rptr, srnx_end, &sdir_offset_uleb))
    {
        fprintf(stderr, "Invalid SRNX header\n");
        munmap(addr, file_size);
        return;
    }

    int chunk_dig_raw = chunk_digest_id > INT_MAX ? -1
        : rnx_digest_length((int)chunk_digest_id);
    int file_dig_raw = file_digest_id > INT_MAX ? -1
        : rnx_digest_length((int)file_digest_id);
    if (chunk_dig_raw < 0 || file_dig_raw < 0)
    {
        fprintf(stderr, "Unsupported digest id in SRNX header "
            "(chunk=%" PRIu64 ", file=%" PRIu64 ")\n", chunk_digest_id, file_digest_id);
        munmap(addr, file_size);
        return;
    }
    chunk_digest_length = chunk_dig_raw;

    /* The file-level digest, if any, sits at the tail of the file and is
     * not a chunk.  Use a separate walk limit that excludes it so we
     * don't misinterpret its bytes as a chunk header. */
    if ((size_t)file_dig_raw > file_size)
    {
        fprintf(stderr, "File smaller than declared file digest\n");
        munmap(addr, file_size);
        return;
    }
    size_t walk_limit = file_size - (size_t)file_dig_raw;

    int64_t sdir_offset = sdir_offset_uleb ? (int64_t)sdir_offset_uleb : -1;

    printf("SRNX: version %" PRIu64 ".%" PRIu64
        ", chunk digest=%" PRIu64 ", file digest=%" PRIu64 ", SDIR offset=%" PRId64 "\n",
        major_ver, minor_ver,
        chunk_digest_id, file_digest_id, sdir_offset);

    /* Advance past SRNX payload + digest to reach RHDR. */
    const char *walk_end = data + walk_limit;
    const char *chunk = srnx_end + chunk_digest_length;

    /* --- Parse RHDR chunk --- */
    if (walk_end - chunk >= 4
        && memcmp(chunk, "RHDR", 4) == 0)
    {
        uint64_t rhdr_payload_len;
        rptr = read_chunk_header(data, chunk, walk_end, chunk_digest_length,
            &rhdr_payload_len);
        if (rptr)
        {
            printf("RHDR: %" PRIu64 " bytes\n", rhdr_payload_len);
            chunk = rptr + rhdr_payload_len + chunk_digest_length;
        }
        else
            chunk = walk_end;
    }
    else
    {
        printf("WARNING: expected RHDR as second chunk\n");
    }

    /* --- Iterate remaining chunks --- */

    const char *next_chunk;
    for (; walk_end - chunk >= 4; chunk = next_chunk)
    {
        const char *fourcc = chunk;
        int64_t offset = chunk - data;
        const char *end;
        uint64_t plen, last;
        int n_sat, res = 0;

        rptr = read_chunk_header(data, chunk, walk_end, chunk_digest_length,
            &plen);
        if (!rptr)
            break;
        end = rptr + plen;
        next_chunk = end + chunk_digest_length;

        /* What is the FOURCC? */
        if (memcmp(fourcc, "EPOC", 4) == 0 || memcmp(fourcc, "EPO2", 4) == 0)
        {
            int epo2 = fourcc[3] == '2';
            if (epo2)
                stats->epo2_count++;
            else
                stats->epoc_count++;
            if (!print_first_span(rptr, end, epo2, &stats->total_epochs)
                && epo2)
                print_restarts(rptr, end);
        }
        else if (memcmp(fourcc, "SDIR", 4) == 0)
        {
            stats->sdir_count++;
            res = scan_sdir(rptr, end, &n_sat);
            if (!res)
                printf("SDIR: %" PRId64 " offset, %d satellites\n",
                    offset, n_sat);
        }
        else if (memcmp(fourcc, "ADIR", 4) == 0)
            printf("%.4s: %" PRId64 " offset, %" PRIu64 " bytes\n",
                fourcc, offset, plen);
        else if (memcmp(fourcc, "NAVM", 4) == 0)
            print_nav(offset, rptr, plen);
        else if (memcmp(fourcc, "EVTF", 4) == 0)
            stats->evtf_count++;
        else if (memcmp(fourcc, "SATE", 4) == 0)
            stats->sate_count++;
        else if (memcmp(fourcc, "SOCD", 4) == 0)
        {
            stats->socd_count++;
            res = scan_socd(rptr, end, stats);
        }
        else if (memcmp(fourcc, "SOC2", 4) == 0)
        {
            stats->soc2.count++;
            res = scan_soc(rptr, end, 0, &stats->soc2);
        }
        else if (memcmp(fourcc, "SOC3", 4) == 0)
        {
            stats->soc3.count++;
            res = scan_soc(rptr, end, 1, &stats->soc3);
        }
        else if (memcmp(fourcc, "RCLK", 4) == 0)
        {
            stats->rclk_count++;
            res = next_uleb128(&rptr, end, &last);
            if (!res)
                printf("RCLK: %" PRIu64 " receiver clock columns, %" PRIu64
                    " bytes\n", last + 1, plen);
        }
        else
        {
            printf("  WARNING: unrecognized chunk %.4s at offset %" PRId64
                " (%" PRIu64 " bytes)\n", fourcc, offset, plen);
        }
        if (res)
            printf("  WARNING: %.4s chunk at offset %" PRId64
                " has an invalid payload\n", fourcc, offset);
    }

    munmap(addr, file_size);
}

static void soc_merge(soc_stats_t *agg, const soc_stats_t *stats)
{
    agg->count         += stats->count;
    agg->ssi_ref_count += stats->ssi_ref_count;
    agg->scale_count   += stats->scale_count;
    agg->filter_count  += stats->filter_count;
    for (int k = 0; k < 5; k++)
    {
        agg->kind_count[k] += stats->kind_count[k];
        for (int i = 0; i < 8; i++)
            agg->order_count[k][i] += stats->order_count[k][i];
    }
}

static void agg_merge(file_stats_t *agg, const file_stats_t *stats)
{
    agg->epoc_count   += stats->epoc_count;
    agg->epo2_count   += stats->epo2_count;
    agg->sdir_count   += stats->sdir_count;
    agg->evtf_count   += stats->evtf_count;
    agg->rclk_count   += stats->rclk_count;
    agg->sate_count   += stats->sate_count;
    agg->socd_count   += stats->socd_count;
    soc_merge(&agg->soc2, &stats->soc2);
    soc_merge(&agg->soc3, &stats->soc3);
    agg->total_epochs += stats->total_epochs;

    for (int i = 0; i < stats->n_scales; i++)
    {
        uint64_t sv = stats->scales[i].scale_value;
        uint64_t c  = stats->scales[i].count;
        int found = 0;
        for (int j = 0; j < agg->n_scales; j++)
        {
            if (agg->scales[j].scale_value == sv)
            {
                agg->scales[j].count += c;
                found = 1;
                break;
            }
        }
        if (!found && agg->n_scales < 256)
        {
            agg->scales[agg->n_scales].scale_value = sv;
            agg->scales[agg->n_scales].count = c;
            agg->n_scales++;
        }
    }

    for (int i = 0; i < 8; i++)
        agg->delta_order_count[i] += stats->delta_order_count[i];
    for (int i = 0; i < 256; i++)
        agg->block_header_count[i] += stats->block_header_count[i];
    for (int i = 1; i <= 129; i++)
        agg->sleb_run_hist[i] += stats->sleb_run_hist[i];
}

static void print_block_header(int i, uint64_t count)
{
    if (i >> 5 < RNX_N_BLOCK_SIZES)
    {
        int m = rnx_block_sizes[i >> 5];
        int bits = (i & 0x1F) + 1;
        printf("  0x%02X (%d\xc3\x97%d-bit matrix): %" PRIu64 "\n",
            i, m, bits, count);
    }
    else if (i == 0xFD)
        printf("  0xFD (absent run): %" PRIu64 "\n", count);
    else if (i == 0xFE)
        printf("  0xFE (zero run): %" PRIu64 "\n", count);
    else if (i == 0xFF)
        printf("  0xFF (SLEB128 run): %" PRIu64 "\n", count);
    else
        printf("  0x%02X (reserved): %" PRIu64 "\n", i, count);
}

/** Prints the counts of \a fourcc chunks, which have \a n_kinds kinds of
 * predictors. */
static void print_soc(const char *fourcc, const soc_stats_t *soc, int n_kinds)
{
    static const char *const kinds[5] = {
        "none", "value", "rate", "clock", "rate and clock"
    };

    printf("  %s: %" PRIu64 "\n", fourcc, soc->count);
    if (soc->count == 0)
        return;
    printf("    predictor kinds:");
    for (int k = 0; k < n_kinds; k++)
        printf("%s %s %" PRIu64, k ? "," : "", kinds[k], soc->kind_count[k]);
    printf("\n    SSI references: %" PRIu64 "\n", soc->ssi_ref_count);
    printf("    scales: %" PRIu64 "\n", soc->scale_count);
    if (n_kinds > 3)
        printf("    filters: %" PRIu64 "\n", soc->filter_count);
    for (int k = 0; k < n_kinds; k++)
    {
        printf("    delta orders (predictor kind %d):", k);
        for (int i = 0; i < 8; i++)
            printf(" %" PRIu64, soc->order_count[k][i]);
        printf("\n");
    }
}

static void print_summary(const file_stats_t *agg)
{
    printf("Chunk totals:\n");
    printf("  EPOC: %d\n", agg->epoc_count);
    if (agg->epo2_count)
        printf("  EPO2: %d\n", agg->epo2_count);
    printf("  SDIR: %d\n", agg->sdir_count);
    printf("  EVTF: %d\n", agg->evtf_count);
    printf("  RCLK: %d\n", agg->rclk_count);
    printf("  SATE: %d\n", agg->sate_count);
    printf("  SOCD: %" PRIu64 "\n", agg->socd_count);
    print_soc("SOC2", &agg->soc2, 3);
    print_soc("SOC3", &agg->soc3, 5);

    printf("\nTotal epochs: %" PRIu64 "\n", agg->total_epochs);

    if (agg->n_scales > 0)
    {
        printf("\nScale factors (observation unit multiples):\n");
        for (int i = 0; i < agg->n_scales; i++)
        {
            uint64_t sv = agg->scales[i].scale_value;
            printf("  %.6g: %" PRIu64 " SOCDs\n",
                (double)sv / 1000.0, agg->scales[i].count);
        }
    }

    if (agg->total_epochs > 0)
    {
        printf("\nDelta orders:\n");
        for (int i = 0; i < 8; i++)
        {
            if (agg->delta_order_count[i] > 0)
            {
                printf("  order %d: %" PRIu64 " SOCDs\n",
                    i, agg->delta_order_count[i]);
            }
        }

        printf("\nBlock headers:\n");
        for (int i = 0; i < 256; i++)
        {
            if (agg->block_header_count[i] > 0)
            {
                print_block_header(i, agg->block_header_count[i]);
            }
        }

        uint64_t sleb_total = 0;
        for (int i = 1; i <= 129; i++)
            sleb_total += agg->sleb_run_hist[i];
        if (sleb_total > 0)
        {
            printf("\nSLEB128 run lengths (0xFF blocks):\n");
            uint64_t cumulative = 0;
            for (int i = 1; i <= 129; i++)
            {
                if (agg->sleb_run_hist[i] == 0)
                    continue;
                cumulative += agg->sleb_run_hist[i];
                if (i == 129)
                    printf("  len >128: %10" PRIu64 "  (%.2f%% cumulative)\n",
                        agg->sleb_run_hist[i],
                        100.0 * (double)cumulative / (double)sleb_total);
                else
                    printf("  len %3d: %10" PRIu64 "  (%.2f%% cumulative)\n",
                        i, agg->sleb_run_hist[i],
                        100.0 * (double)cumulative / (double)sleb_total);
            }
        }
    }
}

static void usage(FILE *out, const char *argv0)
{
    fprintf(out, "Usage: %s [--help] <file.srnx> ...\n", argv0);
}

int main(int argc, char *argv[])
{
    file_stats_t agg, stats;
    int files_processed = 0;

    if (argc < 2)
    {
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }
    if (!strcmp(argv[1], "--help"))
    {
        usage(stdout, argv[0]);
        return EXIT_SUCCESS;
    }

    memset(&agg, 0, sizeof agg);
    for (int i = 1; i < argc; i++)
    {
        memset(&stats, 0, sizeof stats);
        scan_file(argv[i], &stats);
        agg_merge(&agg, &stats);
        files_processed++;
    }

    printf("\n=== Aggregate Summary (%d files) ===\n\n", files_processed);
    print_summary(&agg);
    return EXIT_SUCCESS;
}
