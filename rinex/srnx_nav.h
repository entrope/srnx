/** srnx_nav.h - Raw navigation messages in SRNX files.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#if !defined(SRNX_NAV_H_0d0f5b0e_6a3b_4b0c_9c55_2f1f7f0a4c1e)
#define SRNX_NAV_H_0d0f5b0e_6a3b_4b0c_9c55_2f1f7f0a4c1e

#include <stddef.h>
#include <stdint.h>

/* See "NAVM: Navigation messages" in Succinct_RINEX.md. */

/** srnx_nav_format identifies the kind of messages in a NAVM chunk.
 * Only the formats with a defined layout are listed.
 */
enum srnx_nav_format
{
    SRNX_NAV_LNAV = 1,
    SRNX_NAV_CNAV_L2C = 2,
    SRNX_NAV_CNAV_L5 = 3,
    SRNX_NAV_FNAV = 5,
    SRNX_NAV_INAV = 6,
    SRNX_NAV_SBAS_L1 = 8,
    SRNX_NAV_SBAS_L5 = 9,
    SRNX_NAV_GLO = 10,
    SRNX_NAV_BDS_D1 = 11,
    SRNX_NAV_BCNAV1 = 13,
    SRNX_NAV_BCNAV2 = 14
};

/** Number of bytes that hold the longest message. */
#define SRNX_NAV_MAX_BYTES 110

/** Bit in a set of qualifiers for qualifier \a q (1 to 31). */
#define SRNX_NAV_QUALIFIER(q) ((uint32_t)1 << (q))

/** The bits were reconstructed from another representation. */
#define SRNX_NAV_RECONSTRUCTED SRNX_NAV_QUALIFIER(1)
/** Messages that failed their parity or CRC check may be missing. */
#define SRNX_NAV_NO_FAILED SRNX_NAV_QUALIFIER(2)
/** Messages that the receiver flagged as bad may be missing. */
#define SRNX_NAV_NO_FLAGGED SRNX_NAV_QUALIFIER(3)
/** The receiver's flags are not known. */
#define SRNX_NAV_FLAGS_UNKNOWN SRNX_NAV_QUALIFIER(4)

/** srnx_nav_msg is one navigation message. */
struct srnx_nav_msg
{
    /** time is the nominal end of the message's transmission, in units
     * of 0.1 seconds since 1980-01-06 00:00:00 in GPS time.
     */
    int64_t time;

    /** sv is the NUL-terminated satellite name, such as "G01". */
    char sv[4];

    /** sig is the NUL-terminated band and attribute, such as "1C". */
    char sig[3];

    /** rx_ok is nonzero if the receiver said that the message is good.
     * If the receiver's flags are not known, it equals #check_ok.
     */
    unsigned char rx_ok;

    /** check_ok is nonzero if the message passes its own parity or CRC
     * check.  It is an output of srnx_nav_decode(), and is ignored by
     * srnx_nav_encode().
     */
    unsigned char check_ok;

    /** bits holds the message as received, most significant bit first.
     * Its layout and length depend on the message format; bits after the
     * end of the message are ignored when encoding, and zero after
     * decoding.
     */
    unsigned char bits[SRNX_NAV_MAX_BYTES];
};

/** srnx_nav holds the contents of one NAVM chunk. */
struct srnx_nav
{
    /** format is the message format. */
    enum srnx_nav_format format;

    /** qualifiers is a set of SRNX_NAV_QUALIFIER() bits.  Qualifiers
     * above 31 are ignored when decoding.
     */
    uint32_t qualifiers;

    /** n_msgs is the number of messages. */
    size_t n_msgs;

    /** msg holds the messages, grouped by satellite and signal, and in
     * order of time for each.
     */
    struct srnx_nav_msg *msg;
};

struct srnx_reader;

/** Returns the number of bits in a message of \a format, or 0 if the
 * format is not supported.
 */
int srnx_nav_bits(int format);

/** Returns the duration of a message of \a format in units of 0.1
 * seconds, or 0 if the format is not supported.
 */
int srnx_nav_duration(int format);

/** Checks a message's own parity or CRC.
 *
 * \param[in] format Message format.
 * \param[in] bits Message, as for srnx_nav_msg.bits.
 * \returns Nonzero if the check passes, zero if it fails or \a format is
 *   not supported.
 */
int srnx_nav_check(int format, const unsigned char *bits);

/** Encodes messages as the payload of a NAVM chunk.
 *
 * The messages in \a nav may be in any order.  Messages with the same
 * satellite, signal and time are stored in the order given.
 *
 * \param[in] nav Messages to encode.  At least one is required.
 * \param[in] level Zstandard compression level, or 0 for the default (19).
 * \param[out] p_payload Receives the payload; release it with free().
 * \param[out] p_len Receives the length of the payload.
 * \returns NULL on success, else an explanation of the failure.
 */
const char *srnx_nav_encode(const struct srnx_nav *nav, int level,
    char **p_payload, size_t *p_len);

/** Decodes the payload of a NAVM chunk.
 *
 * \param[out] nav Receives the messages.  Release them with
 *   srnx_nav_free().  On failure, \a nav->format holds the format if it
 *   could be read, else 0, and there are no messages.
 * \param[in] payload Payload of the chunk.
 * \param[in] len Length of the payload.
 * \returns NULL on success, else an explanation of the failure.
 */
const char *srnx_nav_decode(struct srnx_nav *nav, const char *payload,
    size_t len);

/** Releases the messages in \a nav, and clears it. */
void srnx_nav_free(struct srnx_nav *nav);

/** Lists the NAVM chunks in an SRNX file whose formats are supported.
 *
 * \param[in] srnx SRNX reader object.
 * \param[in] index Counts the chunks to skip, starting from zero.
 * \param[out] p_format If not NULL, receives the message format.
 * \param[out] p_offset If not NULL, receives the chunk's file offset.
 * \returns Zero on success, SRNX_NO_CHUNK (a negative value, for which
 *   srnx_error() is NULL) if there are no more chunks, or another
 *   non-zero error number on error.
 */
int srnx_find_nav(struct srnx_reader *srnx, int index, int *p_format,
    int64_t *p_offset);

/** Reads the messages in a NAVM chunk of an SRNX file.
 *
 * \param[in] srnx SRNX reader object.
 * \param[in] index As for srnx_find_nav().
 * \param[out] nav Receives the messages.  Release them with
 *   srnx_nav_free().
 * \returns As for srnx_find_nav().
 */
int srnx_read_nav(struct srnx_reader *srnx, int index, struct srnx_nav *nav);

#endif /* !defined(SRNX_NAV_H_0d0f5b0e_6a3b_4b0c_9c55_2f1f7f0a4c1e) */
