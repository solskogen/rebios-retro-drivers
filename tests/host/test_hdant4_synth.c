/*
 * test_hdant4_synth.c - Host ASan+UBSan tests for the NT 4.0 MIDI software synthesizer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "hdant4_synth.h"

static int g_fails = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        g_fails++; \
    } \
} while (0)

#define N_RENDER 8192u

static syn_t g_syn, g_syn2;
static int16_t g_buf[N_RENDER * 2u];
static int16_t g_buf2[N_RENDER * 2u];

static uint32_t msg(uint8_t st, uint8_t d1, uint8_t d2) {
    return (uint32_t)st | ((uint32_t)d1 << 8) | ((uint32_t)d2 << 16);
}

static int32_t peak(const int16_t *b, uint32_t frames, uint32_t chan) {
    int32_t p = 0;
    uint32_t i;
    for (i = 0; i < frames; i++) {
        int32_t v = b[i * 2u + chan];
        if (v < 0) v = -v;
        if (v > p) p = v;
    }
    return p;
}

/* Best autocorrelation lag of the left channel in [lo, hi]. */
static uint32_t best_lag(const int16_t *b, uint32_t frames, uint32_t lo, uint32_t hi) {
    uint32_t lag, best = lo;
    int64_t bestv = 0;
    for (lag = lo; lag <= hi; lag++) {
        int64_t acc = 0;
        uint32_t i;
        for (i = 0; i + lag < frames; i++) acc += (int64_t)b[i * 2u] * b[(i + lag) * 2u];
        if (lag == lo || acc > bestv) { bestv = acc; best = lag; }
    }
    return best;
}

/* Skip the attack, render a steady stretch of an organ note. */
static void render_steady(syn_t *s, int16_t *out, uint32_t frames) {
    syn_render(s, out, 2400u);        /* discard 50 ms (attack) */
    syn_render(s, out, frames);
}

static void test_pitch(void) {
    uint32_t lag;
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));              /* drawbar organ: sustained, harmonic */
    syn_short(&g_syn, msg(0x90, 69, 100));            /* A4 = 440 Hz -> period 109.09 samples */
    render_steady(&g_syn, g_buf, 4096u);
    lag = best_lag(g_buf, 4096u, 90u, 130u);
    CHECK(lag >= 108u && lag <= 110u, "A4 renders at 440 Hz");

    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0xE0, 0x7F, 0x7F));         /* full bend up, default +-2 semitones */
    syn_short(&g_syn, msg(0x90, 69, 100));
    render_steady(&g_syn, g_buf, 4096u);
    lag = best_lag(g_buf, 4096u, 85u, 110u);
    CHECK(lag >= 96u && lag <= 98u, "full pitch bend up is +2 semitones (1.1225x)");

    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0x90, 81, 100));            /* A5 = 880 Hz -> 54.5 samples */
    render_steady(&g_syn, g_buf, 4096u);
    lag = best_lag(g_buf, 4096u, 40u, 70u);
    CHECK(lag >= 54u && lag <= 55u, "A5 renders at 880 Hz");
}

