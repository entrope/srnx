/** test_soc2.c - SOC2 (SRNX revision 1.1) round trips and robustness.
 * Copyright 2026 Michael Poole.
 * SPDX-License-Identifier: MIT-Modern-Variant
 *
 * Writes a synthetic dual-frequency RINEX 3 file with smooth dynamics, so
 * that rnx2srnx chooses every SOC2 predictor kind and SSI references,
 * then checks that SOC2 and SOCD conversions load back exactly, that the
 * expected SOC2 features were used, that newer minor versions are
 * accepted but newer major versions are not, and that corrupted SOC2
 * payloads fail cleanly.  Also checks the arithmetic and token tables that
 * SOC3 chunks (revision 2.0) need.
 */

#include "rinex/rinex.h"
#include "rinex/rinex_load.h"
#include "rinex/srnx.h"
#include "rinex/rnx_priv.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tap.h>

#ifndef RNX2SRNX_PATH
# define RNX2SRNX_PATH "./rnx2srnx"
#endif

#define N_EPOCHS 90
#define N_SATS 3

static const char *rnx_path = "test_soc2.rnx";
static const char *soc2_path = "test_soc2.srnx";
static const char *socd_path = "test_soc2_socd.srnx";
static const char *raw_path = "test_soc2_raw.srnx";
static const char *bad_path = "test_soc2_bad.srnx";

/* Deterministic noise in [-1, 1). */
static double noise(unsigned *state)
{
    *state = *state * 1103515245u + 12345u;
    return ((*state >> 8) & 0xFFFF) / 32768.0 - 1.0;
}

static void field(FILE *out, double value, int present, char ssi)
{
    if (present)
        fprintf(out, "%14.3f %c", value, ssi);
    else
        fprintf(out, "%16s", "");
}

static void write_rinex(void)
{
    const double c = 299792458.0, f1 = 1575420000.0, f2 = 1227600000.0;
    FILE *out = fopen(rnx_path, "w");
    unsigned rng = 1, s_rng = 2;
    int ee, ss;

    if (!out)
        BAIL_OUT("cannot write %s", rnx_path);
    fprintf(out, "%-60s%s\n", "     3.04           OBSERVATION DATA    G",
        "RINEX VERSION / TYPE");
    fprintf(out, "%-60s%s\n", "G    9 C1C L1C D1C S1C S1W C2W L2W D2W S2W",
        "SYS / # / OBS TYPES");
    fprintf(out, "%-60s%s\n", "", "END OF HEADER");

    for (ee = 0; ee < N_EPOCHS; ++ee)
    {
        /* Satellite 2 is absent for epochs 40..44. */
        int n_sats = (ee >= 40 && ee < 45) ? N_SATS - 1 : N_SATS;
        fprintf(out, "> 2020 07 07 00 %02d %10.7f  0 %2d\n",
            ee / 60, (double)(ee % 60), n_sats);
        for (ss = 0; ss < N_SATS; ++ss)
        {
            double tt = ee, range, rate, s1, s2, code_noise, dopp_noise;
            int l1_present;

            if (ss == 1 && ee >= 40 && ee < 45)
                continue;
            range = 2.1e7 + 1e6 * ss + (650.0 - 300.0 * ss) * tt + 0.04 * tt * tt;
            rate = (650.0 - 300.0 * ss) + 0.08 * tt;
            s1 = 44.0 + 6.0 * sin(tt / 15.0 + ss);
            /* S1W and S2W are equal, but too noisy to predict otherwise. */
            s2 = s1 - 4.0 + noise(&s_rng);
            /* Satellite 1's L1C is missing for two epochs, so its C1C has
             * no prediction there (an unpredicted-values block). */
            l1_present = !(ss == 0 && (ee == 30 || ee == 31));

            /* Most pseudorange and Doppler noise is common to both bands, so
             * the second band is best predicted from the first. */
            code_noise = 0.3 * noise(&rng);
            dopp_noise = 0.02 * noise(&rng);

            fprintf(out, "G%02d", ss + 1);
            field(out, range + code_noise, 1, ' ');
            field(out, range * f1 / c + 1000.0 * (ss + 1), l1_present,
                (char)('0' + (int)(s1 / 6)));
            field(out, -rate * f1 / c + dopp_noise, 1, ' ');
            /* S1C has SSIs, but must not be its own SSI reference. */
            field(out, s1, 1, (char)('0' + (int)(s1 / 6)));
            field(out, s2, 1, ' ');
            field(out, range + code_noise + 0.01 * noise(&rng), 1, ' ');
            field(out, range * f2 / c - 2000.0 * (ss + 1), 1,
                (char)('0' + (int)(s2 / 6)));
            field(out, (-rate * f1 / c + dopp_noise) * f2 / f1, 1, ' ');
            field(out, s2, 1, ' ');
            fputc('\n', out);
        }
    }
    fclose(out);
}

