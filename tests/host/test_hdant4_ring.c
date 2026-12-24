/*
 * test_hdant4_ring.c - Host ASan+UBSan tests for NT 4.0 HDA ring buffer,
 *                      Q15 software volume, and HDMI-safe integer resampler.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "hdant4_ioctl.h"

static int g_fails = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        g_fails++; \
    } \
} while (0)

static void test_ring_out_wrap_and_silence(void) {
    uint8_t dma[1024];
    uint8_t src[600];
    hdant4_ring_t r;
    uint32_t i, w;

    for (i = 0; i < sizeof(src); i++) src[i] = (uint8_t)(0x21u + (i & 0x3Fu));

    hdant4_ring_init(&r, dma, sizeof(dma), 16u, 2u);
    CHECK(r.buffered == 0u && hdant4_ring_out_free(&r) == sizeof(dma) - 4u,
          "ring init free space");

    /* Write 600 bytes at offset 0 (not running yet) */
    w = hdant4_ring_out_write(&r, dma, src, 600u, 0u, 32768, 32768, 0u);
    CHECK(w == 600u && r.sw_pos == 600u && r.buffered == 600u, "initial write 600B");
    CHECK(memcmp(dma, src, 600u) == 0, "initial write payload exact");

    /* Advance hardware LPIB to 500 -> [0..500) must be silenced, 100B remain */
    hdant4_ring_out_advance(&r, dma, 500u);
    CHECK(r.buffered == 100u && r.total_hw_bytes == 500u && r.last_lpib == 500u,
          "advance to 500");
    for (i = 0; i < 500u; i++) {
        if (dma[i] != 0u) {
            CHECK(0, "consumed region must be zero-silenced");
            break;
        }
    }

    /* Write another 600 bytes -> wraps past 1024 (424 at [600..1024), 176 at [0..176)) */
    w = hdant4_ring_out_write(&r, dma, src, 600u, 1u, 32768, 32768, 0u);
    CHECK(w == 600u && r.sw_pos == 176u && r.buffered == 700u, "wrapped write 600B");
    CHECK(memcmp(dma + 600u, src, 424u) == 0, "wrap first half matches");
    CHECK(memcmp(dma, src + 424u, 176u) == 0, "wrap second half matches");

    /* Advance LPIB across wrap boundary: 500 -> 100 (delta = 624 <= 700) */
    hdant4_ring_out_advance(&r, dma, 100u);
    CHECK(r.buffered == 76u && r.total_hw_bytes == 1124u && r.underruns == 0u,
          "wrap LPIB advance exact");
    CHECK(dma[600] == 0u && dma[1023] == 0u && dma[0] == 0u && dma[99] == 0u,
          "wrapped consumed region silenced");
    CHECK(dma[100] == src[424u + 100u], "unplayed wrapped data untouched");
}

static void test_ring_out_underrun_and_lead_recovery(void) {
    uint8_t dma[2048];
    uint8_t src[400];
    hdant4_ring_t r;
    uint32_t w;

    memset(src, 0x5Au, sizeof(src));
    hdant4_ring_init(&r, dma, sizeof(dma), 16u, 2u);

    w = hdant4_ring_out_write(&r, dma, src, 400u, 0u, 32768, 32768, 0u);
    CHECK(w == 400u, "write 400B before start");

    /* Hardware advances 600B (> 400B buffered): underrun! */
    hdant4_ring_out_advance(&r, dma, 600u);
    CHECK(r.buffered == 0u && r.total_hw_bytes == 400u && r.underruns == 1u,
          "underrun counts only real audio bytes");
    CHECK(r.sw_pos == 600u, "underrun resyncs sw_pos to LPIB");
    CHECK(dma[0] == 0u && dma[399] == 0u, "underrun silences consumed audio");

    /* Subsequent write while running inserts HDANT4_DMA_LEAD_BYTES silence lead-in */
    w = hdant4_ring_out_write(&r, dma, src, 400u, 1u, 32768, 32768, 0u);
    CHECK(w == 400u && r.skip_hw_bytes == HDANT4_DMA_LEAD_BYTES &&
          r.buffered == 400u + HDANT4_DMA_LEAD_BYTES,
          "lead-in added after idle underrun");
    CHECK(dma[600] == 0u && dma[600 + HDANT4_DMA_LEAD_BYTES - 1u] == 0u,
          "lead-in region is silent");
    CHECK(dma[600 + HDANT4_DMA_LEAD_BYTES] == 0x5Au, "payload starts after lead-in");

    /* Advance past lead-in + half payload (256 + 200 = 456B -> LPIB 1056) */
    hdant4_ring_out_advance(&r, dma, 600u + HDANT4_DMA_LEAD_BYTES + 200u);
    CHECK(r.skip_hw_bytes == 0u && r.total_hw_bytes == 600u && r.buffered == 200u,
          "lead-in excluded from total_hw_bytes");

    /* Advance past rest of payload */
    hdant4_ring_out_advance(&r, dma, 600u + HDANT4_DMA_LEAD_BYTES + 500u);
    CHECK(r.total_hw_bytes == 800u && r.buffered == 0u,
          "exact total_hw_bytes == total_sw_bytes after recovery");
}

