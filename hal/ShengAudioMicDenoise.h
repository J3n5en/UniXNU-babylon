/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C, lock-free, zero-allocation RT microphone RNNoise denoiser for hal/ShengAudioPlugIn.c.
 *
 * Matches ShengAudio's native 48 kHz mono 480-frame (10 ms) pipeline with zero resampling.
 * Arbitrary CoreAudio I/O buffer sizes (256, 480, 512, 1024, 2048...) are adapted via a fixed
 * static FIFO ring (10 ms priming latency when enabled; 0 ms bit-exact pass-through when disabled).
 */
#ifndef SHENG_AUDIO_MIC_DENOISE_H
#define SHENG_AUDIO_MIC_DENOISE_H

#include <math.h>
#include <stdint.h>
#include <string.h>
#include "rnnoise/rnnoise.h"

#define SHENG_AUDIO_MIC_DENOISE_PROPERTY 0x6d63646eu /* 'mcdn': UInt32 0 (bypass) / 1 (RNNoise ON) */
#define SHENG_RNNOISE_FRAME_SIZE         480u
#define SHENG_RNNOISE_FIFO_CAP           4096u
#define SHENG_RNNOISE_FIFO_MASK          (SHENG_RNNOISE_FIFO_CAP - 1u)
#define SHENG_RNNOISE_CHUNK_MAX          1024u

typedef struct {
    DenoiseState *rnn;
    float         in_buf[SHENG_RNNOISE_FRAME_SIZE];
    uint32_t      in_count;
    float         out_ring[SHENG_RNNOISE_FIFO_CAP];
    uint32_t      out_head;
    uint32_t      out_tail;
    uint32_t      out_count;
    uint64_t      expected_sample_time;
    int           has_stream;
    int           was_enabled;
} ShengMicDenoise;

/* Call ONCE off the RT audio thread (e.g. Initialize). Pre-allocates DenoiseState and warms up
 * RNNoise's internal FFT/DCT tables so the RT I/O thread performs strictly zero heap allocations. */
static inline int sheng_mic_denoise_init(ShengMicDenoise *d)
{
    if (!d) return -1;
    memset(d, 0, sizeof(*d));
    d->rnn = rnnoise_create(NULL);
    if (!d->rnn) return -1;
    float zero_in[SHENG_RNNOISE_FRAME_SIZE];
    float zero_out[SHENG_RNNOISE_FRAME_SIZE];
    memset(zero_in, 0, sizeof(zero_in));
    (void)rnnoise_process_frame(d->rnn, zero_out, zero_in);
    rnnoise_reset_state(d->rnn);
    return 0;
}

static inline void sheng_mic_denoise_destroy(ShengMicDenoise *d)
{
    if (!d) return;
    if (d->rnn) {
        rnnoise_destroy(d->rnn);
        d->rnn = NULL;
    }
    memset(d, 0, sizeof(*d));
}

static inline void sheng_mic_denoise_prime_rt(ShengMicDenoise *d)
{
    d->in_count = 0;
    d->out_head = 0;
    d->out_tail = SHENG_RNNOISE_FRAME_SIZE;
    d->out_count = SHENG_RNNOISE_FRAME_SIZE;
    memset(d->out_ring, 0, sizeof(float) * SHENG_RNNOISE_FRAME_SIZE);
    rnnoise_reset_state(d->rnn);
}

static inline void sheng_mic_denoise_process_chunk_rt(ShengMicDenoise *d, float *buf, uint32_t frames)
{
    for (uint32_t i = 0; i < frames; ++i) {
        float s = buf[i];
        if (!isfinite(s)) s = 0.0f;
        else if (s > 1.0f) s = 1.0f;
        else if (s < -1.0f) s = -1.0f;
        d->in_buf[d->in_count++] = s * 32768.0f;

        if (d->in_count == SHENG_RNNOISE_FRAME_SIZE) {
            float proc[SHENG_RNNOISE_FRAME_SIZE];
            (void)rnnoise_process_frame(d->rnn, proc, d->in_buf);
            d->in_count = 0;
            for (uint32_t k = 0; k < SHENG_RNNOISE_FRAME_SIZE; ++k) {
                float y = proc[k] * (1.0f / 32768.0f);
                if (!isfinite(y)) y = 0.0f;
                else if (y > 1.0f) y = 1.0f;
                else if (y < -1.0f) y = -1.0f;
                if (d->out_count < SHENG_RNNOISE_FIFO_CAP) {
                    d->out_ring[d->out_tail] = y;
                    d->out_tail = (d->out_tail + 1u) & SHENG_RNNOISE_FIFO_MASK;
                    d->out_count++;
                }
            }
        }
    }

    for (uint32_t i = 0; i < frames; ++i) {
        if (d->out_count > 0) {
            buf[i] = d->out_ring[d->out_head];
            d->out_head = (d->out_head + 1u) & SHENG_RNNOISE_FIFO_MASK;
            d->out_count--;
        } else {
            buf[i] = 0.0f;
        }
    }
}

/* RT-safe in-place mono 48 kHz float denoiser.
 *   - enabled == 0: 100% bit-exact pass-through, 0 latency, 0 CPU.
 *   - enabled != 0: 480-sample RNNoise frame processing with fixed 10 ms priming, 0 malloc, 0 locks. */
static inline void sheng_mic_denoise_process(ShengMicDenoise *d, float *buf, uint32_t frames,
                                             uint64_t sample_time, int enabled)
{
    if (!d || !buf || !frames) return;
    if (!enabled || !d->rnn) {
        if (d->was_enabled) {
            d->was_enabled = 0;
            d->in_count = 0;
            d->out_head = 0;
            d->out_tail = 0;
            d->out_count = 0;
            d->has_stream = 0;
        }
        return;
    }

    if (!d->was_enabled || (d->has_stream && sample_time != d->expected_sample_time)) {
        sheng_mic_denoise_prime_rt(d);
        d->was_enabled = 1;
    }
    d->expected_sample_time = sample_time + frames;
    d->has_stream = 1;

    uint32_t off = 0;
    while (off < frames) {
        uint32_t take = frames - off;
        if (take > SHENG_RNNOISE_CHUNK_MAX) take = SHENG_RNNOISE_CHUNK_MAX;
        sheng_mic_denoise_process_chunk_rt(d, buf + off, take);
        off += take;
    }
}

#endif /* SHENG_AUDIO_MIC_DENOISE_H */