static void test_release_and_silence(void) {
    uint32_t i;
    int32_t tail = 0;
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 0, 0));               /* piano */
    syn_short(&g_syn, msg(0x90, 60, 100));
    syn_render(&g_syn, g_buf, 4800u);
    CHECK(peak(g_buf, 4800u, 0) > 500 && syn_active_voices(&g_syn) == 1u, "note on produces sound");
    syn_short(&g_syn, msg(0x80, 60, 0));
    for (i = 0; i < 60u && syn_active_voices(&g_syn) != 0u; i++) syn_render(&g_syn, g_buf, 4800u);
    CHECK(syn_active_voices(&g_syn) == 0u, "released voice ends");
    syn_render(&g_syn, g_buf, 4096u);
    CHECK(syn_busy(&g_syn) == 1u && peak(g_buf, 4096u, 0) > 0, "reverb tail rings on after the voice ends");
    for (i = 0; i < 14u; i++) syn_render(&g_syn, g_buf, 8192u);  /* > 2 s */
    for (i = 0; i < 8192u * 2u; i++) tail |= g_buf[i];
    CHECK(syn_busy(&g_syn) == 0u && tail == 0, "after the tail the output is exact silence");

    /* a channel with no reverb send leaves no tail */
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xB0, 91, 0));
    syn_short(&g_syn, msg(0x90, 60, 100));
    syn_render(&g_syn, g_buf, 2400u);
    syn_short(&g_syn, msg(0x80, 60, 0));
    for (i = 0; i < 60u && syn_active_voices(&g_syn) != 0u; i++) syn_render(&g_syn, g_buf, 4800u);
    syn_render(&g_syn, g_buf, 4096u);
    tail = 0;
    for (i = 0; i < 4096u * 2u; i++) tail |= g_buf[i];
    CHECK(tail == 0, "reverb send 0 leaves no wet signal");

    /* sustain pedal holds the note past note-off, releasing it on pedal up */
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0xB0, 64, 127));
    syn_short(&g_syn, msg(0x90, 60, 100));
    syn_short(&g_syn, msg(0x80, 60, 0));
    syn_render(&g_syn, g_buf, 8192u);
    CHECK(peak(g_buf, 8192u, 0) > 500 && syn_active_voices(&g_syn) == 1u, "sustain pedal holds a released note");
    syn_short(&g_syn, msg(0xB0, 64, 0));
    syn_render(&g_syn, g_buf, 8192u);
    syn_render(&g_syn, g_buf, 8192u);
    CHECK(syn_active_voices(&g_syn) == 0u, "pedal up releases held notes");
}

static void test_levels_and_pan(void) {
    int32_t lo, hi;
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0x90, 60, 32));
    render_steady(&g_syn, g_buf, 2400u);
    lo = peak(g_buf, 2400u, 0);
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0x90, 60, 110));
    render_steady(&g_syn, g_buf, 2400u);
    hi = peak(g_buf, 2400u, 0);
    CHECK(hi > lo && lo > 0, "velocity scales amplitude monotonically");

    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0xB0, 7, 40));
    syn_short(&g_syn, msg(0x90, 60, 110));
    render_steady(&g_syn, g_buf, 2400u);
    CHECK(peak(g_buf, 2400u, 0) < hi && peak(g_buf, 2400u, 0) > 0, "channel volume attenuates");

    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0xB0, 91, 0));              /* no reverb: it is stereo */
    syn_short(&g_syn, msg(0xB0, 10, 0));              /* hard left */
    syn_short(&g_syn, msg(0x90, 60, 110));
    render_steady(&g_syn, g_buf, 2400u);
    CHECK(peak(g_buf, 2400u, 0) > 500 && peak(g_buf, 2400u, 1) == 0, "pan 0 is left only");
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0xB0, 91, 0));
    syn_short(&g_syn, msg(0xB0, 10, 127));            /* hard right */
    syn_short(&g_syn, msg(0x90, 60, 110));
    render_steady(&g_syn, g_buf, 2400u);
    CHECK(peak(g_buf, 2400u, 1) > 500 && peak(g_buf, 2400u, 0) == 0, "pan 127 is right only");
}

static void test_voice_limit_and_determinism(void) {
    uint32_t i;
    int32_t pk;
    syn_init(&g_syn);
    syn_init(&g_syn2);
    for (i = 0; i < 40u; i++) {
        uint32_t m = msg(0x90, (uint8_t)(40u + i), 127);
        syn_short(&g_syn, m);
        syn_short(&g_syn2, m);
        CHECK(syn_active_voices(&g_syn) <= SYN_VOICES, "never more than 32 voices");
    }
    syn_render(&g_syn, g_buf, N_RENDER);
    syn_render(&g_syn2, g_buf2, N_RENDER);
    CHECK(memcmp(g_buf, g_buf2, sizeof(g_buf)) == 0, "rendering is deterministic");
    pk = peak(g_buf, N_RENDER, 0);
    CHECK(pk > 1000 && pk <= 32767, "40 loud notes stay inside the 16-bit range");
}