static void test_q15_volume_and_vol16_mapping(void) {
    int16_t in16[4] = { 10000, -10000, 32000, -32000 };
    int16_t out16[4];
    uint8_t in8[4] = { 228u, 28u, 128u, 255u };
    uint8_t out8[4];
    int32_t db;
    uint16_t v16;

    /* 16-bit stereo: L = 0.5x (16384), R = 0.25x (8192) */
    hdant4_copy_with_gain((uint8_t *)out16, (const uint8_t *)in16, sizeof(in16),
                          16u, 2u, 16384, 8192, 0u);
    CHECK(out16[0] == 5000 && out16[1] == -2500 &&
          out16[2] == 16000 && out16[3] == -8000,
          "16-bit stereo L/R Q15 scaling");

    /* 16-bit mute -> all zeros */
    hdant4_copy_with_gain((uint8_t *)out16, (const uint8_t *)in16, sizeof(in16),
                          16u, 2u, 32768, 32768, 1u);
    CHECK(out16[0] == 0 && out16[1] == 0 && out16[2] == 0 && out16[3] == 0,
          "16-bit mute produces zero");

    /* 8-bit unsigned stereo: 0.5x pulls toward 128, mute = 0x80 */
    hdant4_copy_with_gain(out8, in8, sizeof(in8), 8u, 2u, 16384, 16384, 0u);
    CHECK(out8[0] == 178u && out8[1] == 78u && out8[2] == 128u,
          "8-bit unsigned Q15 scaling around 128");
    hdant4_copy_with_gain(out8, in8, sizeof(in8), 8u, 2u, 32768, 32768, 1u);
    CHECK(out8[0] == 0x80u && out8[1] == 0x80u && out8[2] == 0x80u && out8[3] == 0x80u,
          "8-bit mute produces 0x80");

    /* WinMM vol16 <-> KS dB endpoints & midpoint on [-64 dB .. 0 dB] */
    CHECK(hdant4_vol16_to_ks_db(0u, -64 * 65536, 0) == -64 * 65536, "vol16 0 -> min_db");
    CHECK(hdant4_vol16_to_ks_db(0xFFFFu, -64 * 65536, 0) == 0, "vol16 0xFFFF -> max_db");
    CHECK(hdant4_ks_db_to_vol16(-64 * 65536, -64 * 65536, 0) == 0u, "min_db -> 0");
    CHECK(hdant4_ks_db_to_vol16(0, -64 * 65536, 0) == 0xFFFFu, "max_db -> 0xFFFF");
    db = hdant4_vol16_to_ks_db(0x8000u, -64 * 65536, 0);
    v16 = hdant4_ks_db_to_vol16(db, -64 * 65536, 0);
    CHECK(v16 >= 0x7FF0u && v16 <= 0x8010u, "vol16 <-> ks_db midpoint round-trip");
}

