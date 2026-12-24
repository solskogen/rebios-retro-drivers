/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hdant4_ioctl.h - Shared IOCTL ABI, DMA ring buffer math, Q15 software gain,
 *                  and HDMI-safe integer-only PCM resampler for Windows NT 4.0
 *                  Intel HD Audio (hdant4.sys <-> hdant4.dll <-> host tests).
 *
 * Pure freestanding C (stdint.h + stddef.h only): zero FPU, zero 64-bit division.
 */
#ifndef HDANT4_IOCTL_H
#define HDANT4_IOCTL_H

#include <stdint.h>
#include <stddef.h>

/* Device names */
#define HDANT4_NT_DEVICE_NAME   L"\\Device\\HdaNt4"
#define HDANT4_DOS_DEVICE_NAME  L"\\DosDevices\\HdaNt4"
#define HDANT4_WIN32_PATH       "\\\\.\\HdaNt4"

/* DMA geometry */
#define HDANT4_BDL_FRAGS        8u
#define HDANT4_DMA_BUF_SIZE     32768u /* 8 x 4096 B (~21.3 ms/frag @ 48k/16/2ch) */
#define HDANT4_MAX_IO_CHUNK     8192u
#define HDANT4_DMA_LEAD_BYTES   256u   /* FIFO prefetch safety margin after idle underrun */

/* IOCTL definitions: FILE_DEVICE_SOUND (0x1D), METHOD_BUFFERED (0), FILE_ANY_ACCESS (0) */
#define HDANT4_CTL_CODE(fn) \
    ((uint32_t)((0x0000001Du << 16) | (((uint32_t)(fn) & 0xFFFu) << 2)))

#define IOCTL_HDANT4_GET_CAPS       HDANT4_CTL_CODE(0x800u)
#define IOCTL_HDANT4_OUT_OPEN       HDANT4_CTL_CODE(0x801u)
#define IOCTL_HDANT4_OUT_CLOSE      HDANT4_CTL_CODE(0x802u)
#define IOCTL_HDANT4_OUT_START      HDANT4_CTL_CODE(0x803u)
#define IOCTL_HDANT4_OUT_STOP       HDANT4_CTL_CODE(0x804u)
#define IOCTL_HDANT4_OUT_PAUSE      HDANT4_CTL_CODE(0x805u)
#define IOCTL_HDANT4_OUT_RESET      HDANT4_CTL_CODE(0x806u)
#define IOCTL_HDANT4_OUT_WRITE      HDANT4_CTL_CODE(0x807u)
#define IOCTL_HDANT4_OUT_GET_STATUS HDANT4_CTL_CODE(0x808u)

#define IOCTL_HDANT4_IN_OPEN        HDANT4_CTL_CODE(0x810u)
#define IOCTL_HDANT4_IN_CLOSE       HDANT4_CTL_CODE(0x811u)
#define IOCTL_HDANT4_IN_START       HDANT4_CTL_CODE(0x812u)
#define IOCTL_HDANT4_IN_STOP        HDANT4_CTL_CODE(0x813u)
#define IOCTL_HDANT4_IN_RESET       HDANT4_CTL_CODE(0x814u)
#define IOCTL_HDANT4_IN_READ        HDANT4_CTL_CODE(0x815u)
#define IOCTL_HDANT4_IN_GET_STATUS  HDANT4_CTL_CODE(0x816u)

#define IOCTL_HDANT4_GET_MIXER      HDANT4_CTL_CODE(0x820u)
#define IOCTL_HDANT4_SET_MIXER      HDANT4_CTL_CODE(0x821u)
#define IOCTL_HDANT4_DIAG           HDANT4_CTL_CODE(0x830u)

#define HDANT4_ABI_VERSION          1u

#define HDANT4_CAP_PLAYBACK         (1u << 0)
#define HDANT4_CAP_CAPTURE          (1u << 1)
#define HDANT4_CAP_ANALOG           (1u << 2)
#define HDANT4_CAP_HDMI             (1u << 3)

typedef struct hdant4_caps {
    uint32_t version;
    uint32_t flags;
    uint32_t codec_vid;
    uint32_t hdmi_vid;
    uint32_t dma_buf_size;
} hdant4_caps_t;

typedef struct hdant4_stream_fmt {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
} hdant4_stream_fmt_t;

typedef struct hdant4_write_reply {
    uint32_t written;
    uint32_t free_bytes;
    uint32_t buffered_bytes;
    uint32_t played_lo;
    uint32_t played_hi;
} hdant4_write_reply_t;

/* IOCTL_HDANT4_DIAG: the user-mode MIDI driver publishes its counters (DiagMidi*). */
typedef struct hdant4_diag {
    uint32_t v[8];
} hdant4_diag_t;

/* IOCTL_HDANT4_OUT_OPEN reply: the hardware rate every mixed stream runs at. */
typedef struct hdant4_open_reply {
    uint32_t hw_rate;
} hdant4_open_reply_t;

