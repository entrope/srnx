/** sbf2srnx.c - Convert Septentrio Binary Format (SBF) files to SRNX.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * This writes the observations in MeasEpoch blocks, with a RINEX 3.05
 * header that uses the ReceiverSetup and PVTGeodetic blocks, and (with
 * --navm) the raw navigation messages whose formats Succinct_RINEX.md
 * defines.
 *
 * The observations are first formatted as RINEX text in memory and loaded
 * by the library, so the result is the same as if rnx2srnx had converted
 * a RINEX file with the same contents.
 *
 * Block layouts and signal numbers are from the SBF Reference Guide for
 * PolaRx5 receivers.
 */

#include "bin/rnx2srnx.h"
#include "rinex/rnx_priv.h"
#include "rinex/srnx_nav.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SPEED_OF_LIGHT 299792458.0
#define MS_PER_WEEK 604800000LL

/* Offset of a block's data after its sync bytes, CRC, ID and length. */
#define SBF_HEADER 8

/* Bytes requested from an input at once; more than the longest block. */
#define READ_SIZE (1 << 20)

/* Blocks that this program reads. */
enum sbf_block
{
    SBF_PVT_GEODETIC = 4007,
    SBF_GPS_RAW_CA = 4017,
    SBF_GPS_RAW_L2C = 4018,
    SBF_GPS_RAW_L5 = 4019,
    SBF_GEO_RAW_L1 = 4020,
    SBF_GEO_RAW_L5 = 4021,
    SBF_GAL_RAW_FNAV = 4022,
    SBF_GAL_RAW_INAV = 4023,
    SBF_GLO_RAW_CA = 4026,
    SBF_MEAS_EPOCH = 4027,
    SBF_BDS_RAW = 4047,
    SBF_QZS_RAW_L1CA = 4066,
    SBF_QZS_RAW_L2C = 4067,
    SBF_QZS_RAW_L5 = 4068,
    SBF_BDS_RAW_B1C = 4218,
    SBF_BDS_RAW_B2A = 4219,
    SBF_RECEIVER_SETUP = 5902
};

/* Bit in MeasEpoch's CommonFlags: signal 19 is E6-B rather than E6-C. */
#define FLAG_E6B 0x40

/* Bit in MeasEpoch's CommonFlags: the receiver scrambled the measurements,
 * because it does not have permission to output them. */
#define FLAG_SCRAMBLED 0x80

/* Signal numbers.  31 is an escape code in SBF, so no signal has it; here,
 * it stands for E6-B. */
#define SIG_GAL_E6 19
#define SIG_GAL_E6B 31

/** sbf_signal describes a signal number in MeasEpoch. */
struct sbf_signal
{
    char sys;           /* 0 if the number is not used */
    char code[3];       /* RINEX 3 band and attribute */
    double freq;        /* Hz; for GLONASS FDMA, of channel 0 */
    double chan_step;   /* Hz per GLONASS channel */
};

static const struct sbf_signal signals[40] = {
    [0] = { 'G', "1C", 1575.42e6, 0 },
    [1] = { 'G', "1W", 1575.42e6, 0 },
    [2] = { 'G', "2W", 1227.60e6, 0 },
    [3] = { 'G', "2L", 1227.60e6, 0 },
    [4] = { 'G', "5Q", 1176.45e6, 0 },
    [5] = { 'G', "1L", 1575.42e6, 0 },
    [6] = { 'J', "1C", 1575.42e6, 0 },
    [7] = { 'J', "2L", 1227.60e6, 0 },
    [8] = { 'R', "1C", 1602.00e6, 562500 },
    [9] = { 'R', "1P", 1602.00e6, 562500 },
    [10] = { 'R', "2P", 1246.00e6, 437500 },
    [11] = { 'R', "2C", 1246.00e6, 437500 },
    [12] = { 'R', "3Q", 1202.025e6, 0 },
    [13] = { 'C', "1P", 1575.42e6, 0 },
    [14] = { 'C', "5P", 1176.45e6, 0 },
    [15] = { 'I', "5A", 1176.45e6, 0 },
    [17] = { 'E', "1C", 1575.42e6, 0 },
    [SIG_GAL_E6] = { 'E', "6C", 1278.75e6, 0 },
    [20] = { 'E', "5Q", 1176.45e6, 0 },
    [21] = { 'E', "7Q", 1207.14e6, 0 },
    [22] = { 'E', "8Q", 1191.795e6, 0 },
    [24] = { 'S', "1C", 1575.42e6, 0 },
    [25] = { 'S', "5I", 1176.45e6, 0 },
    [26] = { 'J', "5Q", 1176.45e6, 0 },
    [27] = { 'J', "6L", 1278.75e6, 0 },
    [28] = { 'C', "2I", 1561.098e6, 0 },
    [29] = { 'C', "7I", 1207.14e6, 0 },
    [30] = { 'C', "6I", 1268.52e6, 0 },
    [SIG_GAL_E6B] = { 'E', "6B", 1278.75e6, 0 },
    [32] = { 'J', "1L", 1575.42e6, 0 },
    [33] = { 'J', "1Z", 1575.42e6, 0 },
    [34] = { 'C', "7D", 1207.14e6, 0 },
    [38] = { 'J', "1E", 1575.42e6, 0 },
    [39] = { 'J', "5P", 1176.45e6, 0 }
};

#define N_SIGNALS ((int)(sizeof signals / sizeof signals[0]))

/** observation holds the values for one signal at one epoch, in units of
 * 0.001 m, cycles, Hz or dB-Hz, or INT64_MIN if missing. */
struct observation
{
    int64_t code, phase, doppler, cn0;
    short sat;              /* sat_index() */
    unsigned char sig;      /* index in signals[] */
    char lli;
};

/** meas_epoch is a range of observations with the same time. */
struct meas_epoch
{
    int64_t time;           /* ms since 1980-01-06 00:00:00 GPS time */
    size_t first, count;    /* in converter.obs */
};

/** lock_state is for detecting loss of lock on a signal. */
struct lock_state
{
    int64_t time;           /* of the last phase, or 0 if none */
    int seen;               /* number of that epoch */
    int lock;               /* least lock time then, in seconds */
};

#define N_SYSTEMS 8
static const char systems[N_SYSTEMS + 1] = "GRESCJI";

/** nav_list collects messages of one format. */
struct nav_list
{
    struct srnx_nav nav;
    size_t alloc;
};

/* Numbers of signals that carry messages of one format. */
#define N_NAV_SIGNALS 3

/** slot_report is a GLONASS satellite's own statement of its slot. */
struct slot_report
{
    int64_t time;           /* as for srnx_nav_msg.time */
    unsigned char freq;     /* SBF frequency number */
    unsigned char slot;
};

