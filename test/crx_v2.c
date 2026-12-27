/** test/crx_v2 - TAP harness for CRX v1 (Hatanaka RINEX v2) decompression.
 * Copyright 2025 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 */

#include "rinex/rinex.h"
#include <stdlib.h>
#include <string.h>
#include <tap.h>

/* Generated from rnx2crx output of at012000.20o (first 3 epochs). */
#include "bin/at012000_20d.h"

/* Tests comparing CRX v1 decompression against known RINEX v2 values. */
void test_at012000_crx(void)
{
    struct rinex_stream *crx;
    struct rinex_parser *p;
    const char *msg;
    rinex_error_t err;
    unsigned int ofs, lim, ii;

    /* 2 tests: open */
    p = NULL;
    crx = rinex_buffer_stream(at012000_20d, at012000_20d_len);
    msg = rinex_open(&p, crx);
    ok(msg == NULL, "rinex_open() for CRX v1 succeeded");
    if (!p) BAIL_OUT();
    lim = p->n_obs[0];
    ok(lim == 20, "20 observables");

    /* 10 tests: first epoch metadata (same as rinex_v2 test) */
    err = p->read(p);
    ok(err == RINEX_SUCCESS, "CRX read() #1 succeeded");
    ok(p->epoch.yyyy_mm_dd == 20200718, "date is 2020-07-18");
    ok(p->epoch.hh_mm == 0, "time-of-day is 00:00");
    ok(p->epoch.flag == '0', "epoch flag is 0");
    ok(p->epoch.sec_e7 == 0, "seconds is 0.0000000");
    ok(p->epoch.n_sats == 29, "first epoch has 29 sats");
    ok(p->epoch.clock_offset == 0, "clock offset is zero");
    ok(p->sats[0].system == 'G' && p->sats[0].number == 13, "first sat is G13");
    ok(p->sats[1].system == 'R' && p->sats[1].number == 10, "second sat is R10");
    ok(p->sats[28].system == 'R' && p->sats[28].number == 1, "last sat is R01");

    /* 22 tests: first satellite (G13) observations */
    ofs = p->sats[0].obs_0;
    ok(p->obs[ofs+0] == 128250890432, "obs 1 is 128250890.432");
    ok(p->lli[ofs+0] == ' ', "first LLI is blank");
    ok(p->ssi[ofs+0] == '5', "first SSI is 5");
    ok(p->obs[ofs+1] == 99935750108, "obs 2 is 99935750.108");
    ok(p->obs[ofs+2] == 24405331298, "obs 3 is 24405331.298");
    ok(p->obs[ofs+3] == 24405326454, "obs 4 is 24405326.454");
    ok(p->obs[ofs+4] == 24405330632, "obs 5 is 24405330.632");
    ok(p->obs[ofs+5] == 35250, "obs 6 is 35.250");
    ok(p->obs[ofs+6] == 13750, "obs 7 is 13.750");
    for (ii = 7; ii < lim; ++ii)
        ok(p->obs[ofs+ii] == INT64_MIN, "obs N is blank");

    /* 20 tests: second satellite (R10) observations */
    ofs = p->sats[1].obs_0;
    ok(p->obs[ofs+0] == 117123934241, "obs 2,1 is 117123934.241");
    ok(p->obs[ofs+1] == INT64_MIN, "obs 2,2 is blank");
    ok(p->obs[ofs+2] == 21972148800, "obs 2,3 is 21972148.800");
    ok(p->obs[ofs+3] == INT64_MIN, "obs 2,4 is blank");
    ok(p->obs[ofs+4] == INT64_MIN, "obs 2,5 is blank");
    ok(p->obs[ofs+5] == 46000, "obs 2,6 is 46.000");
    for (ii = 6; ii < lim; ++ii)
        ok(p->obs[ofs+ii] == INT64_MIN, "obs 2,N is blank");

    /* 8 tests: second epoch (delta decompression) */
    err = p->read(p);
    ok(err == RINEX_SUCCESS, "CRX read() #2 succeeded");
    ok(p->epoch.sec_e7 == 10000000, "epoch 2 seconds is 1.0000000");
    ok(p->epoch.n_sats == 29, "epoch 2 has 29 sats");
    ok(p->sats[0].system == 'G' && p->sats[0].number == 13, "epoch 2 first sat is G13");
    ofs = p->sats[0].obs_0;
    ok(p->obs[ofs+0] == 128253149648, "G13 epoch2 obs 1 is 128253149.648");
    ok(p->obs[ofs+1] == 99937510556, "G13 epoch2 obs 2 is 99937510.556");
    ok(p->ssi[ofs+0] == '5', "G13 epoch2 SSI is 5");
    ok(p->lli[ofs+0] == ' ', "G13 epoch2 LLI is blank");

    /* 2 tests: third epoch */
    err = p->read(p);
    ok(err == RINEX_SUCCESS, "CRX read() #3 succeeded");
    ok(p->epoch.sec_e7 == 20000000, "epoch 3 seconds is 2.0000000");

    p->destroy(p);
    crx->destroy(crx);
}