static int convert(const char *args, const char *output)
{
    char cmd[1024];
    remove(output);
    snprintf(cmd, sizeof cmd, "\"%s\" %s %s %s", RNX2SRNX_PATH, args,
        rnx_path, output);
    return system(cmd);
}

/* Compares every observation, LLI and SSI of two loaded files. */
static int same_data(const struct rinex_data *aa, const struct rinex_data *bb)
{
    int sys, sv, jj, kk, diffs = 0;

    if (aa->epoch_used != bb->epoch_used)
        return 0;
    for (sys = 0; sys < 32; ++sys)
    {
        const struct rinex_system_data *pa = &aa->sys[sys], *pb = &bb->sys[sys];
        if (pa->n_obs != pb->n_obs)
            return 0;
        for (sv = 0; sv < pa->sv.end - pa->sv.start; ++sv)
        {
            const struct rinex_satellite_data *sa = aa->sv[pa->sv.start + sv];
            const struct rinex_satellite_data *sb = bb->sv[pb->sv.start + sv];
            if (!sa || !sb || sa->obs_used == 0)
            {
                diffs += (sa && sa->obs_used) != (sb && sb->obs_used);
                continue;
            }
            if (sa->obs_used != sb->obs_used)
                return 0;
            for (jj = 0; jj < pa->n_obs; ++jj)
            {
                if ((sa->start[jj] < 0) != (sb->start[jj] < 0))
                    return 0;
                if (sa->start[jj] < 0)
                    continue;
                for (kk = 0; kk < sa->obs_used; ++kk)
                {
                    int ia = sa->start[jj] + kk, ib = sb->start[jj] + kk;
                    diffs += aa->obs[ia] != bb->obs[ib]
                        || aa->lli[ia] != bb->lli[ib]
                        || aa->ssi[ia] != bb->ssi[ib];
                }
            }
        }
    }
    return diffs == 0;
}

static unsigned char *read_file(const char *path, size_t *p_len)
{
    FILE *in = fopen(path, "rb");
    unsigned char *buf;
    long len;

    if (!in)
        return NULL;
    fseek(in, 0, SEEK_END);
    len = ftell(in);
    fseek(in, 0, SEEK_SET);
    buf = malloc((size_t)len);
    if (buf && fread(buf, 1, (size_t)len, in) != (size_t)len)
    {
        free(buf);
        buf = NULL;
    }
    fclose(in);
    *p_len = (size_t)len;
    return buf;
}

static int write_file(const char *path, const unsigned char *buf, size_t len)
{
    FILE *out = fopen(path, "wb");
    int ok_write;
    if (!out)
        return -1;
    ok_write = fwrite(buf, 1, len, out) == len;
    fclose(out);
    return ok_write ? 0 : -1;
}

static uint64_t uleb(const unsigned char **pp)
{
    uint64_t value = 0;
    int shift = 0;
    unsigned char ch;
    do
    {
        ch = *(*pp)++;
        value |= (uint64_t)(ch & 127) << shift;
        shift += 7;
    } while (ch & 128);
    return value;
}

/* Walks the chunks of a digest-free SRNX file. */
struct chunk_info
{
    size_t start;     /* offset of the FOURCC */
    size_t payload;   /* offset of the payload */
    size_t length;    /* payload length */
};