/** station has the fields of a ReceiverSetup block. */
struct station
{
    char marker[61], marker_num[21], observer[21], agency[41];
    char rx_serial[21], rx_type[41], rx_version[21];
    char ant_serial[21], ant_type[21];
    double ant_h, ant_e, ant_n;
};

struct converter
{
    struct observation *obs;
    size_t obs_used, obs_alloc;
    struct meas_epoch *epoch;
    int epoch_used, epoch_alloc;
    struct lock_state (*lock)[N_SIGNALS]; /* by sat_index() */
    signed char glo_chan[64];       /* channel by slot, or -128 */
    struct nav_list nav[16];        /* by message format */

    /* Time of the last message in each stream, now and when the current
     * file was started: by format, sat_index(), and signal. */
    int64_t nav_last[16][N_SYSTEMS * 100][N_NAV_SIGNALS];
    int64_t nav_done[16][N_SYSTEMS * 100][N_NAV_SIGNALS];

    struct slot_report *slot;
    size_t slot_used, slot_alloc;

    int have_setup, setup_changed;
    struct station station;
    int have_pos;
    double lat, lon, height;

    int verbose, want_nav, no_failed;
    unsigned long bad_blocks, scrambled, old_epochs, old_msgs, unknown_sats;
    unsigned long d2_msgs, unknown_slots;
};