typedef struct hdant4_status {
    uint32_t running;
    uint32_t paused;
    uint32_t lpib;
    uint32_t buffered_bytes;
    uint32_t free_bytes;
    uint32_t played_lo;
    uint32_t played_hi;
    uint32_t written_lo;
    uint32_t written_hi;
    uint32_t underruns;
} hdant4_status_t;

#define HDANT4_MIXER_SET_OUT_VOL    (1u << 0)
#define HDANT4_MIXER_SET_OUT_MUTE   (1u << 1)
#define HDANT4_MIXER_SET_IN_VOL     (1u << 2)
#define HDANT4_MIXER_SET_IN_MUTE    (1u << 3)

typedef struct hdant4_mixer {
    uint32_t mask;      /* Bitmask of HDANT4_MIXER_SET_* on SET_MIXER */
    uint16_t out_vol_l; /* 0x0000..0xFFFF */
    uint16_t out_vol_r; /* 0x0000..0xFFFF */
    uint16_t in_vol_l;  /* 0x0000..0xFFFF */
    uint16_t in_vol_r;  /* 0x0000..0xFFFF */
    uint8_t  out_mute;  /* 0 or 1 */
    uint8_t  in_mute;   /* 0 or 1 */
    uint16_t reserved;
} hdant4_mixer_t;

/* =========================================================================
 * Pure-C Q15 Software Volume & Silence Helpers
 * ========================================================================= */
static inline void hdant4_fill_silence(uint8_t *dst, uint32_t bytes, uint16_t bits) {
    uint8_t val = (bits == 8u) ? 0x80u : 0x00u;
    uint32_t i;
    for (i = 0; i < bytes; i++) {
        dst[i] = val;
    }
}

static inline void hdant4_copy_with_gain(
    uint8_t *dst, const uint8_t *src, uint32_t bytes,
    uint16_t bits, uint16_t channels,
    int32_t gain_l, int32_t gain_r, uint8_t mute)
{
    uint32_t i;
    if (!dst || !src || bytes == 0u)
        return;

    if (mute != 0u || (gain_l <= 0 && gain_r <= 0)) {
        hdant4_fill_silence(dst, bytes, bits);
        return;
    }

    if (gain_l >= 32768 && gain_r >= 32768) {
        for (i = 0; i < bytes; i++) {
            dst[i] = src[i];
        }
        return;
    }

    if (bits == 16u && (bytes & 1u) == 0u) {
        uint32_t samples = bytes >> 1;
        const int16_t *s16 = (const int16_t *)(const void *)src;
        int16_t *d16 = (int16_t *)(void *)dst;
        if (channels == 2u) {
            for (i = 0; i + 1u < samples; i += 2u) {
                int32_t vl = ((int32_t)s16[i] * gain_l + 16384) >> 15;
                int32_t vr = ((int32_t)s16[i + 1u] * gain_r + 16384) >> 15;
                if (vl > 32767) vl = 32767; else if (vl < -32768) vl = -32768;
                if (vr > 32767) vr = 32767; else if (vr < -32768) vr = -32768;
                d16[i] = (int16_t)vl;
                d16[i + 1u] = (int16_t)vr;
            }
            if (i < samples) {
                int32_t vl = ((int32_t)s16[i] * gain_l + 16384) >> 15;
                if (vl > 32767) vl = 32767; else if (vl < -32768) vl = -32768;
                d16[i] = (int16_t)vl;
            }
            return;
        }
        {
            int32_t gm = (gain_l + gain_r) >> 1;
            for (i = 0; i < samples; i++) {
                int32_t v = ((int32_t)s16[i] * gm + 16384) >> 15;
                if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
                d16[i] = (int16_t)v;
            }
            return;
        }
    }

    if (bits == 8u) {
        if (channels == 2u) {
            for (i = 0; i < bytes; i++) {
                int32_t g = (i & 1u) ? gain_r : gain_l;
                int32_t s = (int32_t)src[i] - 128;
                int32_t v = ((s * g + 16384) >> 15) + 128;
                if (v < 0) v = 0; else if (v > 255) v = 255;
                dst[i] = (uint8_t)v;
            }
            return;
        }
        {
            int32_t gm = (gain_l + gain_r) >> 1;
            for (i = 0; i < bytes; i++) {
                int32_t s = (int32_t)src[i] - 128;
                int32_t v = ((s * gm + 16384) >> 15) + 128;
                if (v < 0) v = 0; else if (v > 255) v = 255;
                dst[i] = (uint8_t)v;
            }
            return;
        }
    }

    for (i = 0; i < bytes; i++) {
        dst[i] = src[i];
    }
}

/* =========================================================================
 * WinMM 16-bit Volume (0x0000..0xFFFF) <-> KS dB (1/65536 dB) Conversion
 * ========================================================================= */
static inline int32_t hdant4_vol16_to_ks_db(uint16_t vol16, int32_t min_db, int32_t max_db) {
    uint32_t range_q8;
    uint32_t scaled_q8;
    if (max_db <= min_db || vol16 == 0u)
        return min_db;
    if (vol16 >= 0xFFFFu)
        return max_db;
    range_q8 = (uint32_t)(max_db - min_db) >> 8;
    scaled_q8 = ((uint32_t)vol16 * range_q8 + 32767u) / 65535u;
    return min_db + (int32_t)(scaled_q8 << 8);
}