/** Read the first epoch of a one-satellite CRINEX 1 file whose receiver
 * clock offset line is \a clock (counting nanoseconds).  Returns the
 * read() status; *\a p_clock gets the clock offset (in picoseconds).
 */
static rinex_error_t read_v2_clock(const char *clock, int64_t *p_clock,
    char errmsg[160])
{
    static const char header[] =
        "1.0                 COMPACT RINEX FORMAT                    CRINEX VERS   / TYPE\n"
        "RNX2CRX ver.4.2.0                       10-Oct-26 01:27     CRINEX PROG / DATE\n"
        "     2.11           OBSERVATION DATA    G (GPS)             RINEX VERSION / TYPE\n"
        "test                                                        PGM / RUN BY / DATE\n"
        "     1    C1                                                # / TYPES OF OBSERV\n"
        "                                                            END OF HEADER\n"
        "&20  7  7  0  0  0.0000000  0  1G01\n";
    struct rinex_stream *stream;
    struct rinex_parser *p = NULL;
    rinex_error_t err;
    char *text = calloc(1, sizeof header + strlen(clock) + 100);

    sprintf(text, "%s%s\n3&20000000000\n", header, clock);
    stream = rinex_buffer_stream(text, (int)strlen(text));
    if (rinex_open(&p, stream))
        BAIL_OUT("rinex_open() failed for a CRINEX 1 clock test");
    err = p->read(p);
    *p_clock = p->epoch.clock_offset;
    strcpy(errmsg, p->errmsg);
    p->destroy(p);
    stream->destroy(stream);
    free(text);
    return err;
}

void test_v2_clock(void)
{
    char errmsg[160];
    int64_t clock;
    rinex_error_t err;

    err = read_v2_clock("3&123456789", &clock, errmsg);
    ok(err == RINEX_SUCCESS && clock == 123456789000LL,
        "CRINEX 1 clock offset is scaled from ns to ps");

    /* 9.3e15 ns fits in 64 bits, but 9.3e18 ps does not. */
    err = read_v2_clock("3&9300000000000000", &clock, errmsg);
    ok(err == RINEX_ERR_BAD_FORMAT && strstr(errmsg, "clock offset overflows"),
        "CRINEX 1 clock offset that overflows when scaled is rejected (%s)",
        errmsg);
}

/** Read CRINEX 1 epochs whose satellite lists change between "G01" and
 * "G 1" (3 tests).  The differences must follow each satellite.
 */
void test_blank_satid(void)
{
    static const char crx[] =
        "1.0                 COMPACT RINEX FORMAT                    CRINEX VERS   / TYPE\n"
        "RNX2CRX ver.4.2.0                       10-Oct-26 01:27     CRINEX PROG / DATE\n"
        "     2.11           OBSERVATION DATA    G (GPS)             RINEX VERSION / TYPE\n"
        "test                                                        PGM / RUN BY / DATE\n"
        "     1    C1                                                # / TYPES OF OBSERV\n"
        "                                                            END OF HEADER\n"
        "&20  7  7  0  0  0.0000000  0  2G01G02\n"
        "\n"
        "3&20000000000\n"
        "3&21000000000\n"
        /* The list becomes "G 2G 1". */
        "                 1               &2 &1\n"
        "\n"
        "2000\n"
        "1000\n"
        /* The list becomes "G01G02". */
        "                 2               01 02\n"
        "\n"
        "1000\n"
        "2000\n";
    static const int first[3] = { 1, 2, 1 };
    static const int64_t want[3][2] = {
        { 20000000000LL, 21000000000LL },
        { 21000002000LL, 20000001000LL },
        { 20000003000LL, 21000006000LL }
    };
    struct rinex_stream *stream;
    struct rinex_parser *p = NULL;
    char *text = calloc(1, sizeof crx + 256);
    int ii;

    if (!text) BAIL_OUT("test allocation failed");
    strcpy(text, crx);
    stream = rinex_buffer_stream(text, sizeof crx - 1);
    if (rinex_open(&p, stream))
        BAIL_OUT("rinex_open() failed for blank satellite digits");
    for (ii = 0; ii < 3; ++ii)
    {
        ok(p->read(p) == RINEX_SUCCESS && p->epoch.n_sats == 2
            && p->sats[0].system == 'G' && p->sats[0].number == first[ii]
            && p->sats[1].system == 'G' && p->sats[1].number == 3 - first[ii]
            && p->obs[p->sats[0].obs_0] == want[ii][0]
            && p->obs[p->sats[1].obs_0] == want[ii][1],
            "CRINEX 1 with blank tens digits: epoch %d (%s)", ii + 1,
            p->errmsg);
    }
    p->destroy(p);
    stream->destroy(stream);
    free(text);
}

int main(int argc, char *argv[])
{
    plan(69);

    test_at012000_crx();
    test_v2_clock();
    test_blank_satid();

    done_testing(); (void)argc; (void)argv;
}