static int list_chunks(const unsigned char *buf, size_t len, const char *fourcc,
    struct chunk_info *out, int max)
{
    size_t pos = 0;
    int count = 0;
    while (pos + 5 < len && count < max)
    {
        const unsigned char *pp = buf + pos + 4;
        uint64_t plen = uleb(&pp);
        size_t payload = (size_t)(pp - buf);
        if (payload + plen > len)
            break;
        if (!memcmp(buf + pos, fourcc, 4))
        {
            out[count].start = pos;
            out[count].payload = payload;
            out[count].length = (size_t)plen;
            count++;
        }
        pos = payload + (size_t)plen;
    }
    return count;
}

static void check_modes(void)
{
    static const char codes[] = "C1C L1C D1C S1C S1W C2W L2W D2W S2W";
    struct chunk_info chunks[64];
    unsigned char *buf;
    size_t len;
    int n, ii, kinds[4] = {0, 0, 0, 0}, ssi_refs = 0, self_refs = 0;
    int code_refs = 0, dopp_refs = 0, strength_refs = 0, long_chains = 0;

    buf = read_file(raw_path, &len);
    ok(buf != NULL, "read digest-free SOC2 file");
    if (!buf)
        return;
    ok(len > 7 && buf[5] == 1 && buf[6] == 1, "SOC2 file has version 1.1");
    n = list_chunks(buf, len, "SOC2", chunks, 64);
    ok(n == N_SATS * 9, "one SOC2 chunk per signal (%d)", n);
    for (ii = 0; ii < n; ++ii)
    {
        const unsigned char *pp = buf + chunks[ii].payload + 8;
        const char *code = strstr(codes, (const char *)buf + chunks[ii].payload + 4);
        uint64_t mode;
        uleb(&pp);              /* count - 1 */
        pp += uleb(&pp);        /* LLIs */
        mode = uleb(&pp);
        kinds[mode & 3]++;
        ssi_refs += (mode >> 2) != 0;
        self_refs += code && (mode >> 2) == (uint64_t)(code - codes) / 4 + 1;
        if ((mode & 3) == 1)
        {
            const unsigned char *payload = buf + chunks[ii].payload;
            uint64_t ref, ssi_len = uleb(&pp);
            pp += ssi_len;
            ref = uleb(&pp);
            code_refs += !memcmp(payload + 4, "C2W", 3) && ref == 0;
            strength_refs += !memcmp(payload + 4, "S2W", 3) && ref == 4;
            if (!memcmp(payload + 4, "D2W", 3) && ref == 2)
            {
                dopp_refs++;
                long_chains += !memcmp(payload, "G01", 3);
            }
        }
    }
    ok(kinds[1] > 0, "value predictors used (%d chunks)", kinds[1]);
    ok(kinds[2] > 0, "rate predictors used (%d chunks)", kinds[2]);
    ok(code_refs > 0, "C2W predicted from C1C (%d chunks)", code_refs);
    ok(dopp_refs == N_SATS - 1, "D2W predicted from D1C (%d chunks)", dopp_refs);
    ok(strength_refs == N_SATS, "S2W predicted from S1W (%d chunks)",
        strength_refs);
    /* G01's reference phase is L2W, so D1C is predicted from L1C, which is
     * predicted from L2W; D2W from D1C would be a third step. */
    ok(long_chains == 0, "prediction chains are at most two steps");
    ok(ssi_refs > 0, "SSI references used (%d chunks)", ssi_refs);
    ok(self_refs == 0, "no chunk is its own SSI reference (%d are)", self_refs);
    free(buf);
}