static void test_ring_in_wrap_and_overrun(void) {
    uint8_t dma[512];
    uint8_t dst[512];
    hdant4_ring_t r;
    uint32_t i, got;

    for (i = 0; i < sizeof(dma); i++) dma[i] = (uint8_t)(i & 0xFFu);
    hdant4_ring_init(&r, NULL, sizeof(dma), 16u, 2u);

    hdant4_ring_in_advance(&r, 400u);
    CHECK(r.buffered == 400u && r.last_lpib == 400u, "capture advance 400B");

    got = hdant4_ring_in_read(&r, dma, dst, 200u);
    CHECK(got == 200u && r.sw_pos == 200u && r.buffered == 200u, "capture read 200B");
    CHECK(memcmp(dst, dma, 200u) == 0, "capture read bytes match");

    /* Hardware wraps to 100 (delta = 212B -> total buffered 412B) */
    hdant4_ring_in_advance(&r, 100u);
    CHECK(r.buffered == 412u && r.underruns == 0u, "capture wrap advance");

    got = hdant4_ring_in_read(&r, dma, dst, 412u);
    CHECK(got == 412u && r.sw_pos == 100u && r.buffered == 0u, "capture wrapped read");
    CHECK(memcmp(dst, dma + 200u, 312u) == 0 && memcmp(dst + 312u, dma, 100u) == 0,
          "capture wrapped payload matches");

    /* Overrun test: advance 400B + 300B without reading */
    hdant4_ring_in_advance(&r, 500u);
    hdant4_ring_in_advance(&r, 288u); /* +300B -> 700B > 512B */
    CHECK(r.buffered == 512u && r.sw_pos == 288u && r.underruns == 1u,
          "capture overrun clamps to newest buf_size");
}

static void test_hdmi_resampler_passthrough(void) {
    hdant4_conv_t c;
    int16_t in[16];
    int16_t out[16];
    uint32_t i, consumed = 0, produced;

    for (i = 0; i < 16u; i++) in[i] = (int16_t)(i * 1000 - 8000);

    CHECK(hdant4_conv_init(&c, 44100u, 2u, 16u) == 0 && c.passthrough == 1u && c.out_rate == 44100u,
          "44.1k 16s native HDMI passthrough");
    CHECK(hdant4_conv_init(&c, 48000u, 2u, 16u) == 0 && c.passthrough == 1u && c.out_rate == 48000u,
          "48k 16s native HDMI passthrough");
    CHECK(hdant4_conv_init(&c, 96000u, 2u, 16u) == 0 && c.passthrough == 1u && c.out_rate == 96000u,
          "96k 16s native HDMI passthrough");

    produced = hdant4_conv_process(&c, (const uint8_t *)in, sizeof(in),
                                   (uint8_t *)out, sizeof(out), &consumed);
    CHECK(produced == sizeof(in) && consumed == sizeof(in) &&
          memcmp(in, out, sizeof(in)) == 0,
          "passthrough is bit-exact");
}