_Noreturn static void fail(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
_Noreturn static void fail(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    fprintf(stderr, "sbf2srnx: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(EXIT_FAILURE);
}

/** Grows an array so that it can hold more than \a used elements. */
static void *grow(void *ptr, size_t used, size_t *alloc, size_t size)
{
    if (used < *alloc)
        return ptr;
    *alloc = *alloc ? *alloc * 2 : 1024;
    ptr = realloc(ptr, *alloc * size);
    if (!ptr)
        fail("Out of memory");
    return ptr;
}

/* ---- Little-endian fields ---- */

static unsigned int get_u2(const unsigned char *p)
{
    return p[0] | (unsigned int)p[1] << 8;
}

static uint32_t get_u4(const unsigned char *p)
{
    return get_u2(p) | (uint32_t)get_u2(p + 2) << 16;
}

static float get_f4(const unsigned char *p)
{
    uint32_t bits = get_u4(p);
    float val;
    memcpy(&val, &bits, sizeof val);
    return val;
}

static double get_f8(const unsigned char *p)
{
    uint64_t bits = get_u4(p) | (uint64_t)get_u4(p + 4) << 32;
    double val;
    memcpy(&val, &bits, sizeof val);
    return val;
}

/** Copies text of up to \a len bytes, without trailing spaces, replacing
 * characters that RINEX does not allow. */
static void get_text(char *out, const unsigned char *p, size_t len)
{
    size_t ii;

    for (ii = 0; ii < len && p[ii]; ++ii)
        out[ii] = p[ii] >= ' ' && p[ii] < 127 ? (char)p[ii] : '?';
    while (ii > 0 && out[ii - 1] == ' ')
        --ii;
    out[ii] = '\0';
}

/** Reads the TOW and WNc fields that start every block's data.
 * Returns the time in ms, or -1 if the receiver did not know it. */
static int64_t get_time(const unsigned char *block)
{
    uint32_t tow = get_u4(block + SBF_HEADER);
    unsigned int week = get_u2(block + SBF_HEADER + 4);

    if (tow >= MS_PER_WEEK || week == 65535)
        return -1;
    return week * MS_PER_WEEK + tow;
}

/* ---- Satellites ---- */

/** Decodes an SVID.  Returns the system letter, or 0 if not supported. */
static char decode_svid(int svid, int *prn)
{
    static const struct { short first, last, offset; char sys; } range[] = {
        { 1, 37, 0, 'G' }, { 38, 61, 37, 'R' }, { 63, 68, 38, 'R' },
        { 71, 106, 70, 'E' }, { 120, 140, 100, 'S' }, { 141, 180, 140, 'C' },
        { 181, 190, 180, 'J' }, { 191, 197, 190, 'I' }, { 198, 215, 157, 'S' },
        { 216, 222, 208, 'I' }, { 223, 245, 182, 'C' }
    };
    size_t ii;

    for (ii = 0; ii < sizeof range / sizeof range[0]; ++ii)
    {
        if (svid >= range[ii].first && svid <= range[ii].last)
        {
            *prn = svid - range[ii].offset;
            return range[ii].sys;
        }
    }
    return 0;
}

static int sat_index(char sys, int prn)
{
    return (int)(strchr(systems, sys) - systems) * 100 + prn;
}

/* ---- Observations ---- */

static int64_t to_milli(double val)
{
    return (int64_t)llround(val * 1000);
}

/** Decides whether lock was lost since the last phase of a signal.
 *
 * \param[in] lock Lock time in seconds, or negative if not known.
 * \param[in] clipped Nonzero if the lock time may be more than \a lock.
 */
static int lost_lock(struct lock_state *state, int64_t time, int seen,
    int lock, int clipped)
{
    int64_t gap = (time - state->time) / 1000;
    int lost = 0;

    if (lock < 0)
        return 0;
    if (state->time)
    {
        /* A clipped lock time may be less than an earlier one that had a
         * higher limit, because it was in the other type of sub-block. */
        if (lock < state->lock && !clipped)
            lost = 1;
        else if (lock < gap)
            lost = !clipped || seen != state->seen + 1;
    }
    /* If lock was kept, the lock time is still at least what it was. */
    if (lost || !state->time || lock > state->lock)
        state->lock = lock;
    state->time = time;
    state->seen = seen;
    return lost;
}

/** Adds an observation that has any values. */
static void add_obs(struct converter *cvt, const struct observation *obs)
{
    if (obs->code == INT64_MIN && obs->phase == INT64_MIN
        && obs->doppler == INT64_MIN && obs->cn0 == INT64_MIN)
        return;
    cvt->obs = grow(cvt->obs, cvt->obs_used, &cvt->obs_alloc,
        sizeof *cvt->obs);
    cvt->obs[cvt->obs_used++] = *obs;
}

/** Converts C/N0 in units of 0.25 dB-Hz. */
static int64_t get_cn0(int sig, int val)
{
    if (val == 255)
        return INT64_MIN;
    /* The GPS P(Y) signals have no offset. */
    return val * 250 + (sig == 1 || sig == 2 ? 0 : 10000);
}

/** Returns the index in signals[] of the signal, from a Type and an ObsInfo
 * field and the block's CommonFlags. */
static int get_signal(int type, int info, int flags)
{
    int sig = type & 31;
    if (sig == SIG_GAL_E6 && flags & FLAG_E6B)
        return SIG_GAL_E6B;
    return sig == 31 ? 32 + (info >> 3) : sig;
}

static int signed_bits(int val, int n)
{
    return val & 1 << (n - 1) ? val - (1 << n) : val;
}

static void read_meas_epoch(struct converter *cvt, const unsigned char *block,
    int len)
{
    int64_t time = get_time(block);
    const unsigned char *ptr = block + SBF_HEADER + 12;
    const unsigned char *end = block + len;
    int n1, len1, len2, flags, ii, jj, seen;
    size_t alloc, first = cvt->obs_used;

    if (len < SBF_HEADER + 12 || time < 0)
        return;
    n1 = block[SBF_HEADER + 6];
    len1 = block[SBF_HEADER + 7];
    len2 = block[SBF_HEADER + 8];
    flags = block[SBF_HEADER + 9];
    if (flags & FLAG_SCRAMBLED)
    {
        ++cvt->scrambled;
        return;
    }
    if (n1 && (len1 < 20 || len2 < 12))
    {
        ++cvt->bad_blocks;
        return;
    }
    if (cvt->epoch_used && time <= cvt->epoch[cvt->epoch_used - 1].time)
    {
        ++cvt->old_epochs;
        return;
    }
    seen = cvt->epoch_used + 1;

    for (ii = 0; ii < n1; ++ii)
    {
        const unsigned char *t1 = ptr;
        struct observation obs;
        int n2, prn = 0, sig, sat = 0, chan = 0, lock, other_ant;
        double range, doppler, freq1 = 0;
        char sys;

        if (end - t1 < len1 || end - t1 - len1 < t1[19] * len2)
        {
            ++cvt->bad_blocks;
            break;
        }
        n2 = t1[19];
        ptr += len1 + n2 * len2;

        sys = decode_svid(t1[2], &prn);
        sig = get_signal(t1[1], t1[18], flags);
        other_ant = t1[1] >> 5;
        if (!sys || other_ant || sig >= N_SIGNALS || signals[sig].sys != sys)
        {
            cvt->unknown_sats += !other_ant;
            continue;
        }
        sat = sat_index(sys, prn);
        if (sys == 'R')
        {
            /* Only sub-blocks for FDMA signals have the channel. */
            if (signals[sig].chan_step != 0)
                cvt->glo_chan[prn] = (signed char)((t1[18] >> 3) - 8);
            chan = cvt->glo_chan[prn];
        }
        freq1 = signals[sig].freq + chan * signals[sig].chan_step;

        /* The first signal has complete values. */
        obs.sat = (short)sat;
        obs.sig = (unsigned char)sig;
        obs.code = obs.phase = obs.doppler = INT64_MIN;
        obs.lli = ' ';
        range = ((t1[3] & 15) * 4294967296.0 + get_u4(t1 + 4)) * 0.001;
        doppler = (int32_t)get_u4(t1 + 8) * 0.0001;
        if (range > 0)
            obs.code = to_milli(range);
        if (get_u4(t1 + 8) != 0x80000000)
            obs.doppler = to_milli(doppler);
        lock = (int)get_u2(t1 + 16);
        if (range > 0 && ((signed char)t1[14] != -128 || get_u2(t1 + 12)))
        {
            obs.phase = to_milli(range * freq1 / SPEED_OF_LIGHT
                + ((signed char)t1[14] * 65536 + (int)get_u2(t1 + 12)) * 0.001);
            obs.lli = (char)('0'
                + lost_lock(&cvt->lock[sat][sig], time, seen,
                    lock == 65535 ? -1 : lock, lock == 65534)
                + (t1[18] & 4 ? 2 : 0));
        }
        obs.cn0 = get_cn0(sig, t1[15]);
        add_obs(cvt, &obs);

        /* The others are relative to it. */
        for (jj = 0; jj < n2; ++jj)
        {
            const unsigned char *t2 = t1 + len1 + jj * len2;
            int code_msb = signed_bits(t2[3] & 7, 3);
            int dop_msb = signed_bits(t2[3] >> 3, 5);
            double range2 = 0, freq2;
            int known_freq;

            sig = get_signal(t2[0], t2[5], flags);
            if (t2[0] >> 5)
                continue;
            if (sig >= N_SIGNALS || signals[sig].sys != sys)
            {
                ++cvt->unknown_sats;
                continue;
            }
            freq2 = signals[sig].freq + chan * signals[sig].chan_step;
            /* The channel is unknown if L3 is first, and no earlier epoch
             * had it.  Then these values cannot be converted. */
            known_freq = chan != -128 || signals[sig].chan_step == 0;

            obs.sig = (unsigned char)sig;
            obs.code = obs.phase = obs.doppler = INT64_MIN;
            obs.lli = ' ';
            if (range > 0 && (code_msb != -4 || get_u2(t2 + 6)))
            {
                range2 = range
                    + (code_msb * 65536 + (int)get_u2(t2 + 6)) * 0.001;
                obs.code = to_milli(range2);
            }
            if (known_freq && get_u4(t1 + 8) != 0x80000000
                && (dop_msb != -16 || get_u2(t2 + 10)))
                obs.doppler = to_milli(doppler * freq2 / freq1
                    + (dop_msb * 65536 + (int)get_u2(t2 + 10)) * 0.0001);
            lock = t2[1];
            if (known_freq && range2 > 0
                && ((signed char)t2[4] != -128 || get_u2(t2 + 8)))
            {
                obs.phase = to_milli(range2 * freq2 / SPEED_OF_LIGHT
                    + ((signed char)t2[4] * 65536 + (int)get_u2(t2 + 8))
                        * 0.001);
                obs.lli = (char)('0'
                    + lost_lock(&cvt->lock[sat][sig], time, seen,
                        lock == 255 ? -1 : lock, lock == 254)
                    + (t2[5] & 4 ? 2 : 0));
            }
            obs.cn0 = get_cn0(sig, t2[2]);
            add_obs(cvt, &obs);
        }
    }

    if (cvt->obs_used == first)
        return;
    alloc = (size_t)cvt->epoch_alloc;
    cvt->epoch = grow(cvt->epoch, (size_t)cvt->epoch_used, &alloc,
        sizeof *cvt->epoch);
    cvt->epoch_alloc = (int)alloc;
    cvt->epoch[cvt->epoch_used].time = time;
    cvt->epoch[cvt->epoch_used].first = first;
    cvt->epoch[cvt->epoch_used++].count = cvt->obs_used - first;
}

/* ---- Station ---- */

static void read_receiver_setup(struct converter *cvt,
    const unsigned char *block, int len)
{
    struct station *sta = &cvt->station, old = cvt->station;
    char product[41] = "";
    size_t ii;

    if (len < 268)
        return;
    get_text(sta->marker, block + 16, 60);
    get_text(sta->marker_num, block + 76, 20);
    get_text(sta->observer, block + 96, 20);
    get_text(sta->agency, block + 116, 40);
    get_text(sta->rx_serial, block + 156, 20);
    get_text(sta->rx_type, block + 176, 20);
    get_text(sta->rx_version, block + 196, 20);
    get_text(sta->ant_serial, block + 216, 20);
    /* The radome is in columns 17-20, so keep the inner spaces. */
    get_text(sta->ant_type, block + 236, 20);
    sta->ant_h = get_f4(block + 256);
    sta->ant_e = get_f4(block + 260);
    sta->ant_n = get_f4(block + 264);
    if (block[5] >> 5 >= 3 && len >= 368)
        get_text(product, block + 328, 40);
    if (product[0])
    {
        /* The IGS name is, for example, "SEPT POLARX5". */
        for (ii = 0; product[ii]; ++ii)
            if (product[ii] >= 'a' && product[ii] <= 'z')
                product[ii] = (char)(product[ii] - 'a' + 'A');
        snprintf(sta->rx_type, sizeof sta->rx_type, "SEPT %.15s", product);
    }

    if (cvt->have_setup && (strcmp(old.marker, sta->marker)
        || strcmp(old.rx_serial, sta->rx_serial)
        || strcmp(old.rx_version, sta->rx_version)
        || strcmp(old.ant_serial, sta->ant_serial)
        || strcmp(old.ant_type, sta->ant_type)
        || old.ant_h != sta->ant_h || old.ant_e != sta->ant_e
        || old.ant_n != sta->ant_n))
    {
        /* The header describes the start of the file. */
        *sta = old;
        cvt->setup_changed = 1;
    }
    cvt->have_setup = 1;
}

static void read_pvt_geodetic(struct converter *cvt,
    const unsigned char *block, int len)
{
    double lat, lon, height;

    /* Use the first position without an error. */
    if (cvt->have_pos || len < 40 || !(block[14] & 15) || block[15])
        return;
    lat = get_f8(block + 16);
    lon = get_f8(block + 24);
    height = get_f8(block + 32);
    if (fabs(lat) > 1.6 || fabs(lon) > 6.3 || fabs(height) > 1e6)
        return;
    cvt->lat = lat;
    cvt->lon = lon;
    cvt->height = height;
    cvt->have_pos = 1;
}

/* ---- Navigation messages ---- */

/* SVID of a GLONASS satellite whose slot the receiver does not know, and
 * its largest frequency number (which is the channel plus 8). */
#define SVID_GLO_UNKNOWN 62
#define GLO_MAX_FREQ 21

/* Until its slot is found, such a satellite has this number plus its
 * frequency number.  Real slots fit in five bits. */
#define GLO_BY_FREQ 70

/* How far apart, in 0.1 s, a message and a report of the slot may be.
 * Satellites that share a frequency are on opposite sides of the Earth. */
#define SLOT_MAX_AGE 3000

/** Names the satellite that sent \a msg.  \a prn has at most two digits. */
static void set_sv(struct srnx_nav_msg *msg, char sys, int prn)
{
    msg->sv[0] = sys;
    msg->sv[1] = (char)('0' + prn / 10 % 10);
    msg->sv[2] = (char)('0' + prn % 10);
    msg->sv[3] = '\0';
}

/** Records the slot that is in string 4 of a GLONASS frame. */
static void report_slot(struct converter *cvt, const struct srnx_nav_msg *msg,
    int freq)
{
    struct slot_report *report;
    int number = msg->bits[0] >> 3 & 15;
    int slot = (msg->bits[8] & 3) << 3 | msg->bits[9] >> 5;

    /* The slot is in bits 15 through 11, counting down from 85. */
    if (number != 4 || !slot || !msg->rx_ok
        || !srnx_nav_check(SRNX_NAV_GLO, msg->bits))
        return;
    cvt->slot = grow(cvt->slot, cvt->slot_used, &cvt->slot_alloc,
        sizeof *cvt->slot);
    report = &cvt->slot[cvt->slot_used++];
    report->time = msg->time;
    report->freq = (unsigned char)freq;
    report->slot = (unsigned char)slot;
}

static int compare_slots(const void *pa, const void *pb)
{
    const struct slot_report *aa = pa, *bb = pb;

    if (aa->freq != bb->freq)
        return aa->freq - bb->freq;
    return (aa->time > bb->time) - (aa->time < bb->time);
}

/** Names the GLONASS satellites whose slots the receiver did not know,
 * from what they sent, and removes messages that this cannot name. */
static void name_glonass(struct converter *cvt)
{
    struct srnx_nav *nav = &cvt->nav[SRNX_NAV_GLO].nav;
    size_t ii, used = 0;

    if (cvt->slot_used)
        qsort(cvt->slot, cvt->slot_used, sizeof *cvt->slot, compare_slots);
    for (ii = 0; ii < nav->n_msgs; ++ii)
    {
        struct srnx_nav_msg *msg = &nav->msg[ii];
        int number = atoi(msg->sv + 1);

        if (number >= GLO_BY_FREQ)
        {
            const struct slot_report *best = NULL;
            struct slot_report key = { msg->time, 0, 0 };
            size_t low = 0, high = cvt->slot_used, jj;

            /* Find the first report that is not before the message, then
             * choose between that and the one before it. */
            key.freq = (unsigned char)(number - GLO_BY_FREQ);
            while (low < high)
            {
                size_t mid = low + (high - low) / 2;
                if (compare_slots(&cvt->slot[mid], &key) < 0)
                    low = mid + 1;
                else
                    high = mid;
            }
            for (jj = low ? low - 1 : 0; jj <= low && jj < cvt->slot_used; ++jj)
            {
                const struct slot_report *report = &cvt->slot[jj];
                if (report->freq == key.freq
                    && llabs(report->time - key.time) <= SLOT_MAX_AGE
                    && (!best || llabs(report->time - key.time)
                        < llabs(best->time - key.time)))
                    best = report;
            }
            if (!best)
            {
                ++cvt->unknown_slots;
                continue;
            }
            set_sv(msg, 'R', best->slot);
        }
        nav->msg[used++] = *msg;
    }
    nav->n_msgs = used;
}

/** Copies \a n bits, starting with bit \a src of an SBF message's words,
 * to \a bits from bit \a dst.  Those must be zero. */
static void copy_word_bits(unsigned char *bits, int dst,
    const unsigned char *words, int src, int n)
{
    for (; n > 0; --n, ++src, ++dst)
        if (words[(src >> 3) ^ 3] >> (7 - (src & 7)) & 1)
            bits[dst >> 3] |= (unsigned char)(0x80 >> (dst & 7));
}

/** Reads a raw navigation block.
 *
 * All of them have the same fields before the message: TOW, WNc, SVID,
 * CRCPassed, ViterbiCnt, Source, FreqNr and RxChannel.  TOW is the end of
 * the message.  \a sig_idx tells the signals of one format apart.
 */
static void read_nav(struct converter *cvt, const unsigned char *block,
    int len, enum srnx_nav_format format, const char sig[3],
    int sig_idx)
{
    const unsigned char *words = block + SBF_HEADER + 12;
    struct nav_list *list = &cvt->nav[format];
    struct srnx_nav_msg *msg;
    int64_t time = get_time(block);
    int bits = srnx_nav_bits(format), n_words, ii, jj, prn, sat;
    int freq = block[SBF_HEADER + 10];
    char sys;

    n_words = format == SRNX_NAV_LNAV ? 10
        : format == SRNX_NAV_BCNAV1 ? 57 : (bits + 31) / 32;
    if (!cvt->want_nav || time < 0 || len < SBF_HEADER + 12 + 4 * n_words)
        return;
    sys = decode_svid(block[SBF_HEADER + 6], &prn);
    if (block[SBF_HEADER + 6] == SVID_GLO_UNKNOWN && freq <= GLO_MAX_FREQ)
    {
        /* name_glonass() finds the slot later. */
        sys = 'R';
        prn = GLO_BY_FREQ + freq;
    }
    if (!sys)
    {
        ++cvt->unknown_sats;
        return;
    }
    if (format == SRNX_NAV_BDS_D1 && (prn <= 5 || prn >= 59))
    {
        /* Geostationary satellites send D2 messages. */
        ++cvt->d2_msgs;
        return;
    }

    /* Skip what an earlier file already had, if they overlap. */
    sat = sat_index(sys, prn);
    if (time <= cvt->nav_done[format][sat][sig_idx])
    {
        ++cvt->old_msgs;
        return;
    }
    list->nav.msg = grow(list->nav.msg, list->nav.n_msgs, &list->alloc,
        sizeof *list->nav.msg);
    msg = &list->nav.msg[list->nav.n_msgs];
    memset(msg, 0, sizeof *msg);
    msg->time = time / 100;
    set_sv(msg, sys, prn);
    memcpy(msg->sig, sig, 2);
    msg->rx_ok = block[SBF_HEADER + 7] != 0;

    if (format == SRNX_NAV_LNAV)
    {
        /* Each word has 30 bits, in the polarity that makes the last bit
         * of the word before it zero.  Restore D1 through D30. */
        uint32_t flip = 0;
        int pos = 0;

        for (ii = 0; ii < 10; ++ii)
        {
            uint32_t word = (get_u4(words + 4 * ii) & 0x3fffffff) ^ flip;
            for (jj = 29; jj >= 0; --jj, ++pos)
                msg->bits[pos >> 3] |= (word >> jj & 1) << (7 - (pos & 7));
            flip = word & 1 ? 0x3fffffff : 0;
        }
    }
    else if (format == SRNX_NAV_BCNAV1)
    {
        /* The block has deinterleaved symbols.  These are the PRN and
         * seconds of hour of subframe 1, then subframes 2 and 3, without
         * the parity symbols that follow each of them. */
        copy_word_bits(msg->bits, 0, words, 0, 6);
        copy_word_bits(msg->bits, 6, words, 21, 8);
        copy_word_bits(msg->bits, 14, words, 72, 600);
        copy_word_bits(msg->bits, 614, words, 1272, 264);
    }
    else /* Tail bits, parity symbols and padding may follow the message. */
        copy_word_bits(msg->bits, 0, words, 0, bits);

    if (format == SRNX_NAV_GLO)
        report_slot(cvt, msg, freq);
    /* The next file may have a good copy of a message that is omitted. */
    if (cvt->no_failed && !srnx_nav_check(format, msg->bits))
        return;
    ++list->nav.n_msgs;
    if (time > cvt->nav_last[format][sat][sig_idx])
        cvt->nav_last[format][sat][sig_idx] = time;
}

/* ---- Input ---- */

static unsigned int crc16(const unsigned char *data, int len)
{
    unsigned int crc = 0;
    int ii, jj;

    for (ii = 0; ii < len; ++ii)
    {
        crc ^= (unsigned int)data[ii] << 8;
        for (jj = 0; jj < 8; ++jj)
            crc = crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1;
        crc &= 0xffff;
    }
    return crc;
}

static void read_block(struct converter *cvt, const unsigned char *block,
    int len)
{
    int id = (int)(get_u2(block + 4) & 0x1fff), source;

    if (len < SBF_HEADER + 12)
        return;
    source = block[SBF_HEADER + 9] & 63; /* only for navigation blocks */
    switch (id)
    {
    case SBF_MEAS_EPOCH:
        read_meas_epoch(cvt, block, len);
        break;
    case SBF_RECEIVER_SETUP:
        read_receiver_setup(cvt, block, len);
        break;
    case SBF_PVT_GEODETIC:
        read_pvt_geodetic(cvt, block, len);
        break;
    case SBF_GPS_RAW_CA:
    case SBF_QZS_RAW_L1CA:
        read_nav(cvt, block, len, SRNX_NAV_LNAV, "1C", 0);
        break;
    case SBF_GPS_RAW_L2C:
    case SBF_QZS_RAW_L2C:
        read_nav(cvt, block, len, SRNX_NAV_CNAV_L2C, "2S", 0);
        break;
    case SBF_GPS_RAW_L5:
    case SBF_QZS_RAW_L5:
        read_nav(cvt, block, len, SRNX_NAV_CNAV_L5, "5I", 0);
        break;
    case SBF_GEO_RAW_L1:
        read_nav(cvt, block, len, SRNX_NAV_SBAS_L1, "1C", 0);
        break;
    case SBF_GEO_RAW_L5:
        read_nav(cvt, block, len, SRNX_NAV_SBAS_L5, "5I", 0);
        break;
    case SBF_GAL_RAW_FNAV:
        read_nav(cvt, block, len, SRNX_NAV_FNAV, "5I", 0);
        break;
    case SBF_GAL_RAW_INAV:
        /* Bit 5 of Source means that the halves of the page came from
         * different signals; such pages belong with those from E1-B. */
        read_nav(cvt, block, len, SRNX_NAV_INAV,
            source == 21 ? "7I" : "1B", source == 21);
        break;
    case SBF_GLO_RAW_CA:
        read_nav(cvt, block, len, SRNX_NAV_GLO, source == 11 ? "2C" : "1C",
            source == 11);
        break;
    case SBF_BDS_RAW:
        if (source >= 28 && source <= 30)
            read_nav(cvt, block, len, SRNX_NAV_BDS_D1,
                source == 28 ? "2I" : source == 29 ? "7I" : "6I",
                source - 28);
        break;
    case SBF_BDS_RAW_B1C:
        read_nav(cvt, block, len, SRNX_NAV_BCNAV1, "1D", 0);
        break;
    case SBF_BDS_RAW_B2A:
        read_nav(cvt, block, len, SRNX_NAV_BCNAV2, "5D", 0);
        break;
    }
}

/** Reads all the blocks in a file, which may be compressed. */
static void read_sbf(struct converter *cvt, const char name[])
{
    struct rinex_stream *file, *decomp = NULL, *in;
    const char *program, *err;
    unsigned int pos, len, skipped = 0;
    int res, at_end;

    memcpy(cvt->nav_done, cvt->nav_last, sizeof cvt->nav_done);
    file = strcmp(name, "-") ? rinex_mmap_stream(name) : rinex_stdin_stream();
    if (!file)
        fail("Unable to open %s", name);
    in = file;
    res = in->advance(in, READ_SIZE, 0);
    program = res ? NULL : rnx_decompressor(file);
    if (program)
    {
        err = rnx_decomp_stream(&decomp, file, program);
        if (err)
            fail("Unable to decompress %s: %s", name, err);
        in = decomp;
        res = in->advance(in, READ_SIZE, 0);
    }

    for (; !res; res = in->advance(in, READ_SIZE, pos))
    {
        const unsigned char *data = (const unsigned char *)in->buffer;

        at_end = in->size < READ_SIZE;
        for (pos = 0; in->size - pos >= SBF_HEADER; pos += len)
        {
            const unsigned char *block = data + pos;

            /* Leave a block that may be incomplete for the next time. */
            if (!at_end && in->size - pos < 65536)
                break;
            len = 1;
            if (block[0] != '$' || block[1] != '@')
            {
                ++skipped;
                continue;
            }
            len = get_u2(block + 6);
            if (len < SBF_HEADER || len & 3 || len > in->size - pos
                || crc16(block + 4, (int)len - 4) != get_u2(block + 2))
            {
                ++cvt->bad_blocks;
                len = 1;
                continue;
            }
            read_block(cvt, block, (int)len);
        }
        if (at_end)
            break;
    }
    if (res)
        fail("Unable to read %s: %s", name, strerror(res));
    if (cvt->verbose && skipped)
        fprintf(stderr, "%s: skipped %u bytes that are not SBF\n",
            name, skipped);
    if (decomp)
        decomp->destroy(decomp);
    file->destroy(file);
}

/* ---- RINEX text ---- */

struct text
{
    char *data;
    size_t used, alloc;
};

static void put(struct text *out, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void put(struct text *out, const char *fmt, ...)
{
    va_list ap;
    int len;

    for (;;)
    {
        va_start(ap, fmt);
        len = vsnprintf(out->data + out->used, out->alloc - out->used, fmt, ap);
        va_end(ap);
        if (len < 0)
            fail("Unable to format RINEX text");
        if ((size_t)len < out->alloc - out->used)
            break;
        out->alloc = out->alloc ? out->alloc * 2 : 1 << 20;
        out->data = realloc(out->data, out->alloc);
        if (!out->data)
            fail("Out of memory");
    }
    out->used += (size_t)len;
}

/** Writes a header line. */
static void put_header(struct text *out, const char *label,
    const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void put_header(struct text *out, const char *label,
    const char *fmt, ...)
{
    char line[128];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    put(out, "%-60.60s%-20s\n", line, label);
}

/** Splits a time in ms since 1980-01-06 into calendar fields. */
static void split_time(int64_t ms, struct tm *tm)
{
    /* GPS time is treated as if it were UTC, for its calendar. */
    time_t sec = (time_t)(ms / 1000 + 315964800);
    gmtime_r(&sec, tm);
}

static void put_time(struct text *out, const char *label, int64_t ms)
{
    struct tm tm;

    split_time(ms, &tm);
    put_header(out, label, "%6d%6d%6d%6d%6d%13.7f     GPS", tm.tm_year + 1900,
        tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
        tm.tm_sec + (double)(ms % 1000) / 1000);
}

/** Orders signals of a system by their RINEX codes. */
static int compare_signals(const void *pa, const void *pb)
{
    return strcmp(signals[*(const unsigned char *)pa].code,
        signals[*(const unsigned char *)pb].code);
}

static int compare_obs(const void *pa, const void *pb)
{
    const struct observation *aa = pa, *bb = pb;
    return aa->sat != bb->sat ? aa->sat - bb->sat : aa->sig - bb->sig;
}

static void put_run_by(struct text *out)
{
    const char *epoch = getenv("SOURCE_DATE_EPOCH");
    time_t now = epoch ? (time_t)strtoll(epoch, NULL, 10) : time(NULL);
    struct tm tm;
    char date[24];

    gmtime_r(&now, &tm);
    strftime(date, sizeof date, "%Y%m%d %H%M%S UTC", &tm);
    put_header(out, "PGM / RUN BY / DATE", "%-20s%-20s%-20s", "sbf2srnx", "",
        date);
}

/** Writes the header.  \a list and \a n_list have each system's signals. */
static void put_rinex_header(struct text *out, const struct converter *cvt,
    unsigned char list[N_SYSTEMS][N_SIGNALS], const int n_list[N_SYSTEMS])
{
    const struct station *sta = &cvt->station;
    int64_t interval = 0;
    int ii, jj, n_glo = 0, n_sys = 0, last = 0;
    char line[64];

    for (ii = 0; ii < N_SYSTEMS; ++ii)
    {
        if (n_list[ii])
        {
            ++n_sys;
            last = ii;
        }
    }
    put_header(out, "RINEX VERSION / TYPE", "%9.2f%11s%-20s%c", 3.05, "",
        "OBSERVATION DATA", n_sys == 1 ? systems[last] : 'M');
    put_run_by(out);
    put_header(out, "COMMENT", "Carrier phases are as the receiver reported"
        " them");
    put_header(out, "MARKER NAME", "%s", sta->marker);
    if (sta->marker_num[0])
        put_header(out, "MARKER NUMBER", "%s", sta->marker_num);
    put_header(out, "OBSERVER / AGENCY", "%-20.20s%-40.40s", sta->observer,
        sta->agency);
    put_header(out, "REC # / TYPE / VERS", "%-20.20s%-20.20s%-20.20s",
        sta->rx_serial, sta->rx_type, sta->rx_version);
    put_header(out, "ANT # / TYPE", "%-20.20s%-20.20s", sta->ant_serial,
        sta->ant_type);
    if (cvt->have_pos)
    {
        /* WGS 84 ellipsoid. */
        double aa = 6378137.0, e2 = 6.69437999014e-3;
        double nn = aa / sqrt(1 - e2 * sin(cvt->lat) * sin(cvt->lat));
        double rr = (nn + cvt->height) * cos(cvt->lat);
        put_header(out, "APPROX POSITION XYZ", "%14.4f%14.4f%14.4f",
            rr * cos(cvt->lon), rr * sin(cvt->lon),
            (nn * (1 - e2) + cvt->height) * sin(cvt->lat));
    }
    put_header(out, "ANTENNA: DELTA H/E/N", "%14.4f%14.4f%14.4f",
        sta->ant_h, sta->ant_e, sta->ant_n);

    for (ii = 0; ii < N_SYSTEMS; ++ii)
    {
        int len = 0;

        for (jj = 0; jj < 4 * n_list[ii]; ++jj)
        {
            if (jj % 13 == 0)
                len = jj ? snprintf(line, sizeof line, "%6s", "")
                    : snprintf(line, sizeof line, "%c  %3d", systems[ii],
                        4 * n_list[ii]);
            len += snprintf(line + len, sizeof line - (size_t)len, " %c%s",
                "CLDS"[jj % 4], signals[list[ii][jj / 4]].code);
            if (jj % 13 == 12 || jj + 1 == 4 * n_list[ii])
                put_header(out, "SYS / # / OBS TYPES", "%s", line);
        }
    }

    put_header(out, "SIGNAL STRENGTH UNIT", "DBHZ");
    for (ii = 1; ii < cvt->epoch_used; ++ii)
    {
        int64_t step = cvt->epoch[ii].time - cvt->epoch[ii - 1].time;
        if (!interval || step < interval)
            interval = step;
    }
    if (interval)
        put_header(out, "INTERVAL", "%10.3f", (double)interval / 1000);
    put_time(out, "TIME OF FIRST OBS", cvt->epoch[0].time);
    put_time(out, "TIME OF LAST OBS", cvt->epoch[cvt->epoch_used - 1].time);
    for (ii = 0; ii < N_SYSTEMS; ++ii)
        if (n_list[ii])
            put_header(out, "SYS / PHASE SHIFT", "%c", systems[ii]);

    if (n_list[1])
    {
        int len = 0;

        for (ii = 0; ii < 64; ++ii)
            n_glo += cvt->glo_chan[ii] != -128;
        if (!n_glo)
            put_header(out, "GLONASS SLOT / FRQ #", "%3d", 0);
        for (ii = 0, jj = 0; ii < 64; ++ii)
        {
            if (cvt->glo_chan[ii] == -128)
                continue;
            if (jj % 8 == 0)
                len = jj ? snprintf(line, sizeof line, "%4s", "")
                    : snprintf(line, sizeof line, "%3d ", n_glo);
            len += snprintf(line + len, sizeof line - (size_t)len,
                "R%02d %2d ", ii, cvt->glo_chan[ii]);
            if (++jj % 8 == 0 || jj == n_glo)
                put_header(out, "GLONASS SLOT / FRQ #", "%s", line);
        }
        put_header(out, "GLONASS COD/PHS/BIS", "%s", "");
    }
    put_header(out, "END OF HEADER", "%s", "");
}

/** Writes the value of an observation and its indicators. */
static void put_value(struct text *out, int64_t val, char lli, char ssi)
{
    char whole[24];

    if (val == INT64_MIN)
    {
        put(out, "%16s", "");
        return;
    }
    /* The integer part may be zero for a negative value. */
    snprintf(whole, sizeof whole, "%s%" PRId64, val < 0 ? "-" : "",
        (int64_t)llabs(val) / 1000);
    put(out, "%10s.%03d%c%c", whole, (int)(llabs(val) % 1000), lli, ssi);
}

/** Formats all the observations as a RINEX file. */
static void put_rinex(struct text *out, struct converter *cvt)
{
    unsigned char list[N_SYSTEMS][N_SIGNALS];
    signed char field[N_SIGNALS];
    int n_list[N_SYSTEMS] = { 0 }, ii, jj;
    char used[N_SIGNALS] = { 0 };
    size_t kk;

    for (kk = 0; kk < cvt->obs_used; ++kk)
        used[cvt->obs[kk].sig] = 1;
    for (ii = 0; ii < N_SIGNALS; ++ii)
    {
        if (used[ii])
        {
            jj = (int)(strchr(systems, signals[ii].sys) - systems);
            list[jj][n_list[jj]++] = (unsigned char)ii;
        }
    }
    for (ii = 0; ii < N_SYSTEMS; ++ii)
    {
        qsort(list[ii], (size_t)n_list[ii], 1, compare_signals);
        for (jj = 0; jj < n_list[ii]; ++jj)
            field[list[ii][jj]] = (signed char)jj;
    }
    put_rinex_header(out, cvt, list, n_list);

    for (ii = 0; ii < cvt->epoch_used; ++ii)
    {
        const struct meas_epoch *ep = &cvt->epoch[ii];
        struct observation *obs = cvt->obs + ep->first;
        size_t end;
        int n_sats = 0;
        struct tm tm;

        qsort(obs, ep->count, sizeof *obs, compare_obs);
        for (kk = 0; kk < ep->count; ++kk)
            n_sats += !kk || obs[kk].sat != obs[kk - 1].sat;
        split_time(ep->time, &tm);
        put(out, "> %04d %02d %02d %02d %02d %2d.%03d0000  0%3d\n",
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
            tm.tm_min, tm.tm_sec, (int)(ep->time % 1000), n_sats);

        for (kk = 0; kk < ep->count; kk = end)
        {
            const struct observation *by_field[N_SIGNALS] = { NULL };
            int sys = obs[kk].sat / 100;

            for (end = kk; end < ep->count && obs[end].sat == obs[kk].sat;
                ++end)
                by_field[field[obs[end].sig]] = &obs[end];
            put(out, "%c%02d", systems[sys], obs[kk].sat % 100);
            for (jj = 0; jj < n_list[sys]; ++jj)
            {
                const struct observation *src = by_field[jj];
                char ssi = ' ';

                if (!src)
                {
                    put(out, "%64s", "");
                    continue;
                }
                if (src->cn0 != INT64_MIN)
                {
                    int64_t level = src->cn0 / 6000;
                    ssi = (char)('0' + (level < 1 ? 1 : level > 9 ? 9 : level));
                }
                put_value(out, src->code, ' ', ' ');
                put_value(out, src->phase, src->lli == '0' ? ' ' : src->lli,
                    ssi);
                put_value(out, src->doppler, ' ', ' ');
                put_value(out, src->cn0, ' ', ' ');
            }
            while (out->data[out->used - 1] == ' ')
                --out->used;
            put(out, "\n");
        }
    }
}

/* ---- Main program ---- */

static void usage(FILE *out, const char *argv0)
{
    fprintf(out, "Usage: %s [options] -o <output.srnx> <input.sbf|-> ...\n"
        "Converts Septentrio SBF files, which may be compressed, to one SRNX\n"
        "file.  Give the inputs in order of time.  An existing output file is\n"
        "never overwritten.\n"
        "  --navm             also write raw navigation messages, in NAVM chunks\n"
        "  --level=<1-22>     with --navm, their Zstandard level (default: 19)\n"
        "  --no-failed        with --navm, omit messages that fail their parity"
        " or CRC\n"
        "  --rinex=<file|->   also write the observations as RINEX 3.05 text\n"
        "  -v, --verbose      describe what was converted\n", argv0);
}

/** Writes \a text to \a name, or stdout for "-". */
static void write_text(const struct text *text, const char name[])
{
    FILE *file = strcmp(name, "-") ? fopen(name, "wx") : stdout;

    if (!file)
        fail("Unable to create %s: %s", name, strerror(errno));
    if (fwrite(text->data, 1, text->used, file) != text->used
        || (file == stdout ? fflush(file) : fclose(file)))
        fail("Unable to write %s: %s", name, strerror(errno));
}

int main(int argc, char *argv[])
{
    static struct converter cvt;
    struct aux_chunk chunk[sizeof cvt.nav / sizeof cvt.nav[0]];
    struct text text = { NULL, 0, 0 };
    struct rinex_stream *stream;
    struct rinex_data data;
    struct stat out_st;
    const char *output = NULL, *rinex = NULL, *err;
    const char **input;
    int ii, res, level = 0, n_inputs = 0, n_chunks = 0, opts_done = 0;

    input = calloc((size_t)argc, sizeof *input);
    cvt.lock = calloc(N_SYSTEMS * 100, sizeof *cvt.lock);
    if (!input || !cvt.lock)
        fail("Out of memory");
    memset(cvt.glo_chan, -128, sizeof cvt.glo_chan);

    for (ii = 1; ii < argc; ++ii)
    {
        const char *arg = argv[ii];
        char *end;

        if (opts_done || arg[0] != '-' || !arg[1])
            input[n_inputs++] = arg;
        else if (!strcmp(arg, "--"))
            opts_done = 1;
        else if (!strcmp(arg, "-o") && ii + 1 < argc && !output)
            output = argv[++ii];
        else if (!strcmp(arg, "--navm"))
            cvt.want_nav = 1;
        else if (!strcmp(arg, "--no-failed"))
            cvt.no_failed = 1;
        else if (!strcmp(arg, "-v") || !strcmp(arg, "--verbose"))
            cvt.verbose = 1;
        else if (!strncmp(arg, "--rinex=", 8) && arg[8])
            rinex = arg + 8;
        else if (!strncmp(arg, "--level=", 8))
        {
            long val = strtol(arg + 8, &end, 10);
            if (!arg[8] || *end || val < 1 || val > 22)
                fail("Invalid --level value '%s'", arg + 8);
            level = (int)val;
        }
        else if (!strcmp(arg, "--help"))
        {
            usage(stdout, argv[0]);
            return EXIT_SUCCESS;
        }
        else
            fail("Bad option '%s'", arg);
    }
    if (!n_inputs || !output)
    {
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }
    if (!cvt.want_nav && (level || cvt.no_failed))
        fail("--level and --no-failed need --navm");
    if (!lstat(output, &out_st))
        fail("%s already exists; not overwriting it", output);

    for (ii = 0; ii < n_inputs; ++ii)
        read_sbf(&cvt, input[ii]);
    if (cvt.bad_blocks)
        fprintf(stderr, "Warning: skipped %lu damaged SBF blocks\n",
            cvt.bad_blocks);
    if (cvt.scrambled)
        fprintf(stderr, "Warning: skipped %lu epochs with scrambled"
            " measurements\n", cvt.scrambled);
    if (cvt.old_epochs)
        fprintf(stderr, "Warning: skipped %lu epochs that are not after the"
            " one before them\n", cvt.old_epochs);
    if (cvt.old_msgs)
        fprintf(stderr, "Warning: skipped %lu navigation messages that are"
            " not after those in earlier files\n", cvt.old_msgs);
    name_glonass(&cvt);
    if (cvt.unknown_slots)
        fprintf(stderr, "Warning: left out %lu messages from GLONASS"
            " satellites whose slots are not known\n", cvt.unknown_slots);
    if (cvt.d2_msgs)
        fprintf(stderr, "Warning: left out %lu BeiDou D2 messages, which SRNX"
            " does not define yet\n", cvt.d2_msgs);
    if (cvt.setup_changed)
        fprintf(stderr, "Warning: the station's equipment changes during the"
            " input; the header has only the first\n");
    if (!cvt.epoch_used)
        fail("No usable observations (MeasEpoch blocks) in the input");

    put_rinex(&text, &cvt);
    if (rinex)
        write_text(&text, rinex);
    if (cvt.verbose)
        fprintf(stderr, "%d epochs, %zu signal observations; skipped %lu from"
            " unsupported signals\n", cvt.epoch_used, cvt.obs_used,
            cvt.unknown_sats);
    if (text.used > INT_MAX)
        fail("Too many observations for one file");
    stream = rinex_buffer_stream(text.data, (int)text.used);
    if (!stream)
        fail("Out of memory");
    err = rinex_load(stream, &data);
    if (err)
        fail("Unable to load converted observations: %s", err);
    stream->destroy(stream);
    free(text.data);

    for (ii = 0; ii < (int)(sizeof cvt.nav / sizeof cvt.nav[0]); ++ii)
    {
        struct srnx_nav *nav = &cvt.nav[ii].nav;
        char *payload;

        if (!nav->n_msgs)
            continue;
        nav->format = (enum srnx_nav_format)ii;
        nav->qualifiers = cvt.no_failed ? SRNX_NAV_NO_FAILED : 0;
        /* SBF does not say what polarity LNAV words were received with. */
        if (ii == SRNX_NAV_LNAV)
            nav->qualifiers |= SRNX_NAV_RECONSTRUCTED;
        err = srnx_nav_encode(nav, level, &payload, &chunk[n_chunks].len);
        if (err)
            fail("Unable to encode navigation messages: %s", err);
        strcpy(chunk[n_chunks].fourcc, "NAVM");
        chunk[n_chunks].key = (uint64_t)ii;
        chunk[n_chunks].whole = 0;
        chunk[n_chunks].data = payload;
        if (cvt.verbose)
            fprintf(stderr, "Navigation message format %d: %zu messages in"
                " %zu bytes\n", ii, nav->n_msgs, chunk[n_chunks].len);
        ++n_chunks;
        free(nav->msg);
    }

    res = rnx2srnx(input[0], &data, output, chunk, n_chunks);

    for (ii = 0; ii < n_chunks; ++ii)
        free((char *)chunk[ii].data);
    free(cvt.obs);
    free(cvt.epoch);
    free(cvt.lock);
    free(cvt.slot);
    free(input);
    return res ? EXIT_FAILURE : EXIT_SUCCESS;
}