static void check_versions(void)
{
    struct rinex_data data;
    unsigned char *buf;
    size_t len;
    int res;

    buf = read_file(raw_path, &len);
    if (!buf)
        BAIL_OUT("cannot read %s", raw_path);
    buf[6] = 3; /* SRNX payload: major, minor, ... */
    write_file(bad_path, buf, len);
    res = srnx_load(bad_path, &data);
    ok(res == 0, "minor version 3 is accepted (%s)", res ? data.error : "ok");
    free_rinex_data(&data);
    buf[5] = 3;
    buf[6] = 0;
    write_file(bad_path, buf, len);
    res = srnx_load(bad_path, &data);
    ok(res != 0, "major version 3 is rejected");
    free_rinex_data(&data);
    free(buf);
}

/* A random value whose magnitude has a random number of bits. */
static uint64_t random_bits(uint64_t *rng)
{
    *rng ^= *rng << 13;
    *rng ^= *rng >> 7;
    *rng ^= *rng << 17;
    return *rng * 0x9E3779B97F4A7C15 >> (*rng >> 32) % 64;
}

/* Checks that struct rnx_predictor's predictions, which avoid division,
 * are the same as those from dividing. */
static void check_predictor_arithmetic(void)
{
    static const uint64_t dens[] = { 1, 2, 3, 120, 299792458, 1575420000,
        RNX_RATIO_MAX_DEN - 1, RNX_RATIO_MAX_DEN, RNX_RATIO_MAX_DEN + 1,
        UINT64_MAX };
    static const int64_t dts[] = { 1, 200000, 10000000, 20000000, 300000000,
        INT64_MAX };
    const int n_dens = sizeof dens / sizeof dens[0];
    const int n_dts = sizeof dts / sizeof dts[0];
    uint64_t rng = 88172645463325252;
    int bad_value = 0, bad_rate = 0, bad_block = 0, n_avail = 0, n_unavail = 0, n_ratio = 0;
    int ii, jj;

    for (ii = 0; ii < 20000; ++ii)
    {
        struct rnx_predictor calc;
        uint64_t den = ii % 3 ? random_bits(&rng) : dens[ii / 3 % n_dens];
        int64_t num = (int64_t)random_bits(&rng);
        int64_t scale = ii % 4 ? 1 : 1 + (int64_t)(random_bits(&rng) % 1000000000);
        int64_t ticks = ii % 2 ? RNX_TICKS_PER_SEC_E7 : RNX_TICKS_PER_SEC_E12;
        int64_t dt = ii % 5 ? dts[ii / 5 % n_dts]
            : (int64_t)(random_bits(&rng) >> 1);

        den += !den;
        dt += !dt;
        if (ii % 7 == 0)
            num = INT64_MIN + ii % 2;
        else if (ii % 2)
            num = -(num >> 1);
        rnx_predictor_init(&calc, num, den, ticks, scale);

        for (jj = 0; jj < 40; ++jj)
        {
            int64_t ref = (int64_t)random_bits(&rng), rb, want = 0, got = 0;
            int want_ok, got_ok;

            /* Aim some values at the points where rounding changes, which
             * are odd multiples of 1/2. */
            if (jj % 4 == 1 && num > 1)
                ref = (int64_t)(((unsigned __int128)den
                    * (random_bits(&rng) >> 32 | 1) / 2) / (uint64_t)num);
            else if (jj == 0)
                ref = INT64_MAX;
            else if (jj == 2)
                ref = -INT64_MAX;
            else if (jj % 2)
                ref = -(ref >> 1);
            if (ref == INT64_MIN)
                ref++;

            want = rnx_rdiv128(rnx_rdiv128((__int128)ref * num, den), scale);
            bad_value += rnx_predict_value(&calc, ref) != want;

            /* Consecutive references are usually close to each other. */
            rb = jj % 3 ? ref / 2 + (int64_t)(random_bits(&rng) >> 24)
                : -(int64_t)(random_bits(&rng) >> 1);
            want_ok = rnx_rate_predict(ref, rb, dt, ticks, num, den, &want);
            if (want_ok)
                want = rnx_rdiv128(want, scale);
            got_ok = rnx_predict_rate(&calc, ref, rb, dt, &got);
            bad_rate += want_ok != got_ok || (want_ok && want != got);
            n_avail += want_ok;
            n_unavail += !want_ok;
        }
        n_ratio += calc.rate_dt == dt;

        /* Blocks of nearby reference values, some with mixed signs. */
        {
            int64_t refs[24], vals[24];
            int64_t base = (int64_t)(random_bits(&rng) >> 2);
            int width = (int)(random_bits(&rng) % 62);
            for (jj = 0; jj < 24; ++jj)
            {
                refs[jj] = base + (int64_t)(random_bits(&rng) >> (63 - width) >> 1);
                if (ii % 4 >= 2)
                    refs[jj] = -refs[jj];
                if (ii % 16 == 5 && jj % 2)
                    refs[jj] = -refs[jj];
                vals[jj] = jj;
            }
            if (rnx_predict_values(&calc, vals, refs, 24) != 24)
                bad_block++;
            for (jj = 0; jj < 24; ++jj)
                bad_block += (uint64_t)vals[jj] - jj != (uint64_t)rnx_rdiv128(
                    rnx_rdiv128((__int128)refs[jj] * num, den), scale);
            refs[ii % 24] = INT64_MIN;
            bad_block += rnx_predict_values(&calc, vals, refs, 24) != ii % 24;
        }
    }
    ok(bad_value == 0, "value predictions match division (%d differ)", bad_value);
    ok(bad_block == 0, "block predictions match division (%d differ)", bad_block);
    ok(bad_rate == 0 && n_avail > 1000 && n_unavail > 1000 && n_ratio > 1000,
        "rate predictions match division (%d differ; %d available, %d not; %d ratios)",
        bad_rate, n_avail, n_unavail, n_ratio);
}