static void test_hdmi_resampler_11k_8bit_mono_and_22k_16bit_mono(void) {
    hdant4_conv_t c;
    uint8_t in8[11025];
    int16_t in16[22050];
    uint8_t outChunk[1024];
    uint32_t i, off, totalOutFrames;

    /* 1) 1 second of 11025 Hz 8-bit unsigned mono (typical NT4 ding.wav) -> 48000 Hz 16-bit stereo */
    for (i = 0; i < 11025u; i++) {
        in8[i] = (uint8_t)((i < 100u) ? 128u : (128u + ((i * 3u) & 0x3Fu)));
    }
    CHECK(hdant4_conv_init(&c, 11025u, 1u, 8u) == 0 && c.passthrough == 0u && c.out_rate == 48000u,
          "11025 Hz 8-bit mono routes to 48k HDMI resampler");

    /* Feed in small 137-byte chunks to stress cross-chunk phase continuity */
    off = 0u;
    totalOutFrames = 0u;
    while (off < sizeof(in8)) {
        uint32_t chunk = sizeof(in8) - off;
        uint32_t consumed = 0u, produced;
        if (chunk > 137u) chunk = 137u;
        for (;;) {
            produced = hdant4_conv_process(&c, in8 + off, chunk,
                                           outChunk, sizeof(outChunk), &consumed);
            /* Verify mono -> stereo L==R duplication on every emitted frame */
            {
                const int16_t *s16 = (const int16_t *)(const void *)outChunk;
                uint32_t f, nf = produced >> 2;
                for (f = 0; f < nf; f++) {
                    if (s16[f * 2u] != s16[f * 2u + 1u]) {
                        CHECK(0, "mono upconvert must produce identical L and R");
                        break;
                    }
                }
                if (totalOutFrames == 0u && nf > 0u) {
                    CHECK(s16[0] == 0 && s16[1] == 0, "8-bit 128 center maps to 16-bit 0");
                }
                totalOutFrames += nf;
            }
            off += consumed;
            chunk -= consumed;
            if (consumed == 0u || chunk == 0u) break;
        }
    }
    /* Over 1 second (11025 frames), resampler must produce 48000 +/- 5 frames (zero drift) */
    CHECK(totalOutFrames >= 47995u && totalOutFrames <= 48005u,
          "11025 Hz -> 48000 Hz 1-second frame count exact");

    /* 2) 1 second of 22050 Hz 16-bit signed mono linear ramp (tada.wav rate) -> 48000 Hz 16-bit stereo */
    for (i = 0; i < 22050u; i++) {
        in16[i] = (int16_t)((int32_t)i - 11025);
    }
    CHECK(hdant4_conv_init(&c, 22050u, 1u, 16u) == 0 && c.passthrough == 0u && c.out_rate == 48000u,
          "22050 Hz 16-bit mono routes to 48k HDMI resampler");

    off = 0u;
    totalOutFrames = 0u;
    {
        const uint32_t in16_bytes = (uint32_t)sizeof(in16);
        int16_t prevOut = -32768;
        int monoOk = 1;
        while (off < in16_bytes) {
            uint32_t chunk = in16_bytes - off;
            uint32_t consumed = 0u, produced;
            if (chunk > 512u) chunk = 512u;
            for (;;) {
                produced = hdant4_conv_process(&c, (const uint8_t *)in16 + off, chunk,
                                               outChunk, sizeof(outChunk), &consumed);
                const int16_t *s16 = (const int16_t *)(const void *)outChunk;
                uint32_t f, nf = produced >> 2;
                for (f = 0; f < nf; f++) {
                    if (s16[f * 2u] < prevOut) monoOk = 0;
                    prevOut = s16[f * 2u];
                }
                totalOutFrames += nf;
                off += consumed;
                chunk -= consumed;
                if (consumed == 0u || chunk == 0u) break;
            }
        }
        CHECK(monoOk, "22050 -> 48000 linear interpolation preserves monotone ramp");
        CHECK(totalOutFrames >= 47997u && totalOutFrames <= 48003u,
              "22050 Hz -> 48000 Hz 1-second frame count exact");
    }
}