static inline uint16_t hdant4_ks_db_to_vol16(int32_t db_val, int32_t min_db, int32_t max_db) {
    uint32_t num_q8, den_q8, v;
    if (max_db <= min_db || db_val <= min_db)
        return 0u;
    if (db_val >= max_db)
        return 0xFFFFu;
    num_q8 = (uint32_t)(db_val - min_db) >> 8;
    den_q8 = (uint32_t)(max_db - min_db) >> 8;
    if (den_q8 == 0u)
        return 0xFFFFu;
    v = (num_q8 * 65535u + (den_q8 >> 1)) / den_q8;
    return (v > 0xFFFFu) ? 0xFFFFu : (uint16_t)v;
}

/* =========================================================================
 * Deterministic Circular DMA Ring Buffer Logic (Playback & Capture)
 * ========================================================================= */
typedef struct hdant4_ring {
    uint32_t buf_size;
    uint32_t frame_bytes;
    uint32_t last_lpib;
    uint32_t sw_pos;
    uint32_t buffered;
    uint32_t skip_hw_bytes; /* Lead-in silence bytes not counted in total_hw_bytes */
    uint64_t total_hw_bytes;
    uint64_t total_sw_bytes;
    uint32_t underruns;
    uint16_t bits;
    uint16_t channels;
} hdant4_ring_t;

static inline void hdant4_ring_init(
    hdant4_ring_t *r, uint8_t *dma_buf, uint32_t buf_size,
    uint16_t bits, uint16_t channels)
{
    uint32_t fb = (uint32_t)channels * (uint32_t)(bits >> 3);
    if (fb == 0u) fb = 4u;
    r->buf_size       = buf_size;
    r->frame_bytes    = fb;
    r->last_lpib      = 0u;
    r->sw_pos         = 0u;
    r->buffered       = 0u;
    r->skip_hw_bytes  = 0u;
    r->total_hw_bytes = 0u;
    r->total_sw_bytes = 0u;
    r->underruns      = 0u;
    r->bits           = bits;
    r->channels       = channels;
    if (dma_buf && buf_size > 0u) {
        hdant4_fill_silence(dma_buf, buf_size, bits);
    }
}

static inline void hdant4_ring_silence_range(
    uint8_t *dma_buf, uint32_t buf_size, uint32_t start, uint32_t len, uint16_t bits)
{
    if (!dma_buf || buf_size == 0u || len == 0u)
        return;
    if (len >= buf_size) {
        hdant4_fill_silence(dma_buf, buf_size, bits);
        return;
    }
    start %= buf_size;
    if (start + len <= buf_size) {
        hdant4_fill_silence(dma_buf + start, len, bits);
    } else {
        uint32_t first = buf_size - start;
        hdant4_fill_silence(dma_buf + start, first, bits);
        hdant4_fill_silence(dma_buf, len - first, bits);
    }
}

static inline uint32_t hdant4_ring_lpib_delta(uint32_t buf_size, uint32_t prev_lpib, uint32_t cur_lpib) {
    if (buf_size == 0u)
        return 0u;
    if (cur_lpib >= buf_size)
        cur_lpib %= buf_size;
    if (prev_lpib >= buf_size)
        prev_lpib %= buf_size;
    return (cur_lpib >= prev_lpib) ? (cur_lpib - prev_lpib)
                                   : (buf_size - prev_lpib + cur_lpib);
}

static inline uint32_t hdant4_ring_out_free(const hdant4_ring_t *r) {
    /* Leave one frame_bytes guard so sw_pos never aliases last_lpib when full */
    uint32_t cap;
    if (!r || r->buf_size <= r->frame_bytes)
        return 0u;
    cap = r->buf_size - r->frame_bytes;
    if (r->buffered >= cap)
        return 0u;
    return ((cap - r->buffered) / r->frame_bytes) * r->frame_bytes;
}

static inline void hdant4_ring_out_advance(hdant4_ring_t *r, uint8_t *dma_buf, uint32_t cur_lpib) {
    uint32_t delta, consume, skip, real_played;
    if (!r || r->buf_size == 0u)
        return;
    if (cur_lpib >= r->buf_size)
        cur_lpib %= r->buf_size;

    delta = hdant4_ring_lpib_delta(r->buf_size, r->last_lpib, cur_lpib);
    if (delta == 0u)
        return;

    if (delta <= r->buffered) {
        consume = delta;
        hdant4_ring_silence_range(dma_buf, r->buf_size, r->last_lpib, consume, r->bits);
        r->buffered -= consume;
    } else {
        /* Underrun: clear consumed audio region and sync sw_pos to cur_lpib */
        consume = r->buffered;
        if (consume > 0u) {
            r->underruns++;
            hdant4_ring_silence_range(dma_buf, r->buf_size, r->last_lpib, consume, r->bits);
        }
        r->buffered = 0u;
        r->sw_pos = cur_lpib;
    }

    skip = (consume < r->skip_hw_bytes) ? consume : r->skip_hw_bytes;
    r->skip_hw_bytes -= skip;
    real_played = consume - skip;
    r->total_hw_bytes += (uint64_t)real_played;
    r->last_lpib = cur_lpib;
}