/* Checks rnx_rational_value()'s rounding of ties. */
static void check_rational_value(void)
{
    static const struct rnx_rational away = { 125, 2, 0 }, even = { 125, 2, 1 };
    static const struct rnx_rational thirds = { 1000, 6, 1 };

    ok(rnx_rational_value(&away, 1) == 63 && rnx_rational_value(&away, 3) == 188
        && rnx_rational_value(&away, -1) == -63
        && rnx_rational_value(&away, 2) == 125, "ties away from zero");
    ok(rnx_rational_value(&even, 1) == 62 && rnx_rational_value(&even, 3) == 188
        && rnx_rational_value(&even, -1) == -62
        && rnx_rational_value(&even, 2) == 125, "ties to even");
    ok(rnx_rational_value(&thirds, 1) == 167 && rnx_rational_value(&thirds, 2) == 333
        && rnx_rational_value(&thirds, 3) == 500, "steps of 1/6");
}

/* Checks that the tables for SOC3 tokens are complete, and that
 * every state can follow each token. */
static void check_tables(void)
{
    const uint32_t (*tables)[RNX_TANS_SIZE] = rnx_tans_tables();
    int table, ii, bad_sums = 0, bad_states = 0;

    for (table = 0; table < RNX_TANS_TABLES; ++table)
    {
        int sum = 0, reach[256] = { 0 };

        for (ii = 0; ii < RNX_TANS_TOKENS; ++ii)
            sum += rnx_tans_freq[table][ii];
        bad_sums += sum != RNX_TANS_SIZE;
        for (ii = 0; ii < RNX_TANS_SIZE; ++ii)
        {
            uint32_t ee = tables[table][ii];
            if (RNX_TANS_NEXT(ee) + (1u << RNX_TANS_BITS(ee)) > RNX_TANS_SIZE)
                bad_states++;
            reach[RNX_TANS_BASE(ee)] += 1 << RNX_TANS_BITS(ee);
        }
        for (ii = 0; ii < 256; ++ii)
            bad_states += reach[ii] != 0 && reach[ii] != RNX_TANS_SIZE;
    }
    ok(bad_sums == 0, "token tables have %d states each", RNX_TANS_SIZE);
    ok(bad_states == 0, "token tables reach every state from every token");
}