static void test_wodm_getpos_back_conversion(void) {
    hdant4_conv_t c;
    uint32_t cf;

    /* 22050 Hz -> 48000 Hz: 10 seconds of hardware audio (480000 * 4 B) -> 220500 client frames */
    CHECK(hdant4_conv_init(&c, 22050u, 1u, 16u) == 0, "init 22050 conv");
    cf = hdant4_conv_hw_bytes_to_client_frames(&c, (uint64_t)480000u * 4u);
    CHECK(cf == 220500u, "GETPOS 10s @ 22050 Hz exact");

    /* 11025 Hz -> 48000 Hz: 1 hour (3600 * 48000 * 4 B) -> 39,690,000 client frames, no overflow */
    CHECK(hdant4_conv_init(&c, 11025u, 1u, 8u) == 0, "init 11025 conv");
    cf = hdant4_conv_hw_bytes_to_client_frames(&c, (uint64_t)3600u * 48000u * 4u);
    CHECK(cf == 3600u * 11025u, "GETPOS 1h @ 11025 Hz exact without overflow");

    /* 192000 Hz -> 48000 Hz (4x downsample): 10.5s -> 2,016,000 client frames */
    CHECK(hdant4_conv_init(&c, 192000u, 2u, 16u) == 0, "init 192000 conv");
    cf = hdant4_conv_hw_bytes_to_client_frames(&c, (uint64_t)504000u * 4u);
    CHECK(cf == 2016000u, "GETPOS 10.5s @ 192000 Hz exact");

    /* Native 44100 Hz passthrough */
    CHECK(hdant4_conv_init(&c, 44100u, 2u, 16u) == 0, "init 44100 passthrough");
    cf = hdant4_conv_hw_bytes_to_client_frames(&c, (uint64_t)441000u * 4u);
    CHECK(cf == 441000u, "GETPOS passthrough 44100 Hz exact");
}

/* Feed `frames` 48k/16/stereo frames through a capture converter in `chunk`-frame pieces. */
static uint32_t run_cap(hdant4_capconv_t *c, const int16_t *in, uint32_t frames,
                        uint32_t chunk_frames, uint8_t *out, uint32_t out_cap)
{
    uint32_t off = 0u, total = 0u;
    while (off < frames) {
        uint32_t n = frames - off;
        uint32_t byteOff = off * 4u;
        uint32_t left;
        if (n > chunk_frames) n = chunk_frames;
        left = n * 4u;
        for (;;) {
            uint32_t consumed = 0u;
            uint32_t produced = hdant4_capconv_process(
                c, (const uint8_t *)in + byteOff, left, out + total, out_cap - total, &consumed);
            total += produced;
            byteOff += consumed;
            left -= consumed;
            if (consumed == 0u || left == 0u) break;
        }
        off += n;
    }
    return total;
}