static void test_reset_and_drums(void) {
    static const uint8_t gm_on[] = { 0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7 };
    int32_t pk;
    uint32_t i;
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0x90, 60, 100));
    syn_short(&g_syn, msg(0xB0, 123, 0));             /* all notes off */
    for (i = 0; i < 4u; i++) syn_render(&g_syn, g_buf, 8192u);
    CHECK(syn_active_voices(&g_syn) == 0u, "all notes off ends voices");

    syn_short(&g_syn, msg(0x90, 60, 100));
    syn_sysex(&g_syn, gm_on, sizeof(gm_on));
    CHECK(syn_active_voices(&g_syn) == 0u, "GM System On silences everything");

    /* kick on channel 10 sounds, then ends by itself without a note-off */
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0x99, 36, 110));
    syn_render(&g_syn, g_buf, 2400u);
    pk = peak(g_buf, 2400u, 0);
    CHECK(pk > 500, "percussion kick is audible");
    for (i = 0; i < 4u; i++) syn_render(&g_syn, g_buf, 8192u);
    CHECK(syn_active_voices(&g_syn) == 0u, "percussion decays and frees its voice");

    /* running status: data bytes only reuse the last status */
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0x90, 60, 100));
    syn_short(&g_syn, (uint32_t)64 | ((uint32_t)100 << 8));
    CHECK(syn_active_voices(&g_syn) == 2u, "running status note-on");
}

static uint32_t first_nonzero(const int16_t *b, uint32_t frames, uint32_t chan) {
    uint32_t i;
    for (i = 0; i < frames; i++) if (b[i * 2u + chan] != 0) return i;
    return frames;
}

static syn_evq_t g_q, g_q2;

