/** rinex.h - Reader for RINEX observation files.
 * Copyright 2020 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#if !defined(RINEX_H_b56f2d84_3a1e_4708_b3c2_6655d0b571c5)
#define RINEX_H_b56f2d84_3a1e_4708_b3c2_6655d0b571c5

#include "rinex/rinex_epoch.h"

/* The design for this API is to provide a simple "pull"-based API for
 * reading data from a RINEX-like file, one epoch or event at a time,
 * with minimal data allocations and simple handling.
 */

#if defined(__cplusplus)
extern "C" {
#endif /* defined(__cplusplus) */

/** rinex_stream is a utility class that abstracts filesystem operations
 * from rinex_file_load().  It provides a buffered view into a stream
 * that can move forward in user-controlled step sizes.
 */
struct rinex_stream
{
    /** Advances #buffer by at least \a step bytes, trying to ensure
     * #size is at least \a req_size.
     *
     * \param[in,out] stream Pointer to the stream being used.
     * \param[in] req_size Number of bytes of real data requested to be
     *   in #buffer.
     * \param[in] step Number of bytes to advance in #buffer.
     * \returns Zero on success, a C errno value on failure.
     */
    int (*advance)(
        struct rinex_stream *stream,
        unsigned int req_size,
        unsigned int step
    );

    /** Cleans up \a stream and any dynamically allocated memory it uses. */
    void (*destroy)(struct rinex_stream *stream);

    /** Pointer to the current buffer in the file.
     * This must be readable for at least #size plus RINEX_EXTRA bytes.
     */
    char *buffer;

    /** Number of bytes of real data in #buffer.
     * #buffer is readable for at least RINEX_EXTRA bytes past that
     * real data.
     */
    unsigned int size;
};

/** rinex_error indicates the result of parsing a RINEX file. */
enum rinex_error
{
    /** RINEX_ERR_NOT_OBSERVATION indicates that the RINEX file is
     * not an observation-type file.
     */
    RINEX_ERR_NOT_OBSERVATION = -4,

    /** RINEX_ERR_UNKNOWN_VERSION indicates that the RINEX file is
     * not supported.  (Currently supported: 2.xx and 3.xx.)
     */
    RINEX_ERR_UNKNOWN_VERSION = -5,

    /** RINEX_ERR_BAD_FORMAT indicates a line with invalid content:
     * - First header is not "RINEX VERSION / TYPE".
     * - Version number is malformed.
     * - "END OF HEADER" followed by non-whitespace before newline.
     * - A header line shorter than 61 characters.
     * - A header line longer than 80 characters.
     * When reading observations:
     * - EPOCH/SAT or EVENT FLAG record is invalid.
     */
    RINEX_ERR_BAD_FORMAT = -2,

    /** RINEX_ERR_SYSTEM indicates a system-level failure, as indicated
     * in errno.
     */
    RINEX_ERR_SYSTEM = -1,

    /** RINEX_EOF indicates the end of file was reached. */
    RINEX_EOF = 0,

    /** RINEX_SUCCESS indicates that no error occurred. */
    RINEX_SUCCESS = 1
};

typedef enum rinex_error rinex_error_t;

/** RINEX_MIN_OBS is the minimum legal value for a RINEX observation.
 * A negative F14.3 value needs a column for its '-', so at most nine
 * integer digits fit: -999999999.999. */
#define RINEX_MIN_OBS -999999999999LL

/** RINEX_MAX_OBS is the maximum legal value for a RINEX observation.
 * As in Fortran, a positive F14.3 value has no sign column, so ten
 * integer digits fit: 9999999999.999.  (Some converters, such as teqc,
 * write carrier phases that large.) */
#define RINEX_MAX_OBS 9999999999999LL

/** rinex_sv_info holds information for a satellite observed during an
 * epoch.
 */
struct rinex_sv_info
{
    /** system is the ASCII character for the RINEX satellite system.
     * It is one of ' ' (for old, GPS-only RINEXv2 files), 'G', 'R',
     * 'S', 'E', 'C', 'J' or 'I'.
     */
    char system;

    /** number is the binary-coded satellite number, 01 to 99. */
    unsigned char number;

    /** base is the first observation slot assigned to this satellite.
     * The number of observations for it are given by
     * \a rinex_parser.n_obs[system&31].
     */
    unsigned short obs_0;
};

/** rinex_parser is an abstract base type for loading data from files
 * containing RINEX observation-like data.
 */
struct rinex_parser
{
    /** epoch identifies the current record's epoch. */
    struct rinex_epoch epoch;

    /** buffer_len is the number of bytes of data in #buffer. */
    int buffer_len;

    /* int-size pad expected here on LP64 platforms */

    /** buffer contains text related to the current record.
     *
     * Before #read is called, this holds the RINEX file header as text.
     *
     * After #read is called and a special event is read (as indicated
     * by \a epoch.flag ), this holds the event records:
     * \a epoch.n_sats+1 lines, with '\n' as the line terminator.
     * The first line holds the epoch information (in case, for example,
     * the presence or absence of a timestamp is significant).
     */
    char *buffer;

    /** sats holds metadata about observed satellites.
     *
     * Specifically, \a sats[i] identifies the i'th observed satellite,
     * along with its base index in #obs, #lli and #ssi.  The number of
     * valid entries is given by \a epoch.n_sats.  This is only valid
     * when \a epoch.flag is 0, 1 or 6.
     */
    struct rinex_sv_info *sats;

    /** obs contains the parsed observation values, times 1000.
     *
     * A missing or blank observation is represented as INT64_MIN.
     * Its entries in #lli and #ssi hold any indicators the file gave
     * for it (usually blanks).  An explicit 0.000 is a present zero:
     * although the RINEX standards allow zero to mean an unknown value,
     * zeros are often genuine, as with the Doppler of a geostationary
     * satellite.  The canonical "is this observation present" test is
     * therefore:
     *
     *   obs[i] >= RINEX_MIN_OBS && obs[i] <= RINEX_MAX_OBS
     *
     * (Values outside [RINEX_MIN_OBS, RINEX_MAX_OBS] other than
     * INT64_MIN do not occur in valid RINEX files and should also be
     * treated as missing.  SRNX files can hold them, so a program that
     * does not write RINEX text may instead keep them, and test only for
     * INT64_MIN, as rinex_load() does.)
     *
     * This is only valid when \a epoch.flag is 0, 1 or 6.  The
     * indexing is determined by #sats.
     */
    int64_t *obs;

    /** lli contains the loss-of-lock indicators (in ASCII). */
    char *lli;

    /** ssi contains the signal strength indicators (in ASCII). */
    char *ssi;

    /** n_obs counts the possible observations per satellite system.
     *
     * For the satellite system with identifier 'A', n_obs['A' & 31]
     * indicates the number of observations possible for it.
     *
     * (RINEX 2.11 defines 26 observation codes, and RINEX 3.05 and 4.00
     * define up to about 120 codes for the extant satellite systems,
     * plus up to 9 pseudo-observables with receiver channel numbers.)
     */
    unsigned char n_obs[32];

    /** stream is the source of data for this file parser. */
    struct rinex_stream *stream;

    /** read is the reader function.  It is called to retrieve the next
     * epoch-level record from the file.
     *
     * \param[in] p Parser to read from.
     * \returns A rinex_error status code.
     */
    rinex_error_t (*read)(struct rinex_parser *p);

    /** destroy frees any dynamically allocated memory and deallocates
     * the parser.
     *
     * \param[in] p Parser to destroy.
     */
    void (*destroy)(struct rinex_parser *p);

    /* errmsg explains the error encountered by the parser.
     * It might include source code location to disambiguate.
     */
    char errmsg[160];
};

/** rinex_open creates a parser that reads data from \a stream.
 *
 * \a stream may hold RINEX, CRINEX or SRNX data, optionally compressed
 * with gzip, compress, bzip2, bzip3, zstd or xz.  Compressed data is
 * recognized by its signature and read through zcat, bzcat, bz3cat,
 * zstdcat or xzcat (found in $PATH), run as a child process.
 *
 * Upon success, `(*p_parser)->buffer` contains the RINEX file header,
 * with `'\n'` line delimiters (with a length stored in `buffer_len`).
 *
 * \param[in,out] p_parser Receives a pointer to the created parser.  If
 *   this is not null, rinex_open() first calls rinex_parser.destroy()
 *   on the old parser.
 * \param[in] stream Input stream to use for the parser.
 * \returns NULL on success, else an explanation of the failure.
 */
const char *rinex_open(struct rinex_parser **p_parser, struct rinex_stream *stream);

/** rinex_open_records creates a parser for individual RINEX observation
 * records that are kept apart from their file, such as the flag-1 and
 * flag-6 records in rinex_data.event[] or in SRNX files.
 *
 * The observation types and other settings come from \a header, a
 * RINEX observation header ending with "END OF HEADER" (CRINEX header
 * lines before "RINEX VERSION / TYPE" are skipped; the records must be
 * plain RINEX text).  Upon success, `(*p_parser)->buffer` holds that
 * header.  Use rinex_parse_record(), not the parser's read function,
 * to parse each record.
 *
 * \param[in,out] p_parser Receives a pointer to the created parser.  If
 *   this is not null, rinex_open_records() first calls
 *   rinex_parser.destroy() on the old parser.
 * \param[in] header RINEX header text.
 * \param[in] header_len Length of \a header.
 * \returns NULL on success, else an explanation of the failure.
 */
const char *rinex_open_records(
    struct rinex_parser **p_parser,
    const char *header,
    int header_len
);

/** rinex_parse_record parses one RINEX record into \a p.
 *
 * \a text must hold exactly one record: an epoch line and the lines
 * that it says follow, each ending with '\n'.  On success, \a p holds
 * the record as rinex_parser.read() would have left it.
 *
 * \param[in,out] p Parser created by rinex_open_records().
 * \param[in] text Record text.  It is copied, so need not be padded.
 * \param[in] text_len Length of \a text.
 * \returns RINEX_SUCCESS, or an error code (with \a p->errmsg set) if
 *   the record is malformed, incomplete or followed by other text.
 */
rinex_error_t rinex_parse_record(
    struct rinex_parser *p,
    const char *text,
    int text_len
);

/** Finds the start of the first line with the given header label.
 *
 * \param[in] p RINEX parser with header in \a p->buffer.
 * \param[in] label Header label to search for.
 * \param[in] sizeof_label Size of \a label, including nul terminator.
 * \returns A pointer into \a p->buffer such that \a !strcmp(ptr+60,label),
 *   or NULL if there is no header with the requested label.
 */
const char *rinex_find_header
(
    const struct rinex_parser *p,
    const char label[],
    unsigned int sizeof_label
);

struct rinex_stream *rinex_buffer_stream(const void *buffer, int nbytes);
struct rinex_stream *rinex_mmap_stream(const char *filename);
struct rinex_stream *rinex_stdio_stream(const char *filename);
struct rinex_stream *rinex_stdin_stream(void);

#if defined(__cplusplus)
}
#endif /* defined(__cplusplus) */

#endif /* !defined(RINEX_H_b56f2d84_3a1e_4708_b3c2_6655d0b571c5) */