static inline uint32_t hdant4_ring_out_write(
    hdant4_ring_t *r, uint8_t *dma_buf, const uint8_t *src, uint32_t bytes,
    uint8_t is_running, int32_t gain_l, int32_t gain_r, uint8_t mute)
{
    uint32_t avail, to_write, first;
    if (!r || !dma_buf || !src || bytes == 0u || r->buf_size == 0u)
        return 0u;

    /* If DMA is already running after an idle underrun, add a small silence lead-in
     * ahead of last_lpib so the HDA FIFO prefetch doesn't clip the first samples. */
    if (is_running && r->buffered == 0u && r->buf_size > HDANT4_DMA_LEAD_BYTES * 2u) {
        uint32_t lead = (HDANT4_DMA_LEAD_BYTES / r->frame_bytes) * r->frame_bytes;
        if (lead > 0u) {
            hdant4_ring_silence_range(dma_buf, r->buf_size, r->sw_pos, lead, r->bits);
            r->sw_pos = (r->sw_pos + lead) % r->buf_size;
            r->buffered += lead;
            r->skip_hw_bytes += lead;
        }
    }

    avail = hdant4_ring_out_free(r);
    to_write = (bytes < avail) ? bytes : avail;
    to_write = (to_write / r->frame_bytes) * r->frame_bytes;
    if (to_write == 0u)
        return 0u;

    first = r->buf_size - r->sw_pos;
    if (first >= to_write) {
        hdant4_copy_with_gain(dma_buf + r->sw_pos, src, to_write,
                              r->bits, r->channels, gain_l, gain_r, mute);
    } else {
        /* Keep stereo L/R phase aligned across ring wrap (buf_size is multiple of frame_bytes) */
        hdant4_copy_with_gain(dma_buf + r->sw_pos, src, first,
                              r->bits, r->channels, gain_l, gain_r, mute);
        hdant4_copy_with_gain(dma_buf, src + first, to_write - first,
                              r->bits, r->channels, gain_l, gain_r, mute);
    }

    r->sw_pos = (r->sw_pos + to_write) % r->buf_size;
    r->buffered += to_write;
    r->total_sw_bytes += (uint64_t)to_write;
    return to_write;
}

static inline void hdant4_ring_in_advance(hdant4_ring_t *r, uint32_t cur_lpib) {
    uint32_t delta;
    if (!r || r->buf_size == 0u)
        return;
    if (cur_lpib >= r->buf_size)
        cur_lpib %= r->buf_size;

    delta = hdant4_ring_lpib_delta(r->buf_size, r->last_lpib, cur_lpib);
    if (delta == 0u)
        return;

    r->last_lpib = cur_lpib;
    r->total_hw_bytes += (uint64_t)delta;
    if (r->buffered + delta > r->buf_size) {
        /* Overrun: keep the newest buf_size bytes ending at cur_lpib */
        r->underruns++;
        r->buffered = r->buf_size;
        r->sw_pos = cur_lpib;
    } else {
        r->buffered += delta;
    }
}

static inline uint32_t hdant4_ring_in_read(
    hdant4_ring_t *r, const uint8_t *dma_buf, uint8_t *dst, uint32_t max_bytes)
{
    uint32_t to_read, first, i;
    if (!r || !dma_buf || !dst || max_bytes == 0u || r->buf_size == 0u)
        return 0u;

    to_read = (max_bytes < r->buffered) ? max_bytes : r->buffered;
    to_read = (to_read / r->frame_bytes) * r->frame_bytes;
    if (to_read == 0u)
        return 0u;

    first = r->buf_size - r->sw_pos;
    if (first >= to_read) {
        for (i = 0; i < to_read; i++) dst[i] = dma_buf[r->sw_pos + i];
    } else {
        for (i = 0; i < first; i++) dst[i] = dma_buf[r->sw_pos + i];
        for (i = 0; i < to_read - first; i++) dst[first + i] = dma_buf[i];
    }

    r->sw_pos = (r->sw_pos + to_read) % r->buf_size;
    r->buffered -= to_read;
    r->total_sw_bytes += (uint64_t)to_read;
    return to_read;
}

/* =========================================================================
 * HDMI-Safe Integer-Only PCM Format Converter & Linear Resampler
 *
 * - Native 44100 / 48000 / 96000 Hz, 16-bit signed Stereo: bit-exact passthrough.
 * - Any other PCM format (8..192 kHz, 8-bit unsigned, mono): automatically
 *   upconverted & linearly resampled to 48000 Hz, 16-bit signed Stereo so
 *   HDMI sinks play NT 4.0 system sounds (11/22 kHz, 8-bit, mono) cleanly.
 * ========================================================================= */