static void test_timed_events(void) {
    uint32_t i, k;
    uint32_t onset_l, onset_r;

    /* An event is applied at its exact stamp: silent before it, sounding right after */
    memset(&g_q, 0, sizeof(g_q));
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_evq_push(&g_q, 1000u, msg(0x90, 60, 100), NULL, 0u);
    syn_render_timed(&g_syn, &g_q, 0u, g_buf, 4096u);
    CHECK(first_nonzero(g_buf, 4096u, 0) >= 1000u && first_nonzero(g_buf, 4096u, 0) < 1010u,
          "timed note-on starts at its stamp");
    CHECK(syn_evq_count(&g_q) == 0u, "applied event leaves the queue");

    /* An event stamped beyond the block stays queued for the next block */
    memset(&g_q, 0, sizeof(g_q));
    syn_init(&g_syn);
    syn_evq_push(&g_q, 5000u, msg(0x90, 60, 100), NULL, 0u);
    syn_render_timed(&g_syn, &g_q, 0u, g_buf, 4096u);
    CHECK(syn_evq_count(&g_q) == 1u && peak(g_buf, 4096u, 0) == 0, "future event waits");
    syn_render_timed(&g_syn, &g_q, 4096u, g_buf, 4096u);
    CHECK(syn_evq_count(&g_q) == 0u && first_nonzero(g_buf, 4096u, 0) >= 904u &&
          first_nonzero(g_buf, 4096u, 0) < 914u, "future event lands at the right offset in a later block");

    /* A late event (stamp before the block) is applied at the start of the block */
    memset(&g_q, 0, sizeof(g_q));
    syn_init(&g_syn);
    syn_evq_push(&g_q, 10u, msg(0x90, 60, 100), NULL, 0u);
    syn_render_timed(&g_syn, &g_q, 5000u, g_buf, 1024u);
    CHECK(first_nonzero(g_buf, 1024u, 0) < 10u, "late event applies immediately");

    /* Spacing is preserved: two notes 777 frames apart (left and right channels) */
    memset(&g_q, 0, sizeof(g_q));
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    syn_short(&g_syn, msg(0xC1, 16, 0));
    syn_short(&g_syn, msg(0xB0, 10, 0));
    syn_short(&g_syn, msg(0xB1, 10, 127));
    syn_evq_push(&g_q, 500u, msg(0x90, 60, 100), NULL, 0u);
    syn_evq_push(&g_q, 1277u, msg(0x91, 60, 100), NULL, 0u);
    syn_render_timed(&g_syn, &g_q, 0u, g_buf, 4096u);
    onset_l = first_nonzero(g_buf, 4096u, 0);
    onset_r = first_nonzero(g_buf, 4096u, 1);
    CHECK(onset_r - onset_l == 777u, "event spacing is sample exact");

    /* Output depends only on the stamps, not on when the events reached the queue */
    memset(&g_q, 0, sizeof(g_q));
    memset(&g_q2, 0, sizeof(g_q2));
    syn_init(&g_syn);
    syn_init(&g_syn2);
    for (k = 0; k < 8u; k++) {
        syn_evq_push(&g_q, 300u + k * 611u, msg(0x90, (uint8_t)(48u + k * 3u), 90), NULL, 0u);
    }
    syn_render_timed(&g_syn, &g_q, 0u, g_buf, N_RENDER);
    for (i = 0; i < N_RENDER; i += 240u) {            /* trickle in just before each block */
        for (k = 0; k < 8u; k++) {
            uint32_t when = 300u + k * 611u;
            if (when >= i && when < i + 240u) {
                syn_evq_push(&g_q2, when, msg(0x90, (uint8_t)(48u + k * 3u), 90), NULL, 0u);
            }
        }
        syn_render_timed(&g_syn2, &g_q2, i, g_buf2 + i * 2u, (N_RENDER - i < 240u) ? N_RENDER - i : 240u);
    }
    CHECK(memcmp(g_buf, g_buf2, N_RENDER * 4u) == 0, "output depends only on the stamps, not on arrival time or block size");

    /* Stamps never run backwards; a full queue drops instead of overwriting */
    memset(&g_q, 0, sizeof(g_q));
    syn_evq_push(&g_q, 100u, msg(0x90, 60, 100), NULL, 0u);
    syn_evq_push(&g_q, 50u, msg(0x90, 62, 100), NULL, 0u);
    CHECK(g_q.e[1].when == 100u, "stamps are clamped monotonic");
    for (i = 0; i < SYN_EVQ_SIZE + 10u; i++) syn_evq_push(&g_q, 200u, msg(0x90, 64, 100), NULL, 0u);
    CHECK(syn_evq_count(&g_q) == SYN_EVQ_SIZE && g_q.dropped == 12u, "full queue drops new events");
}

static void test_voice_stealing(void) {
    uint32_t i, drums = 0u;
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xC0, 16, 0));
    for (i = 0; i < 63u; i++) syn_short(&g_syn, msg(0x90, (uint8_t)(30u + (i % 60u)), 80));
    syn_short(&g_syn, msg(0x99, 36, 100));                      /* a kick */
    CHECK(syn_active_voices(&g_syn) == 64u && g_syn.steals == 0u, "64 voices fit without stealing");
    for (i = 0; i < 6u; i++) syn_short(&g_syn, msg(0x90, (uint8_t)(90u + i), 90));
    CHECK(syn_active_voices(&g_syn) == SYN_VOICES && g_syn.steals == 6u && g_syn.peak == 64u,
          "extra notes steal instead of growing");
    for (i = 0; i < SYN_VOICES; i++) if (g_syn.v[i].active && g_syn.v[i].drum) drums++;
    CHECK(drums == 1u, "a drum hit is not stolen by melodic notes");
}

static uint32_t zero_crossings(const int16_t *b, uint32_t frames) {
    uint32_t i, n = 0;
    for (i = 1; i < frames; i++) if ((b[(i - 1u) * 2u] < 0) != (b[i * 2u] < 0)) n++;
    return n;
}