static void test_capture_converter(void) {
    static int16_t in[48000u * 2u];
    static uint8_t outA[48000u * 4u];
    static uint8_t outB[48000u * 4u];
    hdant4_capconv_t c;
    uint32_t i, n, nB, edges;

    /* Exactly 48k/16/stereo: bit-exact passthrough */
    for (i = 0; i < 64u; i++) in[i] = (int16_t)(i * 300 - 9000);
    CHECK(hdant4_capconv_init(&c, 48000u, 2u, 16u) == 0 && c.passthrough == 1u, "capture 48k passthrough init");
    n = run_cap(&c, in, 32u, 32u, outA, sizeof(outA));
    CHECK(n == 128u && memcmp(outA, in, 128u) == 0, "capture passthrough is bit-exact");

    /* Sound Recorder default: silence at 11025 Hz / 8-bit / mono -> 11025 frames of 0x80 */
    memset(in, 0, sizeof(in));
    CHECK(hdant4_capconv_init(&c, 11025u, 1u, 8u) == 0 && c.passthrough == 0u && c.box_n == 4u,
          "capture 11025/8/mono init");
    n = run_cap(&c, in, 48000u, 4800u, outA, sizeof(outA));
    CHECK(n >= 11024u && n <= 11026u, "11025 Hz capture 1 s frame count");
    for (i = 0; i < n; i++) {
        if (outA[i] != 0x80u) { CHECK(0, "8-bit silence must be 0x80"); break; }
    }

    /* Mono downmix is (L+R)/2 for 16-bit output; constant input exercises the prefilter too */
    for (i = 0; i < 48000u; i++) { in[i * 2u] = 1000; in[i * 2u + 1u] = 3000; }
    CHECK(hdant4_capconv_init(&c, 22050u, 1u, 16u) == 0, "capture 22050/16/mono init");
    n = run_cap(&c, in, 48000u, 4800u, outA, sizeof(outA));
    CHECK(n >= 44098u && n <= 44102u, "22050 Hz 16-bit mono 1 s byte count");
    {
        const int16_t *o = (const int16_t *)(const void *)outA;
        CHECK(o[n / 4u] == 2000 && o[n / 2u - 2u] == 2000, "mono = mean(L,R) after filter settles");
    }

    /* Upsampling path: 96000 Hz stereo 16-bit */
    CHECK(hdant4_capconv_init(&c, 96000u, 2u, 16u) == 0 && c.box_n == 1u, "capture 96k init");
    n = run_cap(&c, in, 24000u, 2400u, outA, sizeof(outA));
    CHECK(n >= 4u * 47998u && n <= 4u * 48002u, "96 kHz capture of 0.5 s frame count");

    /* 1 kHz square wave through 48k -> 11025 keeps its frequency (2000 edges per second) */
    for (i = 0; i < 48000u; i++) {
        int16_t v = ((i / 24u) & 1u) ? -12000 : 12000;
        in[i * 2u] = v; in[i * 2u + 1u] = v;
    }
    CHECK(hdant4_capconv_init(&c, 11025u, 1u, 16u) == 0, "capture square init");
    n = run_cap(&c, in, 48000u, 4800u, outA, sizeof(outA));
    {
        const int16_t *o = (const int16_t *)(const void *)outA;
        uint32_t cnt = n / 2u;
        edges = 0u;
        for (i = 1; i < cnt; i++) {
            if ((o[i - 1u] < 0) != (o[i] < 0)) edges++;
        }
    }
    CHECK(edges >= 1990u && edges <= 2010u, "1 kHz square keeps 2000 edges/s after decimation");

    /* Arbitrary chunking must give byte-identical output (phase continuity) */
    CHECK(hdant4_capconv_init(&c, 11025u, 1u, 8u) == 0, "capture chunk init A");
    n = run_cap(&c, in, 48000u, 48000u, outA, sizeof(outA));
    CHECK(hdant4_capconv_init(&c, 11025u, 1u, 8u) == 0, "capture chunk init B");
    nB = run_cap(&c, in, 48000u, 37u, outB, sizeof(outB));
    CHECK(n == nB && memcmp(outA, outB, n) == 0, "chunked capture equals single-shot capture");

    CHECK(hdant4_capconv_init(&c, 3999u, 1u, 8u) != 0 &&
          hdant4_capconv_init(&c, 22050u, 3u, 16u) != 0 &&
          hdant4_capconv_init(&c, 22050u, 1u, 24u) != 0,
          "capture rejects invalid client formats");
}