typedef struct hdant4_conv {
    uint32_t in_rate;
    uint32_t out_rate;
    uint16_t in_channels;
    uint16_t in_bits;
    uint16_t in_frame_bytes;
    uint8_t  passthrough;
    uint8_t  started;
    uint32_t phase_num;    /* [0, out_rate): 0 = exact cur; 1..out_rate-1 = lerp(prev, cur) */
    uint32_t need_frames;  /* input frames still required before emitting next output frame */
    int16_t  prev_l;
    int16_t  prev_r;
    int16_t  cur_l;
    int16_t  cur_r;
} hdant4_conv_t;

static inline uint8_t hdant4_format_is_native_hdmi(uint32_t rate, uint16_t channels, uint16_t bits) {
    if (channels == 2u && bits == 16u &&
        (rate == 44100u || rate == 48000u || rate == 96000u)) {
        return 1u;
    }
    return 0u;
}

static inline uint8_t hdant4_format_is_valid_pcm(uint32_t rate, uint16_t channels, uint16_t bits) {
    if (rate < 4000u || rate > 192000u)
        return 0u;
    if (channels != 1u && channels != 2u)
        return 0u;
    if (bits != 8u && bits != 16u)
        return 0u;
    return 1u;
}

static inline void hdant4_conv_reset(hdant4_conv_t *c) {
    if (!c) return;
    c->started     = 0u;
    c->phase_num   = 0u;
    c->need_frames = 1u;
    c->prev_l      = 0;
    c->prev_r      = 0;
    c->cur_l       = 0;
    c->cur_r       = 0;
}

/* Convert to an explicit hardware rate (when other streams already fixed it). */
static inline int hdant4_conv_init_target(
    hdant4_conv_t *c, uint32_t in_rate, uint16_t in_channels, uint16_t in_bits, uint32_t out_rate)
{
    if (!c || !hdant4_format_is_valid_pcm(in_rate, in_channels, in_bits) ||
        (out_rate != 44100u && out_rate != 48000u && out_rate != 96000u))
        return -1;
    c->in_rate        = in_rate;
    c->in_channels    = in_channels;
    c->in_bits        = in_bits;
    c->in_frame_bytes = (uint16_t)(in_channels * (in_bits >> 3));
    c->out_rate       = out_rate;
    c->passthrough    = (in_rate == out_rate && in_channels == 2u && in_bits == 16u) ? 1u : 0u;
    hdant4_conv_reset(c);
    return 0;
}

static inline int hdant4_conv_init(
    hdant4_conv_t *c, uint32_t in_rate, uint16_t in_channels, uint16_t in_bits)
{
    uint32_t out = hdant4_format_is_native_hdmi(in_rate, in_channels, in_bits) ? in_rate : 48000u;
    return hdant4_conv_init_target(c, in_rate, in_channels, in_bits, out);
}