/* Mutates SOC2 payload bytes; loading must fail or succeed, never crash. */
static void fuzz_soc2(int iterations)
{
    struct chunk_info chunks[64];
    unsigned char *orig, *buf;
    unsigned rng = 12345;
    size_t len;
    int n, ii, failures = 0;

    orig = read_file(raw_path, &len);
    buf = malloc(len);
    if (!orig || !buf)
        BAIL_OUT("cannot read %s", raw_path);
    n = list_chunks(orig, len, "SOC2", chunks, 64);
    for (ii = 0; ii < iterations; ++ii)
    {
        const struct chunk_info *ch;
        struct rinex_data data;
        int flips, jj;

        memcpy(buf, orig, len);
        rng = rng * 1103515245u + 12345u;
        ch = &chunks[(rng >> 8) % (unsigned)n];
        flips = 1 + (int)((rng >> 4) % 3u);
        for (jj = 0; jj < flips; ++jj)
        {
            rng = rng * 1103515245u + 12345u;
            buf[ch->payload + 8 + (rng >> 8) % (ch->length - 8)] ^=
                (unsigned char)(1u << ((rng >> 3) & 7));
        }
        write_file(bad_path, buf, len);
        if (srnx_load(bad_path, &data))
            failures++;
        free_rinex_data(&data);
    }
    ok(1, "survived %d SOC2 mutations (%d rejected)", iterations, failures);
    free(orig);
    free(buf);
}

/* Checks that \a raw_path loads like \a text after its SDIR offset is
 * removed, so that the reader has to search for each satellite. */
static void check_without_sdir(const struct rinex_data *text, const char *what)
{
    struct rinex_data data;
    unsigned char *buf;
    size_t len;
    int res;

    buf = read_file(raw_path, &len);
    if (!buf)
        BAIL_OUT("cannot read %s", raw_path);
    memset(buf + 9, 0, 12); /* the SRNX payload after the digest types */
    write_file(bad_path, buf, len);
    res = srnx_load(bad_path, &data);
    ok(res == 0 && same_data(text, &data), "%s: loads without SDIR (%s)",
        what, res ? data.error : "ok");
    free_rinex_data(&data);
    free(buf);
}

int main(void)
{
    struct rinex_data text, soc2, socd;
    const char *err;
    int res;

    check_predictor_arithmetic();
    write_rinex();
    err = rinex_load_file(rnx_path, &text);
    ok(err == NULL, "load synthetic RINEX (%s)", err ? err : "ok");
    if (err)
        BAIL_OUT("synthetic RINEX did not load");

    ok(convert("", soc2_path) == 0, "convert to SOC2");
    ok(convert("--socd", socd_path) == 0, "convert to SOCD with --socd");
    ok(convert("--chunk-digest=0 --file-digest=0", raw_path) == 0,
        "convert to SOC2 without digests");

    res = srnx_load(soc2_path, &soc2);
    ok(res == 0, "load SOC2 file (%s)", res ? soc2.error : "ok");
    ok(res == 0 && same_data(&text, &soc2), "SOC2 values, LLIs and SSIs match the text");
    res = srnx_load(socd_path, &socd);
    ok(res == 0, "load SOCD file (%s)", res ? socd.error : "ok");
    ok(res == 0 && same_data(&text, &socd), "SOCD values, LLIs and SSIs match the text");
    free_rinex_data(&soc2);
    free_rinex_data(&socd);

    /* The streaming SRNX parser must agree with the text. */
    {
        struct rinex_stream *stream = rinex_mmap_stream(soc2_path);
        struct rinex_data streamed;
        err = stream ? rinex_load(stream, &streamed) : "no stream";
        ok(err == NULL && same_data(&text, &streamed),
            "streaming parser reads SOC2 like the text (%s)", err ? err : "ok");
        if (!err)
            free_rinex_data(&streamed);
        if (stream)
            stream->destroy(stream);
    }

    check_modes();
    check_versions();
    check_without_sdir(&text, "SATE");
    fuzz_soc2(3000);
    check_rational_value();
    check_tables();

    free_rinex_data(&text);
    remove(rnx_path);
    remove(soc2_path);
    remove(socd_path);
    remove(raw_path);
    remove(bad_path);
    done_testing();
    return exit_status();
}