static void test_mixer_primitives(void) {
    static uint8_t bufA[64], bufB[64];
    uint8_t acc[32];
    hdant4_fifo_t a, b;
    int16_t src[8];
    uint32_t i, got;
    const int16_t *o = (const int16_t *)(const void *)acc;
    hdant4_conv_t c;

    /* FIFO write/read wraps around its end and stays frame aligned */
    hdant4_fifo_init(&a, 64u);
    for (i = 0; i < 8u; i++) src[i] = (int16_t)(1000 * (int)(i + 1u));
    CHECK(hdant4_fifo_write(&a, bufA, (const uint8_t *)src, 7u) == 4u && a.count == 4u,
          "fifo write truncates to whole frames");
    for (i = 0; i < 15u; i++) hdant4_fifo_write(&a, bufA, (const uint8_t *)src, 16u);
    CHECK(a.count == 64u && hdant4_fifo_free(&a) == 0u, "fifo fills exactly");
    memset(acc, 0, sizeof(acc));
    got = hdant4_fifo_mix_into(&a, bufA, acc, 32u);
    CHECK(got == 32u && a.count == 32u && a.head == 32u, "fifo read advances head");
    hdant4_fifo_write(&a, bufA, (const uint8_t *)src, 16u);   /* tail wraps to the start */
    memset(acc, 0, sizeof(acc));
    got = hdant4_fifo_mix_into(&a, bufA, acc, 32u);
    CHECK(got == 32u && o[0] == 7000 && o[1] == 8000 && a.head == 0u, "fifo reads up to the end of storage");
    memset(acc, 0, sizeof(acc));
    got = hdant4_fifo_mix_into(&a, bufA, acc, 16u);
    CHECK(got == 16u && o[0] == 1000 && o[7] == 8000 && a.head == 16u && a.count == 0u,
          "fifo preserves order across the wrap");

    /* Two clients sum with saturation; a short client does not disturb the other */
    hdant4_fifo_init(&a, 64u);
    hdant4_fifo_init(&b, 64u);
    {
        int16_t va[4] = { 20000, -20000, 100, 200 };
        int16_t vb[2] = { 20000, -20000 };
        hdant4_fifo_write(&a, bufA, (const uint8_t *)va, 8u);
        hdant4_fifo_write(&b, bufB, (const uint8_t *)vb, 4u);
        memset(acc, 0, sizeof(acc));
        CHECK(hdant4_fifo_mix_into(&a, bufA, acc, 8u) == 8u, "client A pulled");
        CHECK(hdant4_fifo_mix_into(&b, bufB, acc, 8u) == 4u, "short client B only gives what it has");
        CHECK(o[0] == 32767 && o[1] == -32768, "saturating add clamps both directions");
        CHECK(o[2] == 100 && o[3] == 200, "short client leaves later frames untouched");
    }

    /* Plan: fill up to the target, never beyond ring space, FIFO data or scratch */
    CHECK(hdant4_mix_plan(0u, 32000u, 20000u, 4096u) == 4096u, "plan limited by scratch");
    CHECK(hdant4_mix_plan(9000u, 32000u, 20000u, 4096u) == HDANT4_MIX_TARGET - 9000u, "plan stops at target");
    CHECK(hdant4_mix_plan(HDANT4_MIX_TARGET, 32000u, 20000u, 4096u) == 0u, "plan idle when full enough");
    CHECK(hdant4_mix_plan(0u, 100u, 20000u, 4096u) == 100u, "plan limited by ring space");
    CHECK(hdant4_mix_plan(0u, 32000u, 6u, 4096u) == 4u, "plan limited by data, frame aligned");

    CHECK(hdant4_client_played(5000u, 2000u) == 3000u && hdant4_client_played(1000u, 2000u) == 0u,
          "client position excludes audio still queued in DMA");

    /* Later streams follow the hardware rate chosen by the first */
    CHECK(hdant4_conv_init_target(&c, 22050u, 1u, 16u, 96000u) == 0 && c.out_rate == 96000u && c.passthrough == 0u,
          "22050 mono converts to a 96 kHz hardware stream");
    CHECK(hdant4_conv_hw_bytes_to_client_frames(&c, (uint64_t)96000u * 4u * 10u) == 220500u,
          "GETPOS 10 s on a 96 kHz hardware stream");
    CHECK(hdant4_conv_init_target(&c, 44100u, 2u, 16u, 44100u) == 0 && c.passthrough == 1u,
          "matching rate stays bit-exact");
    CHECK(hdant4_conv_init_target(&c, 44100u, 2u, 16u, 48000u) == 0 && c.passthrough == 0u,
          "44.1k stream is resampled when hardware runs at 48k");
    CHECK(hdant4_conv_init_target(&c, 44100u, 2u, 16u, 32000u) != 0, "unsupported hardware rate rejected");
}

int main(void) {
    test_ring_out_wrap_and_silence();
    test_ring_out_underrun_and_lead_recovery();
    test_q15_volume_and_vol16_mapping();
    test_ring_in_wrap_and_overrun();
    test_hdmi_resampler_passthrough();
    test_hdmi_resampler_11k_8bit_mono_and_22k_16bit_mono();
    test_wodm_getpos_back_conversion();
    test_capture_converter();
    test_mixer_primitives();

    if (g_fails != 0) {
        fprintf(stderr, "FAILED: %d check(s) failed\n", g_fails);
        return 1;
    }
    printf("  [PASS] test_hdant4_ring: ring wrap/underrun/lead-in, Q15 gain, HDMI 11k/22k/48k/192k resampler, GETPOS & mic capture converter\n");
    return 0;
}