static inline void hdant4_conv_decode_frame(
    const uint8_t *src, uint16_t channels, uint16_t bits, int16_t *out_l, int16_t *out_r)
{
    if (bits == 16u) {
        int16_t l = (int16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
        *out_l = l;
        if (channels == 2u) {
            *out_r = (int16_t)((uint16_t)src[2] | ((uint16_t)src[3] << 8));
        } else {
            *out_r = l;
        }
    } else {
        int16_t l = (int16_t)(((int32_t)src[0] - 128) << 8);
        *out_l = l;
        if (channels == 2u) {
            *out_r = (int16_t)(((int32_t)src[1] - 128) << 8);
        } else {
            *out_r = l;
        }
    }
}

/*
 * Convert up to `in_bytes` of client PCM into up to `out_cap_bytes` of 16-bit
 * stereo hardware PCM. Updates *in_consumed and returns output bytes produced.
 * Stateful across calls so chunk / WAVEHDR boundaries stay phase-continuous.
 */
static inline uint32_t hdant4_conv_process(
    hdant4_conv_t *c,
    const uint8_t *in_buf, uint32_t in_bytes,
    uint8_t *out_buf, uint32_t out_cap_bytes,
    uint32_t *in_consumed)
{
    uint32_t in_frames, out_max_frames, in_idx = 0u, out_idx = 0u;
    int16_t *out16;

    if (in_consumed) *in_consumed = 0u;
    if (!c || !in_buf || !out_buf || c->in_frame_bytes == 0u)
        return 0u;

    if (c->passthrough) {
        uint32_t n = (in_bytes < out_cap_bytes) ? in_bytes : out_cap_bytes;
        uint32_t i;
        n &= ~3u; /* 16-bit stereo = 4 bytes/frame */
        for (i = 0; i < n; i++) out_buf[i] = in_buf[i];
        if (in_consumed) *in_consumed = n;
        return n;
    }

    in_frames = in_bytes / (uint32_t)c->in_frame_bytes;
    out_max_frames = out_cap_bytes >> 2; /* 4 bytes per output frame (16-bit stereo) */
    out16 = (int16_t *)(void *)out_buf;

    while (out_idx < out_max_frames) {
        while (c->need_frames > 0u) {
            int16_t nl, nr;
            if (in_idx >= in_frames) {
                if (in_consumed) *in_consumed = in_idx * (uint32_t)c->in_frame_bytes;
                return out_idx << 2;
            }
            hdant4_conv_decode_frame(in_buf + in_idx * (uint32_t)c->in_frame_bytes,
                                     c->in_channels, c->in_bits, &nl, &nr);
            in_idx++;
            if (!c->started) {
                c->prev_l = nl;
                c->prev_r = nr;
                c->cur_l  = nl;
                c->cur_r  = nr;
                c->started = 1u;
            } else {
                c->prev_l = c->cur_l;
                c->prev_r = c->cur_r;
                c->cur_l  = nl;
                c->cur_r  = nr;
            }
            c->need_frames--;
        }

        if (c->phase_num == 0u) {
            out16[out_idx * 2u]      = c->cur_l;
            out16[out_idx * 2u + 1u] = c->cur_r;
        } else {
            /* alpha_q15 in [0..32767], zero overflow: phase_num < 48000 => <<15 < 1.58e9 */
            int32_t alpha = (int32_t)((c->phase_num << 15) / c->out_rate);
            int32_t l = (int32_t)c->prev_l + ((((int32_t)c->cur_l - (int32_t)c->prev_l) * alpha) >> 15);
            int32_t r = (int32_t)c->prev_r + ((((int32_t)c->cur_r - (int32_t)c->prev_r) * alpha) >> 15);
            if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
            if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
            out16[out_idx * 2u]      = (int16_t)l;
            out16[out_idx * 2u + 1u] = (int16_t)r;
        }
        out_idx++;

        {
            uint32_t cur_int = (c->phase_num == 0u) ? 0u : 1u;
            uint32_t next_tot = c->phase_num + c->in_rate;
            uint32_t next_p = next_tot % c->out_rate;
            uint32_t next_int = (next_tot / c->out_rate) + ((next_p == 0u) ? 0u : 1u);
            c->phase_num = next_p;
            c->need_frames = next_int - cur_int;
        }
    }

    if (in_consumed) *in_consumed = in_idx * (uint32_t)c->in_frame_bytes;
    return out_idx << 2;
}

/* floor(a * b / c) without a 64-bit libcall (shift-subtract division). */
static inline uint32_t hdant4_muldiv_u32(uint32_t a, uint32_t b, uint32_t c) {
    uint64_t n = (uint64_t)a * (uint64_t)b;
    uint64_t q = 0u, r = 0u;
    int i;
    if (c == 0u)
        return 0u;
    for (i = 63; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= c) {
            r -= c;
            q |= (uint64_t)1u << i;
        }
    }
    return (uint32_t)q;
}

/*
 * Convert hardware-played bytes (16-bit stereo @ out_rate) back to client-domain
 * frames: hw_frames * in_rate / out_rate, exact and overflow-free for any rate pair.
 */
static inline uint32_t hdant4_conv_hw_bytes_to_client_frames(
    const hdant4_conv_t *c, uint64_t hw_bytes)
{
    uint32_t hw_frames;
    if (!c || c->out_rate == 0u)
        return 0u;
    hw_frames = (uint32_t)(hw_bytes >> 2);          /* hardware is always 16-bit stereo */
    if (c->passthrough || c->in_rate == c->out_rate)
        return hw_frames;
    return hdant4_muldiv_u32(hw_frames, c->in_rate, c->out_rate);
}

/* =========================================================================
 * Capture-direction converter
 *
 * The hardware always captures 48000 Hz / 16-bit / stereo (the only format
 * every HDA ADC is guaranteed to support). This converts it to the client's
 * rate (4..192 kHz), channel count (1/2) and bit depth (8/16).
 *
 * Decimation by 2x or more first runs a boxcar (moving-average) prefilter
 * over N = 48000 / out_rate input frames to tame aliasing, then linearly
 * interpolates with the same phase accumulator as the playback converter.
 * ========================================================================= */
#define HDANT4_CAP_HW_RATE   48000u
#define HDANT4_CAP_BOX_MAX   16u

typedef struct hdant4_capconv {
    uint32_t out_rate;
    uint16_t out_channels;
    uint16_t out_bits;
    uint16_t out_frame_bytes;
    uint8_t  passthrough;
    uint8_t  started;
    uint32_t phase_num;
    uint32_t need_frames;
    int16_t  prev_l, prev_r, cur_l, cur_r;
    uint32_t box_n;
    uint32_t box_pos;
    int32_t  sum_l, sum_r;
    int16_t  box_l[HDANT4_CAP_BOX_MAX];
    int16_t  box_r[HDANT4_CAP_BOX_MAX];
} hdant4_capconv_t;

static inline void hdant4_capconv_reset(hdant4_capconv_t *c) {
    uint32_t i;
    if (!c) return;
    c->started     = 0u;
    c->phase_num   = 0u;
    c->need_frames = 1u;
    c->prev_l = c->prev_r = c->cur_l = c->cur_r = 0;
    c->box_pos = 0u;
    c->sum_l = c->sum_r = 0;
    for (i = 0; i < HDANT4_CAP_BOX_MAX; i++) {
        c->box_l[i] = 0;
        c->box_r[i] = 0;
    }
}

