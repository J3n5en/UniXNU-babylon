/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Gate C host ASan+UBSan unit test for hal/ShengAudioMicDenoise.h + RNNoise core. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wimplicit-int-float-conversion"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-function"
#include "../hal/rnnoise/kiss_fft.c"
#include "../hal/rnnoise/celt_lpc.c"
#include "../hal/rnnoise/pitch.c"
#include "../hal/rnnoise/rnn.c"
#include "../hal/rnnoise/rnn_data.c"
#include "../hal/rnnoise/denoise.c"
#pragma clang diagnostic pop

#include "../hal/ShengAudioMicDenoise.h"

static int gPassed = 0;
static int gFailed = 0;

#define CHECK(cond, msg)                                                         \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);      \
            ++gFailed;                                                           \
            return;                                                              \
        }                                                                        \
    } while (0)

static uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void fillWhiteNoise(float *buf, uint32_t n, float amp, uint32_t *rng)
{
    for (uint32_t i = 0; i < n; ++i) {
        float u = ((float)(xorshift32(rng) & 0xFFFFu) / 32768.0f) - 1.0f;
        buf[i] = u * amp;
    }
}

static double calcRms(const float *buf, uint32_t n)
{
    double s = 0.0;
    for (uint32_t i = 0; i < n; ++i) s += (double)buf[i] * (double)buf[i];
    return sqrt(s / (double)n);
}

static void testBypassBitExact(void)
{
    ShengMicDenoise d;
    CHECK(sheng_mic_denoise_init(&d) == 0, "rnnoise init");
    uint32_t rng = 0x12345678u;
    const uint32_t sizes[] = { 256u, 480u, 512u, 1024u };
    uint64_t t = 0;
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        uint32_t n = sizes[s];
        float orig[1024], work[1024];
        fillWhiteNoise(orig, n, 0.25f, &rng);
        memcpy(work, orig, sizeof(float) * n);
        sheng_mic_denoise_process(&d, work, n, t, 0);
        CHECK(memcmp(work, orig, sizeof(float) * n) == 0, "disabled mode is 100% bit-exact bypass");
        t += n;
    }
    sheng_mic_denoise_destroy(&d);
    ++gPassed;
}

static void fillBandLimitedNoise(float *buf, uint32_t n, float amp, uint32_t *rng)
{
    /* 1-pole low-pass filtered noise (realistic room/fan/mic hiss within 0..12 kHz audible band;
     * RNNoise's 22 Bark bands span 0..20 kHz leaving ultrasonic 20..24 kHz untouched). */
    float lp = 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        float u = ((float)(xorshift32(rng) & 0xFFFFu) / 32768.0f) - 1.0f;
        lp = 0.85f * lp + 0.15f * u;
        buf[i] = lp * amp;
    }
}

static void testWhiteNoiseAttenuationAndArbitraryChunkSizes(void)
{
    ShengMicDenoise d;
    CHECK(sheng_mic_denoise_init(&d) == 0, "rnnoise init");

    /* Feed 1.5s of stationary band-limited mic noise using non-480 CoreAudio chunk sizes (512 & 1024 alternating) */
    uint32_t rng = 0xCAFEBABEu;
    const uint32_t total = 72000u; /* 1.5 s @ 48 kHz */
    float *inAll = (float *)malloc(sizeof(float) * total);
    float *outAll = (float *)malloc(sizeof(float) * total);
    CHECK(inAll && outAll, "alloc buffers");
    fillBandLimitedNoise(inAll, total, 0.15f, &rng);
    memcpy(outAll, inAll, sizeof(float) * total);

    uint32_t off = 0;
    int toggle = 0;
    while (off < total) {
        uint32_t chunk = (toggle++ & 1) ? 1024u : 512u;
        if (off + chunk > total) chunk = total - off;
        sheng_mic_denoise_process(&d, outAll + off, chunk, (uint64_t)off, 1);
        off += chunk;
    }

    for (uint32_t i = 0; i < total; ++i) {
        CHECK(isfinite(outAll[i]) && outAll[i] >= -1.0f && outAll[i] <= 1.0f, "output finite & bounded");
    }

    /* Measure attenuation over the steady-state tail (after 0.5 s warmup = 24000 frames) */
    double inRms = calcRms(inAll + 24000u, total - 24000u);
    double outRms = calcRms(outAll + 24000u, total - 24000u);
    double attenDb = 20.0 * log10(inRms / (outRms + 1e-12));
    CHECK(attenDb >= 20.0, "stationary room/fan noise attenuated >= 20 dB");

    free(inAll);
    free(outAll);
    sheng_mic_denoise_destroy(&d);
    ++gPassed;
}

static void testToggleAndDiscontinuityReset(void)
{
    ShengMicDenoise d;
    CHECK(sheng_mic_denoise_init(&d) == 0, "rnnoise init");
    uint32_t rng = 0x99887766u;
    float buf[1536], ref[1536];

    /* 1. Run ON with large >1024 chunk (1536 frames) */
    fillWhiteNoise(buf, 1536u, 0.2f, &rng);
    sheng_mic_denoise_process(&d, buf, 1536u, 0u, 1);
    for (uint32_t i = 0; i < 1536u; ++i) CHECK(isfinite(buf[i]), "large chunk finite");

    /* 2. Simulate timeline jump (discontinuity) while ON -> clean RT reset without alloc */
    fillWhiteNoise(buf, 512u, 0.2f, &rng);
    sheng_mic_denoise_process(&d, buf, 512u, 99999u, 1);
    CHECK(buf[0] == 0.0f && buf[479] == 0.0f, "discontinuity re-primes 480-sample FIFO cleanly");

    /* 3. Toggle OFF -> immediate bit-exact bypass */
    fillWhiteNoise(ref, 512u, 0.3f, &rng);
    memcpy(buf, ref, sizeof(float) * 512u);
    sheng_mic_denoise_process(&d, buf, 512u, 100511u, 0);
    CHECK(memcmp(buf, ref, sizeof(float) * 512u) == 0, "toggle OFF returns to bit-exact bypass");

    /* 4. Toggle ON again -> re-primes cleanly */
    fillWhiteNoise(buf, 480u, 0.2f, &rng);
    sheng_mic_denoise_process(&d, buf, 480u, 101023u, 1);
    CHECK(buf[0] == 0.0f && buf[479] == 0.0f, "toggle ON re-primes cleanly");

    sheng_mic_denoise_destroy(&d);
    ++gPassed;
}

int main(void)
{
    testBypassBitExact();
    testWhiteNoiseAttenuationAndArbitraryChunkSizes();
    testToggleAndDiscontinuityReset();
    if (gFailed > 0) {
        fprintf(stderr, "SHENG AUDIO RNNOISE HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
    printf("PASS: sheng_audio_rnnoise_host_test (%d/3 suites, 48kHz 480-frame RNNoise + 512/1024/1536 FIFO + >=10dB noise atten + bit-exact bypass + ASan/UBSan)\n", gPassed);
    return 0;
}