/* Frames until a one-shot percussion voice frees itself (0 = still going after 6 s). */
static uint32_t drum_length(uint8_t note) {
    uint32_t frames = 0;
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xB0 | 9, 91, 0));
    syn_short(&g_syn, msg(0x99, note, 110));
    while (syn_active_voices(&g_syn) != 0u && frames < 6u * 48000u) {
        syn_render(&g_syn, g_buf, 480u);
        frames += 480u;
    }
    return syn_active_voices(&g_syn) ? 0u : frames;
}

static void test_percussion_kit(void) {
    uint32_t note, noisy, kick, ping_short, ping_long;

    /* every GM percussion key makes sound and ends by itself */
    for (note = 35; note <= 81u; note++) {
        syn_init(&g_syn);
        syn_short(&g_syn, msg(0xB0 | 9, 91, 0));
        syn_short(&g_syn, msg(0x99, (uint8_t)note, 110));
        syn_render(&g_syn, g_buf, 960u);
        if (peak(g_buf, 960u, 0) == 0 && peak(g_buf, 960u, 1) == 0) CHECK(0, "percussion key is silent");
        CHECK(drum_length((uint8_t)note) != 0u, "percussion key ends by itself");
    }

    /* cabasa/maracas are noise bursts, not tonal blips; the kick is low and slow */
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xB0 | 9, 91, 0));
    syn_short(&g_syn, msg(0x99, 69, 110));
    syn_render(&g_syn, g_buf, 960u);
    noisy = zero_crossings(g_buf, 960u);
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0xB0 | 9, 91, 0));
    syn_short(&g_syn, msg(0x99, 36, 110));
    syn_render(&g_syn, g_buf, 960u);
    kick = zero_crossings(g_buf, 960u);
    CHECK(noisy > 150u && kick < 40u, "cabasa is noisy and the kick is a low thump");

    /* mute triangle is a short ping, open triangle rings */
    ping_short = drum_length(80);
    ping_long = drum_length(81);
    CHECK(ping_short < 9600u && ping_long > 24000u, "mute triangle is short, open triangle rings");
}

static void test_all_programs_sound(void) {
    uint32_t prog;
    for (prog = 0; prog < 128u; prog++) {
        uint32_t n, k;
        syn_init(&g_syn);
        syn_short(&g_syn, msg(0xC0, (uint8_t)prog, 0));
        syn_short(&g_syn, msg(0x90, 60, 100));
        n = 0;
        for (k = 0; k < 8u; k++) {                    /* slow pads need time to swell */
            uint32_t pk;
            syn_render(&g_syn, g_buf, 6000u);
            pk = (uint32_t)peak(g_buf, 6000u, 0);
            if (pk > n) n = pk;
        }
        if (n < 400u) {
            fprintf(stderr, "  program %u peak %u\n", prog, n);
            CHECK(0, "every melodic program produces a clearly audible note");
        }
    }
    /* extreme keys must neither alias into silence nor overflow */
    syn_init(&g_syn);
    syn_short(&g_syn, msg(0x90, 127, 127));
    syn_short(&g_syn, msg(0x90, 0, 127));
    syn_render(&g_syn, g_buf, 4800u);
    CHECK(peak(g_buf, 4800u, 0) > 0, "extreme high and low keys render");
}

int main(void) {
    test_pitch();
    test_release_and_silence();
    test_levels_and_pan();
    test_voice_limit_and_determinism();
    test_reset_and_drums();
    test_timed_events();
    test_voice_stealing();
    test_percussion_kit();
    test_all_programs_sound();

    if (g_fails != 0) {
        fprintf(stderr, "FAILED: %d check(s) failed\n", g_fails);
        return 1;
    }
    printf("  [PASS] test_hdant4_synth: pitch, bend, release, sustain pedal, levels, pan, voice limit, determinism, GM reset, drums\n");
    return 0;
}