static inline int hdant4_capconv_init(
    hdant4_capconv_t *c, uint32_t out_rate, uint16_t out_channels, uint16_t out_bits)
{
    if (!c || !hdant4_format_is_valid_pcm(out_rate, out_channels, out_bits))
        return -1;
    c->out_rate        = out_rate;
    c->out_channels    = out_channels;
    c->out_bits        = out_bits;
    c->out_frame_bytes = (uint16_t)(out_channels * (out_bits >> 3));
    c->passthrough     = (out_rate == HDANT4_CAP_HW_RATE && out_channels == 2u && out_bits == 16u) ? 1u : 0u;
    c->box_n           = (out_rate >= HDANT4_CAP_HW_RATE) ? 1u : (HDANT4_CAP_HW_RATE / out_rate);
    if (c->box_n < 1u) c->box_n = 1u;
    if (c->box_n > HDANT4_CAP_BOX_MAX) c->box_n = HDANT4_CAP_BOX_MAX;
    hdant4_capconv_reset(c);
    return 0;
}

static inline void hdant4_capconv_encode(
    uint8_t *dst, int16_t l, int16_t r, uint16_t channels, uint16_t bits)
{
    if (channels == 1u) {
        int32_t m = ((int32_t)l + (int32_t)r) >> 1;
        if (bits == 16u) {
            dst[0] = (uint8_t)((uint32_t)m & 0xFFu);
            dst[1] = (uint8_t)(((uint32_t)m >> 8) & 0xFFu);
        } else {
            dst[0] = (uint8_t)((m >> 8) + 128);
        }
    } else if (bits == 16u) {
        dst[0] = (uint8_t)((uint32_t)(int32_t)l & 0xFFu);
        dst[1] = (uint8_t)(((uint32_t)(int32_t)l >> 8) & 0xFFu);
        dst[2] = (uint8_t)((uint32_t)(int32_t)r & 0xFFu);
        dst[3] = (uint8_t)(((uint32_t)(int32_t)r >> 8) & 0xFFu);
    } else {
        dst[0] = (uint8_t)(((int32_t)l >> 8) + 128);
        dst[1] = (uint8_t)(((int32_t)r >> 8) + 128);
    }
}

/*
 * Convert 48 kHz / 16-bit / stereo hardware bytes to the client format.
 * Returns output bytes produced; *in_consumed receives input bytes used.
 * Stateful, so input may be split at any 4-byte frame boundary.
 */
static inline uint32_t hdant4_capconv_process(
    hdant4_capconv_t *c,
    const uint8_t *in_buf, uint32_t in_bytes,
    uint8_t *out_buf, uint32_t out_cap_bytes,
    uint32_t *in_consumed)
{
    uint32_t in_frames, out_max, in_idx = 0u, out_idx = 0u, i;

    if (in_consumed) *in_consumed = 0u;
    if (!c || !in_buf || !out_buf || c->out_frame_bytes == 0u)
        return 0u;

    if (c->passthrough) {
        uint32_t n = (in_bytes < out_cap_bytes) ? in_bytes : out_cap_bytes;
        n &= ~3u;
        for (i = 0; i < n; i++) out_buf[i] = in_buf[i];
        if (in_consumed) *in_consumed = n;
        return n;
    }

    in_frames = in_bytes >> 2;
    out_max   = out_cap_bytes / (uint32_t)c->out_frame_bytes;

    while (out_idx < out_max) {
        while (c->need_frames > 0u) {
            const uint8_t *p;
            int16_t nl, nr;
            if (in_idx >= in_frames) {
                if (in_consumed) *in_consumed = in_idx << 2;
                return out_idx * (uint32_t)c->out_frame_bytes;
            }
            p = in_buf + (in_idx << 2);
            nl = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            nr = (int16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
            in_idx++;

            if (c->box_n > 1u) {
                c->sum_l += (int32_t)nl - (int32_t)c->box_l[c->box_pos];
                c->sum_r += (int32_t)nr - (int32_t)c->box_r[c->box_pos];
                c->box_l[c->box_pos] = nl;
                c->box_r[c->box_pos] = nr;
                c->box_pos = (c->box_pos + 1u) % c->box_n;
                nl = (int16_t)(c->sum_l / (int32_t)c->box_n);
                nr = (int16_t)(c->sum_r / (int32_t)c->box_n);
            }

            if (!c->started) {
                c->prev_l = c->cur_l = nl;
                c->prev_r = c->cur_r = nr;
                c->started = 1u;
            } else {
                c->prev_l = c->cur_l;
                c->prev_r = c->cur_r;
                c->cur_l  = nl;
                c->cur_r  = nr;
            }
            c->need_frames--;
        }

        {
            int16_t ol, orr;
            if (c->phase_num == 0u) {
                ol  = c->cur_l;
                orr = c->cur_r;
            } else {
                int32_t alpha = (int32_t)((c->phase_num << 15) / c->out_rate);
                int32_t l = (int32_t)c->prev_l + ((((int32_t)c->cur_l - (int32_t)c->prev_l) * alpha) >> 15);
                int32_t r = (int32_t)c->prev_r + ((((int32_t)c->cur_r - (int32_t)c->prev_r) * alpha) >> 15);
                if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
                if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
                ol  = (int16_t)l;
                orr = (int16_t)r;
            }
            hdant4_capconv_encode(out_buf + out_idx * (uint32_t)c->out_frame_bytes,
                                  ol, orr, c->out_channels, c->out_bits);
            out_idx++;
        }

        {
            uint32_t cur_int  = (c->phase_num == 0u) ? 0u : 1u;
            uint32_t next_tot = c->phase_num + HDANT4_CAP_HW_RATE;
            uint32_t next_p   = next_tot % c->out_rate;
            uint32_t next_int = (next_tot / c->out_rate) + ((next_p == 0u) ? 0u : 1u);
            c->phase_num   = next_p;
            c->need_frames = next_int - cur_int;
        }
    }

    if (in_consumed) *in_consumed = in_idx << 2;
    return out_idx * (uint32_t)c->out_frame_bytes;
}

/* =========================================================================
 * Multi-client output mixing (kernel side)
 *
 * Each open output handle owns a private FIFO. The mixer pulls from every
 * started client, sums with saturation, and tops up the shared DMA ring to
 * HDANT4_MIX_TARGET bytes ahead of the hardware so latency stays low.
 * ========================================================================= */
#define HDANT4_MIX_MAX_CLIENTS  4u
#define HDANT4_CLIENT_FIFO_SIZE 32768u
#define HDANT4_MIX_TARGET       10240u   /* ~53 ms at 48 kHz 16-bit stereo */
#define HDANT4_MIX_SCRATCH      4096u

typedef struct hdant4_fifo {
    uint32_t size;
    uint32_t head;   /* read index */
    uint32_t tail;   /* write index */
    uint32_t count;
} hdant4_fifo_t;

static inline void hdant4_fifo_init(hdant4_fifo_t *f, uint32_t size) {
    f->size = size;
    f->head = 0u;
    f->tail = 0u;
    f->count = 0u;
}

static inline uint32_t hdant4_fifo_free(const hdant4_fifo_t *f) {
    return ((f->size - f->count) / 4u) * 4u;
}

static inline uint32_t hdant4_fifo_write(
    hdant4_fifo_t *f, uint8_t *buf, const uint8_t *src, uint32_t bytes)
{
    uint32_t n = (bytes < hdant4_fifo_free(f)) ? bytes : hdant4_fifo_free(f);
    uint32_t i;
    n &= ~3u;
    for (i = 0; i < n; i++) {
        buf[f->tail] = src[i];
        f->tail++;
        if (f->tail == f->size) f->tail = 0u;
    }
    f->count += n;
    return n;
}

static inline int16_t hdant4_sat_add16(int16_t a, int16_t b) {
    int32_t s = (int32_t)a + (int32_t)b;
    if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
    return (int16_t)s;
}

/* Consume up to `bytes` (frame aligned) from the FIFO, saturating-adding into acc. */
static inline uint32_t hdant4_fifo_mix_into(
    hdant4_fifo_t *f, const uint8_t *buf, uint8_t *acc, uint32_t bytes)
{
    uint32_t n = (bytes < f->count) ? bytes : f->count;
    uint32_t i;
    n &= ~3u;
    for (i = 0; i < n; i += 2u) {
        int16_t s = (int16_t)((uint16_t)buf[f->head] | ((uint16_t)buf[(f->head + 1u == f->size) ? 0u : f->head + 1u] << 8));
        int16_t a = (int16_t)((uint16_t)acc[i] | ((uint16_t)acc[i + 1u] << 8));
        int16_t r = hdant4_sat_add16(a, s);
        acc[i]      = (uint8_t)((uint16_t)r & 0xFFu);
        acc[i + 1u] = (uint8_t)(((uint16_t)r >> 8) & 0xFFu);
        f->head += 2u;
        if (f->head >= f->size) f->head -= f->size;
    }
    f->count -= n;
    return n;
}

/* How many bytes the mixer should produce this step. */
static inline uint32_t hdant4_mix_plan(
    uint32_t ring_buffered, uint32_t ring_free, uint32_t avail_max, uint32_t scratch_cap)
{
    uint32_t n;
    if (ring_buffered >= HDANT4_MIX_TARGET)
        return 0u;
    n = HDANT4_MIX_TARGET - ring_buffered;
    if (n > ring_free)   n = ring_free;
    if (n > avail_max)   n = avail_max;
    if (n > scratch_cap) n = scratch_cap;
    return n & ~3u;
}

/* Client's played bytes: what it handed to the mixer minus what is still queued in DMA. */
static inline uint64_t hdant4_client_played(uint64_t pulled, uint32_t ring_queued) {
    return (pulled > (uint64_t)ring_queued) ? (pulled - (uint64_t)ring_queued) : 0u;
}

#endif /* HDANT4_IOCTL_H */
