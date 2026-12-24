/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hdant4_synth.h - Software MIDI synthesizer for the NT 4.0 hdant4.dll MIDI-out device.
 *
 * 64-voice, 16-channel General MIDI style FM synthesizer rendering 48 kHz 16-bit stereo.
 * Each voice is a 2-operator phase-modulation (FM) voice with feedback, per-patch
 * envelopes, optional noise and a pitch drop (used by the percussion kit on channel 10).
 *
 * Header-only, freestanding (stdint/stddef only), no CRT, no libm. The only floating
 * point is a one-time table build; the render path is pure integer.
 * No locking: callers serialise syn_short()/syn_sysex()/syn_render().
 */
#ifndef HDANT4_SYNTH_H
#define HDANT4_SYNTH_H

#include <stdint.h>
#include <stddef.h>

#define SYN_RATE        48000u
#define SYN_VOICES      64u
#define SYN_CHANNELS    16u
#define SYN_BLOCK       120u            /* frames per gain/pitch update (2.5 ms) */
#define SYN_SINE_SIZE   4096u
#define SYN_DEFAULT_MASTER 26000        /* Q15 */

typedef struct syn_patch {
    uint8_t  cm;        /* carrier ratio, 1/4 units (4 = 1.0x) */
    uint8_t  mm;        /* modulator ratio, 1/4 units */
    uint8_t  idx;       /* modulation depth 0..255 */
    uint8_t  fb;        /* modulator feedback 0..7 */
    uint8_t  atk;       /* envelope time codes 0..15 (see g_syn_time_ms) */
    uint8_t  dec;
    uint8_t  sus;       /* sustain level 0..255 */
    uint8_t  rel;
    uint8_t  mdec;      /* modulator decay time code, 0 = constant */
    uint8_t  noise;     /* noise mixed into output 0..255 */
    uint8_t  pdrop;     /* initial pitch overshoot 0..255 (percussion) */
    uint16_t fixed_hz;  /* nonzero: ignore the key, use this frequency */
} syn_patch_t;

typedef struct syn_voice {
    uint8_t  active, ch, note, vel;
    uint8_t  released, sustained, stage, drum;
    uint32_t age;
    uint32_t cphase, mphase, cinc, minc;
    uint32_t pm;                        /* pitch multiplier, Q16 */
    int32_t  env, menv;                 /* Q16 */
    int32_t  atk_inc, dec_inc, rel_inc, mdec_inc, sus_level;
    int32_t  fbprev;
    int32_t  gl, gr;                    /* Q15 gains, refreshed per block */
    int32_t  gs;                        /* Q15 reverb send gain */
    syn_patch_t p;
} syn_voice_t;

typedef struct syn_chan {
    uint8_t  program, vol, expr, pan, sustain, mod, reverb;
    uint8_t  bend_range;                /* semitones */
    uint8_t  rpn_msb, rpn_lsb, data_msb;
    int16_t  bend;                      /* -8192..8191 */
    uint32_t bendf;                     /* pitch factor Q16 */
} syn_chan_t;

/* ---- reverb (Schroeder/Freeverb style: 4 combs + 2 all-passes per side) ---- */
#define SYN_RV_COMB_MAX   1512u
#define SYN_RV_AP_MAX     640u
#define SYN_RV_FB         27500          /* comb feedback, Q15 (~0.84) */
#define SYN_RV_DAMP       6500           /* comb damping, Q15 (~0.20) */
#define SYN_RV_IN         8192           /* input gain, Q15 */
#define SYN_RV_WET        9000           /* wet gain, Q15 */
#define SYN_TAIL_FRAMES   96000u         /* keep rendering this long after the last voice ends */

static const uint16_t g_syn_comb_len[2][4] = {
    { 1215u, 1293u, 1390u, 1476u }, { 1240u, 1318u, 1415u, 1501u }
};
static const uint16_t g_syn_ap_len[2][2] = { { 605u, 480u }, { 630u, 505u } };

typedef struct syn_reverb {
    int16_t  c[2][4][SYN_RV_COMB_MAX];
    int16_t  a[2][2][SYN_RV_AP_MAX];
    int32_t  cfilt[2][4];
    uint16_t cpos[2][4];
    uint16_t apos[2][2];
} syn_reverb_t;

typedef struct syn {
    syn_chan_t  ch[SYN_CHANNELS];
    syn_voice_t v[SYN_VOICES];
    uint32_t    age;
    uint32_t    rng;
    uint32_t    tail;                   /* frames of reverb tail still to render */
    syn_reverb_t rv;
    uint32_t    steals;                 /* diagnostics */
    uint32_t    peak;
    uint8_t     rs;                     /* running status */
    int32_t     master;                 /* Q15 */
} syn_t;

/* Voice envelope stages */
#define SYN_ST_ATK 0u
#define SYN_ST_DEC 1u
#define SYN_ST_SUS 2u
#define SYN_ST_REL 3u

static int16_t  g_syn_sine[SYN_SINE_SIZE];
static uint32_t g_syn_note_inc[128];
static uint8_t  g_syn_ready = 0;

static const uint16_t g_syn_time_ms[16] = {
    1, 3, 6, 12, 25, 50, 100, 200, 300, 450, 650, 900, 1300, 1800, 2600, 4000
};

/* 16 General MIDI families (program >> 3) */
static const syn_patch_t g_syn_family[16] = {
    /* cm mm idx fb atk dec sus rel mdec noise pdrop hz */
    {  4,  4, 110, 0,  0,  9,   0,  5,  8, 0, 0, 0 }, /* Piano */
    {  4, 14,  90, 0,  0, 10,   0,  7,  7, 0, 0, 0 }, /* Chromatic percussion */
    {  4,  4,  60, 3,  1,  0, 255,  2,  0, 0, 0, 0 }, /* Organ */
    {  4,  8,  70, 1,  0,  9,  30,  4,  6, 0, 0, 0 }, /* Guitar */
    {  4,  4,  80, 2,  0,  7, 120,  3,  5, 0, 0, 0 }, /* Bass */
    {  4,  4,  35, 2,  8,  0, 255,  8,  0, 0, 0, 0 }, /* Strings */
    {  4,  4,  30, 3,  8,  0, 255,  9,  0, 0, 0, 0 }, /* Ensemble */
    {  4,  4, 100, 2,  5,  6, 200,  4,  6, 0, 0, 0 }, /* Brass */
    {  4,  8,  70, 4,  4,  0, 230,  3,  0, 0, 0, 0 }, /* Reed */
    {  4,  4,  25, 0,  5,  0, 255,  5,  0, 0, 0, 0 }, /* Pipe */
    {  4,  4,  90, 6,  1,  0, 255,  3,  0, 0, 0, 0 }, /* Synth lead */
    {  4,  2,  40, 2, 10,  0, 255, 11,  0, 0, 0, 0 }, /* Synth pad */
    {  4, 10,  80, 3,  9, 10, 150, 10,  9, 0, 0, 0 }, /* Synth effects */
    {  4,  8,  70, 1,  0,  8,  60,  5,  6, 0, 0, 0 }, /* Ethnic */
    {  4,  6,  80, 0,  0,  6,   0,  4,  5, 0, 0, 0 }, /* Percussive */
    {  2,  5, 100, 6,  6, 12, 120, 12,  0, 0, 0, 0 }  /* Sound effects */
};

/* ---- one-time table construction (floating point, init only) -------------- */
static inline double syn_exp2(double x) {
    double y = x * 0.6931471805599453 / 16.0;
    double term = 1.0, sum = 1.0;
    int i;
    for (i = 1; i < 12; i++) {
        term *= y / (double)i;
        sum += term;
    }
    for (i = 0; i < 4; i++) sum *= sum;
    return sum;
}

static inline void syn_tables_init(void) {
    uint32_t i;
    double s1, c1, s = 0.0, c = 1.0, a, a2, t;
    double fnote;
    if (g_syn_ready) return;

    /* sin/cos of the table step by Taylor series, then a rotation recurrence */
    a = 6.283185307179586 / (double)SYN_SINE_SIZE;
    a2 = a * a;
    s1 = a * (1.0 - a2 / 6.0 * (1.0 - a2 / 20.0 * (1.0 - a2 / 42.0)));
    c1 = 1.0 - a2 / 2.0 * (1.0 - a2 / 12.0 * (1.0 - a2 / 30.0 * (1.0 - a2 / 56.0)));
    for (i = 0; i < SYN_SINE_SIZE; i++) {
        double v = s * 32767.0;
        g_syn_sine[i] = (int16_t)(v >= 0.0 ? (int32_t)(v + 0.5) : -(int32_t)(-v + 0.5));
        t = s * c1 + c * s1;
        c = c * c1 - s * s1;
        s = t;
    }

    /* note frequency -> 32-bit phase increment at 48 kHz */
    for (i = 0; i < 128; i++) {
        fnote = 440.0 * syn_exp2(((double)i - 69.0) / 12.0);
        g_syn_note_inc[i] = (uint32_t)(fnote * (4294967296.0 / (double)SYN_RATE));
    }
    g_syn_ready = 1;
}

/* ---- patches --------------------------------------------------------------- */
static inline int32_t syn_clampi(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline void syn_set(syn_patch_t *p, uint8_t cm, uint8_t mm, uint8_t idx, uint8_t fb,
                           uint8_t atk, uint8_t dec, uint8_t sus, uint8_t rel, uint8_t mdec) {
    p->cm = cm; p->mm = mm; p->idx = idx; p->fb = fb;
    p->atk = atk; p->dec = dec; p->sus = sus; p->rel = rel; p->mdec = mdec;
}

static inline void syn_get_patch(uint8_t program, syn_patch_t *p) {
    *p = g_syn_family[(program >> 3) & 15u];
    p->idx = (uint8_t)syn_clampi((int32_t)p->idx + (int32_t)(program & 7u) * 5 - 15, 0, 255);

    switch (program) {
    /* pianos: bright attack that mellows quickly, long natural decay (shortened for high keys) */
    case 0:  syn_set(p, 4,  4, 110, 0, 0, 12,  0, 6, 8); break;   /* acoustic grand */
    case 1:  syn_set(p, 4,  4, 140, 0, 0, 12,  0, 6, 8); break;   /* bright acoustic */
    case 2:  syn_set(p, 4,  8,  70, 0, 0, 12,  0, 6, 7); break;   /* electric grand */
    case 3:  syn_set(p, 4,  4, 120, 1, 0, 11,  0, 6, 8); break;   /* honky-tonk */
    case 4:  syn_set(p, 4, 14,  55, 0, 0, 12,  0, 6, 9); break;   /* e-piano 1 (tine) */
    case 5:  syn_set(p, 4, 14,  75, 0, 0, 12,  0, 6, 9); break;   /* e-piano 2 */
    /* chromatic percussion */
    case 8:  syn_set(p, 4, 16,  40, 0, 0, 11,  0, 6, 6); break;   /* celesta */
    case 9:  syn_set(p, 4, 22,  50, 0, 0, 12,  0, 7, 8); break;   /* glockenspiel */
    case 10: syn_set(p, 4, 20,  40, 0, 0, 11,  0, 7, 7); break;   /* music box */
    /* guitars */
    case 27: syn_set(p, 4,  4,  45, 1, 0, 11, 40, 5, 6); break;   /* clean electric */
    case 28: syn_set(p, 4,  4,  60, 1, 0,  5,  0, 4, 4); break;   /* muted electric */
    case 29: syn_set(p, 4,  4, 120, 5, 0, 13,110, 4, 0); break;   /* overdriven */
    case 30: syn_set(p, 4,  4, 150, 6, 0, 13,130, 4, 0); break;   /* distortion */
    /* basses */
    case 32: syn_set(p, 4,  4,  50, 1, 0, 10, 90, 4, 5); break;   /* acoustic bass */
    case 33: syn_set(p, 4,  4,  60, 1, 0,  9,150, 4, 5); break;   /* finger bass */
    case 34: syn_set(p, 4,  4,  80, 1, 0,  9,130, 4, 5); break;   /* picked bass */
    /* voices and leads */
    case 52: case 53: case 54: case 85:
             syn_set(p, 4,  2,  30, 2, 6,  0,255, 8, 0); break;   /* choir / voice */
    case 80: syn_set(p, 4,  4,  90, 6, 1,  0,255, 3, 0); break;   /* square lead */
    case 81: syn_set(p, 4,  4, 110, 7, 1,  0,255, 3, 0); break;   /* sawtooth lead */
    /* pads */
    case 88: case 89: case 90: case 91:
             syn_set(p, 4,  4,  60, 3, 7,  0,255,10, 0); break;   /* new age / warm / polysynth / choir pad */
    default: break;
    }
}

/* General MIDI percussion: notes 35..81 (fixed pitch tone and/or noise, no key tracking). */
static inline void syn_drum(syn_patch_t *p, uint16_t hz, uint8_t noise, uint8_t idx,
                            uint8_t mm, uint8_t dec, uint8_t pdrop) {
    p->fixed_hz = hz; p->noise = noise; p->idx = idx; p->mm = mm; p->dec = dec; p->pdrop = pdrop;
}

static inline void syn_get_drum(uint8_t note, syn_patch_t *p) {
    p->cm = 4; p->mm = 6; p->idx = 40; p->fb = 0;
    p->atk = 0; p->dec = 6; p->sus = 0; p->rel = 2; p->mdec = 0;
    p->noise = 120; p->pdrop = 0; p->fixed_hz = 400;

    switch (note) {
    case 35: syn_drum(p,   55,   0,  25, 4,  8, 220); break;   /* bass drum 2 */
    case 36: syn_drum(p,   62,   0,  30, 4,  8, 200); break;   /* bass drum 1 */
    case 37: syn_drum(p,  800, 160,  20, 6,  3,   0); break;   /* side stick */
    case 38: syn_drum(p,  185, 180,  55, 6,  7,  40); break;   /* acoustic snare */
    case 39: syn_drum(p, 1200, 240,  10, 6,  5,   0); break;   /* hand clap */
    case 40: syn_drum(p,  200, 200,  70, 6,  7,  40); break;   /* electric snare */
    case 41: syn_drum(p,   80,  20,  30, 4,  8, 140); break;   /* low floor tom */
    case 42: syn_drum(p, 8000, 255,   0, 6,  4,   0); break;   /* closed hi-hat */
    case 43: syn_drum(p,  100,  20,  30, 4,  8, 140); break;   /* high floor tom */
    case 44: syn_drum(p, 8000, 255,   0, 6,  4,   0); break;   /* pedal hi-hat */
    case 45: syn_drum(p,  125,  20,  30, 4,  8, 140); break;   /* low tom */
    case 46: syn_drum(p, 8000, 255,   0, 6,  8,   0); break;   /* open hi-hat */
    case 47: syn_drum(p,  150,  20,  30, 4,  8, 140); break;   /* low-mid tom */
    case 48: syn_drum(p,  175,  20,  30, 4,  8, 140); break;   /* high-mid tom */
    case 49: syn_drum(p, 5000, 240,  40, 6, 13,   0); break;   /* crash cymbal 1 */
    case 50: syn_drum(p,  200,  20,  30, 4,  8, 140); break;   /* high tom */
    case 51: syn_drum(p, 3500,  90,  70, 9, 11,   0); break;   /* ride cymbal 1 */
    case 52: syn_drum(p, 4500, 220,  50, 6, 12,   0); break;   /* chinese cymbal */
    case 53: syn_drum(p, 2400,   0,  90, 7, 11,   0); break;   /* ride bell */
    case 54: syn_drum(p, 7000, 230,   0, 6,  5,   0); break;   /* tambourine */
    case 55: syn_drum(p, 4500, 230,  50, 6, 10,   0); break;   /* splash cymbal */
    case 56: syn_drum(p,  560,   0, 100, 6,  7,   0); break;   /* cowbell */
    case 57: syn_drum(p, 5000, 240,  40, 6, 12,   0); break;   /* crash cymbal 2 */
    case 58: syn_drum(p, 3000, 200,   0, 6,  9,   0); break;   /* vibraslap */
    case 59: syn_drum(p, 3500,  90,  70, 9, 11,   0); break;   /* ride cymbal 2 */
    case 60: syn_drum(p,  420,  10,  25, 4,  6,  80); break;   /* high bongo */
    case 61: syn_drum(p,  310,  10,  25, 4,  6,  80); break;   /* low bongo */
    case 62: syn_drum(p,  330,  10,  25, 4,  5,  60); break;   /* mute high conga */
    case 63: syn_drum(p,  290,  10,  25, 4,  7,  60); break;   /* open high conga */
    case 64: syn_drum(p,  220,  10,  25, 4,  7,  60); break;   /* low conga */
    case 65: syn_drum(p,  520,  60,  30, 4,  7,  40); break;   /* high timbale */
    case 66: syn_drum(p,  400,  60,  30, 4,  7,  40); break;   /* low timbale */
    case 67: syn_drum(p,  880,   0,  60, 6,  7,   0); break;   /* high agogo */
    case 68: syn_drum(p,  660,   0,  60, 6,  7,   0); break;   /* low agogo */
    case 69: syn_drum(p, 7000, 255,   0, 6,  4,   0); break;   /* cabasa */
    case 70: syn_drum(p, 7000, 255,   0, 6,  3,   0); break;   /* maracas */
    case 71: syn_drum(p, 2400,   0,   5, 4,  5,   0); break;   /* short whistle */
    case 72: syn_drum(p, 2400,   0,   5, 4,  8,   0); break;   /* long whistle */
    case 73: syn_drum(p, 3500, 200,   0, 6,  4,   0); break;   /* short guiro */
    case 74: syn_drum(p, 3500, 200,   0, 6,  7,   0); break;   /* long guiro */
    case 75: syn_drum(p, 2500,   0,   0, 4,  3,   0); break;   /* claves */
    case 76: syn_drum(p, 1200,   0,  10, 4,  3,   0); break;   /* high wood block */
    case 77: syn_drum(p,  800,   0,  10, 4,  4,   0); break;   /* low wood block */
    case 78: syn_drum(p,  300,  40,  30, 4,  6, 100); break;   /* mute cuica */
    case 79: syn_drum(p,  300,  40,  30, 4,  8, 100); break;   /* open cuica */
    case 80: syn_drum(p, 5400,   0,  90, 11, 5,   0); break;   /* mute triangle */
    case 81: syn_drum(p, 5400,   0,  90, 11, 12,  0); break;   /* open triangle */
    default: break;
    }
}

/* ---- helpers -------------------------------------------------------------- */
static inline int32_t syn_time_inc(uint8_t code, int32_t span) {
    /* per-sample step that covers `span` (Q16) in the coded time */
    int32_t samples = (int32_t)g_syn_time_ms[code & 15u] * 48;
    int32_t inc = span / samples + 1;
    return inc;
}

/* Like syn_time_inc but with the time stretched by scale_q8/256 (key tracking). */
static inline int32_t syn_time_inc_sc(uint8_t code, int32_t span, int32_t scale_q8) {
    int32_t samples = (((int32_t)g_syn_time_ms[code & 15u] * 48) * scale_q8) >> 8;
    if (samples < 1) samples = 1;
    return span / samples + 1;
}

static inline int16_t syn_clamp16(int32_t v) {
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

static inline void syn_reverb_flush(syn_reverb_t *r) {
    uint32_t i;
    for (i = 0; i < sizeof(*r); i++) ((uint8_t *)r)[i] = 0;
}

/* One mono send sample in, one stereo wet sample out. */
static inline void syn_reverb_run(syn_reverb_t *r, int32_t in, int32_t *wl, int32_t *wr) {
    int32_t out[2];
    uint32_t ch, k;
    in = (in * SYN_RV_IN) >> 15;
    for (ch = 0; ch < 2u; ch++) {
        int32_t sum = 0;
        for (k = 0; k < 4u; k++) {
            uint16_t *pp = &r->cpos[ch][k];
            int32_t y = r->c[ch][k][*pp];
            r->cfilt[ch][k] = (y * (32768 - SYN_RV_DAMP) + r->cfilt[ch][k] * SYN_RV_DAMP) >> 15;
            r->c[ch][k][*pp] = syn_clamp16(in + ((r->cfilt[ch][k] * SYN_RV_FB) >> 15));
            if (++(*pp) >= g_syn_comb_len[ch][k]) *pp = 0;
            sum += y;
        }
        for (k = 0; k < 2u; k++) {
            uint16_t *pp = &r->apos[ch][k];
            int32_t b = r->a[ch][k][*pp];
            r->a[ch][k][*pp] = syn_clamp16(sum + (b >> 1));
            sum = b - sum;
            if (++(*pp) >= g_syn_ap_len[ch][k]) *pp = 0;
        }
        out[ch] = sum;
    }
    *wl = (int32_t)(((int64_t)out[0] * SYN_RV_WET) >> 15);
    *wr = (int32_t)(((int64_t)out[1] * SYN_RV_WET) >> 15);
}

static inline uint32_t syn_rand(syn_t *s) {
    uint32_t x = s->rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    s->rng = x;
    return x;
}

static inline void syn_update_bend(syn_chan_t *c) {
    double x = ((double)c->bend / 8192.0) * (double)c->bend_range / 12.0;
    c->bendf = (uint32_t)(syn_exp2(x) * 65536.0);
}

static inline void syn_chan_reset(syn_chan_t *c) {
    c->vol = 100; c->expr = 127; c->pan = 64; c->sustain = 0; c->mod = 0; c->reverb = 40;
    c->bend = 0; c->bend_range = 2;
    c->rpn_msb = 127; c->rpn_lsb = 127; c->data_msb = 0;
    syn_update_bend(c);
}

static inline void syn_all_off(syn_t *s) {
    uint32_t i;
    for (i = 0; i < SYN_VOICES; i++) s->v[i].active = 0;
    s->tail = 0u;
    syn_reverb_flush(&s->rv);
}

static inline void syn_reset(syn_t *s) {
    uint32_t i;
    syn_tables_init();
    for (i = 0; i < SYN_CHANNELS; i++) {
        s->ch[i].program = 0;
        syn_chan_reset(&s->ch[i]);
    }
    syn_all_off(s);
    s->age = 0;
    s->rs = 0;
    if (s->rng == 0u) s->rng = 0x12345678u;
    s->master = SYN_DEFAULT_MASTER;
}

static inline void syn_init(syn_t *s) {
    uint32_t i;
    for (i = 0; i < sizeof(*s); i++) ((uint8_t *)s)[i] = 0;
    s->rng = 0x12345678u;
    syn_reset(s);
}

static inline uint32_t syn_active_voices(const syn_t *s) {
    uint32_t i, n = 0;
    for (i = 0; i < SYN_VOICES; i++) if (s->v[i].active) n++;
    return n;
}

static inline void syn_voice_release(syn_voice_t *v) {
    if (!v->active || v->released) return;
    v->released = 1;
    v->sustained = 0;
    v->stage = SYN_ST_REL;
    v->rel_inc = syn_time_inc(v->p.rel, v->env > 0 ? v->env : 1);
}

static inline syn_voice_t *syn_alloc_voice(syn_t *s) {
    uint32_t i;
    syn_voice_t *best = NULL;
    for (i = 0; i < SYN_VOICES; i++) {
        if (!s->v[i].active) return &s->v[i];
    }
    s->steals++;
    /* steal: oldest released voice, else the quietest melodic voice, else the quietest of all */
    for (i = 0; i < SYN_VOICES; i++) {
        if (s->v[i].released && (!best || s->v[i].age < best->age)) best = &s->v[i];
    }
    if (best) return best;
    for (i = 0; i < SYN_VOICES; i++) {
        if (!s->v[i].drum && (!best || s->v[i].env < best->env)) best = &s->v[i];
    }
    if (best) return best;
    for (i = 0; i < SYN_VOICES; i++) {
        if (!best || s->v[i].env < best->env) best = &s->v[i];
    }
    return best;
}

static inline void syn_note_off(syn_t *s, uint8_t chn, uint8_t note) {
    uint32_t i;
    for (i = 0; i < SYN_VOICES; i++) {
        syn_voice_t *v = &s->v[i];
        if (!v->active || v->ch != chn || v->note != note || v->released || v->drum) continue;
        if (s->ch[chn].sustain >= 64u) v->sustained = 1;
        else syn_voice_release(v);
    }
}

static inline void syn_note_on(syn_t *s, uint8_t chn, uint8_t note, uint8_t vel) {
    syn_voice_t *v;
    syn_patch_t p;
    uint32_t inc;
    uint64_t t;
    uint32_t i;

    if (vel == 0u) { syn_note_off(s, chn, note); return; }

    if (chn == 9u) syn_get_drum(note, &p);
    else           syn_get_patch(s->ch[chn].program, &p);

    v = syn_alloc_voice(s);
    for (i = 0; i < sizeof(*v); i++) ((uint8_t *)v)[i] = 0;
    v->active = 1; v->ch = chn; v->note = note; v->vel = vel;
    v->drum = (chn == 9u) ? 1u : 0u;
    v->age = ++s->age;
    v->p = p;

    if (p.fixed_hz) inc = (uint32_t)p.fixed_hz * 89478u + ((uint32_t)p.fixed_hz * 485u) / 1000u;
    else            inc = g_syn_note_inc[note & 127u];

    t = (uint64_t)(inc >> 2) * p.cm;
    v->cinc = (t > 0x7FFFFFFFull) ? 0x7FFFFFFFu : (uint32_t)t;
    t = (uint64_t)(inc >> 2) * p.mm;
    v->minc = (t > 0x7FFFFFFFull) ? 0x7FFFFFFFu : (uint32_t)t;

    /* Expression: harder keys are brighter, high keys are mellower, and nothing may alias. */
    {
        int32_t idx = (int32_t)p.idx;
        int32_t dscale = 256;
        if (!p.fixed_hz) {
            int32_t ks = 320 - ((int32_t)note - 24) * 3;             /* brightness key scaling */
            ks = syn_clampi(ks, 100, 320);
            idx = (idx * (57 + ((int32_t)vel * 72) / 127)) >> 7;     /* velocity: 0.45x .. 1.0x */
            idx = (idx * ks) >> 8;
            dscale = syn_clampi(256 + (60 - (int32_t)note) * 3, 100, 400);  /* low keys ring longer */
        }
        if (v->minc > 0x20000000u) {                                  /* modulator above 6 kHz */
            uint32_t over = v->minc - 0x20000000u;
            int32_t f = (over >= 0x20000000u) ? 0 : (int32_t)(32768u - (over >> 14));
            idx = (idx * f) >> 15;
        }
        v->p.idx = (uint8_t)syn_clampi(idx, 0, 255);

        v->pm = 65536u + (uint32_t)p.pdrop * 1024u;       /* up to ~5x at note-on */
        v->stage = SYN_ST_ATK;
        v->env = 0;
        v->menv = 65535;
        v->sus_level = (int32_t)p.sus << 8;
        v->atk_inc = syn_time_inc(p.atk, 65535);
        v->dec_inc = syn_time_inc_sc(p.dec, 65535 - v->sus_level > 0 ? 65535 - v->sus_level : 1, dscale);
        v->mdec_inc = p.mdec ? syn_time_inc_sc(p.mdec, 65535 - 16384, dscale) : 0;
    }
    {
        uint32_t n = syn_active_voices(s);
        if (n > s->peak) s->peak = n;
    }
}

static inline void syn_cc(syn_t *s, uint8_t chn, uint8_t cc, uint8_t val) {
    syn_chan_t *c = &s->ch[chn];
    uint32_t i;
    switch (cc) {
    case 1:   c->mod = val; break;
    case 6:   /* data entry MSB: pitch bend range via RPN 0 */
        c->data_msb = val;
        if (c->rpn_msb == 0u && c->rpn_lsb == 0u) {
            c->bend_range = (val > 24u) ? 24u : val;
            syn_update_bend(c);
        }
        break;
    case 7:   c->vol = val; break;
    case 10:  c->pan = val; break;
    case 11:  c->expr = val; break;
    case 64:
        c->sustain = val;
        if (val < 64u) {
            for (i = 0; i < SYN_VOICES; i++) {
                syn_voice_t *v = &s->v[i];
                if (v->active && v->ch == chn && v->sustained) syn_voice_release(v);
            }
        }
        break;
    case 91:  c->reverb = val; break;
    case 100: c->rpn_lsb = val; break;
    case 101: c->rpn_msb = val; break;
    case 120: /* all sound off */
        for (i = 0; i < SYN_VOICES; i++) if (s->v[i].ch == chn) s->v[i].active = 0;
        break;
    case 121: /* reset all controllers */
        c->expr = 127; c->sustain = 0; c->mod = 0; c->bend = 0;
        syn_update_bend(c);
        break;
    case 123: /* all notes off */
        for (i = 0; i < SYN_VOICES; i++) {
            syn_voice_t *v = &s->v[i];
            if (v->active && v->ch == chn && !v->drum) syn_voice_release(v);
        }
        break;
    default:
        break;
    }
}

/* Apply one packed WinMM short message (MODM_DATA / midiOutShortMsg). */
static inline void syn_short(syn_t *s, uint32_t dw) {
    uint8_t status, d1, d2, chn;
    if (dw & 0x80u) {
        status = (uint8_t)(dw & 0xFFu);
        d1 = (uint8_t)((dw >> 8) & 0x7Fu);
        d2 = (uint8_t)((dw >> 16) & 0x7Fu);
        if (status >= 0xF0u) return;
        s->rs = status;
    } else {
        status = s->rs;
        if (status == 0u) return;
        d1 = (uint8_t)(dw & 0x7Fu);
        d2 = (uint8_t)((dw >> 8) & 0x7Fu);
    }
    chn = (uint8_t)(status & 0x0Fu);
    switch (status & 0xF0u) {
    case 0x80: syn_note_off(s, chn, d1); break;
    case 0x90: syn_note_on(s, chn, d1, d2); break;
    case 0xB0: syn_cc(s, chn, d1, d2); break;
    case 0xC0: s->ch[chn].program = d1; break;
    case 0xE0:
        s->ch[chn].bend = (int16_t)((((int32_t)d2 << 7) | (int32_t)d1) - 8192);
        syn_update_bend(&s->ch[chn]);
        break;
    default:
        break;                               /* aftertouch: ignored */
    }
}

/* SysEx: GM System On and master volume. */
static inline void syn_sysex(syn_t *s, const uint8_t *d, uint32_t len) {
    if (len >= 6u && d[0] == 0xF0u && d[1] == 0x7Eu && d[3] == 0x09u && d[4] == 0x01u) {
        syn_reset(s);
    } else if (len >= 8u && d[0] == 0xF0u && d[1] == 0x7Fu && d[3] == 0x04u && d[4] == 0x01u) {
        s->master = ((int32_t)(d[6] & 0x7Fu) * SYN_DEFAULT_MASTER) / 127;
    }
}

/* ---- rendering ------------------------------------------------------------ */
static inline int32_t syn_q15_curve(uint8_t v) {
    /* squared curve, 0..127 -> Q15 */
    return ((int32_t)v * (int32_t)v * 32767) / (127 * 127);
}

static inline void syn_voice_gains(const syn_t *s, syn_voice_t *v) {
    const syn_chan_t *c = &s->ch[v->ch];
    int32_t g = syn_q15_curve(v->vel);
    uint32_t pidx;
    g = (g * syn_q15_curve(c->vol)) >> 15;
    g = (g * syn_q15_curve(c->expr)) >> 15;
    g = (g * 11000) >> 15;                             /* per-voice headroom */
    pidx = ((uint32_t)(c->pan > 127u ? 127u : c->pan) * 1024u) / 127u;
    v->gs = (g * (int32_t)(c->reverb > 127u ? 127u : c->reverb)) / 127;
    v->gr = (g * (int32_t)g_syn_sine[pidx]) >> 15;
    v->gl = (g * (int32_t)g_syn_sine[(pidx + 1024u) & (SYN_SINE_SIZE - 1u)]) >> 15;
}

static inline void syn_render_voice(
    syn_t *s, syn_voice_t *v, int32_t *acc, int32_t *send, uint32_t frames)
{
    const syn_chan_t *c = &s->ch[v->ch];
    uint32_t cinc, minc, i;
    uint64_t t;
    int32_t fbmul = (int32_t)v->p.fb * 4096;

    t = ((uint64_t)v->cinc * c->bendf) >> 16;
    t = (t * v->pm) >> 16;
    cinc = (t > 0x7FFFFFFFull) ? 0x7FFFFFFFu : (uint32_t)t;
    t = ((uint64_t)v->minc * c->bendf) >> 16;
    minc = (t > 0x7FFFFFFFull) ? 0x7FFFFFFFu : (uint32_t)t;
    if (v->pm > 65536u) v->pm = 65536u + (((v->pm - 65536u) * 14u) >> 4);

    syn_voice_gains(s, v);

    for (i = 0; i < frames; i++) {
        int32_t m, cs, out, e15, k;

        switch (v->stage) {
        case SYN_ST_ATK:
            v->env += v->atk_inc;
            if (v->env >= 65535) { v->env = 65535; v->stage = SYN_ST_DEC; }
            break;
        case SYN_ST_DEC:
            v->env -= v->dec_inc;
            if (v->env <= v->sus_level) {
                v->env = v->sus_level;
                if (v->sus_level == 0) { v->active = 0; return; }
                v->stage = SYN_ST_SUS;
            }
            break;
        case SYN_ST_REL:
            v->env -= v->rel_inc;
            if (v->env <= 0) { v->env = 0; v->active = 0; return; }
            break;
        default:
            break;
        }
        if (v->mdec_inc && v->menv > 16384) {
            v->menv -= v->mdec_inc;
            if (v->menv < 16384) v->menv = 16384;
        }

        v->mphase += minc;
        v->cphase += cinc;
        m = g_syn_sine[(v->mphase + (uint32_t)(v->fbprev * fbmul)) >> 20];
        v->fbprev = m;
        k = (int32_t)(((uint32_t)v->p.idx * (uint32_t)v->menv) >> 16) * 245;
        cs = g_syn_sine[(v->cphase + (uint32_t)(m * k)) >> 20];

        e15 = v->env >> 1;
        e15 = (e15 * e15) >> 15;
        out = (cs * e15) >> 15;
        if (v->p.noise) {
            int32_t nz = (int32_t)(int16_t)(syn_rand(s) >> 16);
            out = (out * (255 - (int32_t)v->p.noise) + ((nz * e15) >> 15) * (int32_t)v->p.noise) >> 8;
        }
        acc[i * 2u]      += (out * v->gl) >> 15;
        acc[i * 2u + 1u] += (out * v->gr) >> 15;
        send[i]          += (out * v->gs) >> 15;
    }
}

static inline int16_t syn_limit(int32_t x) {
    int32_t a = x < 0 ? -x : x;
    if (a > 20000) {
        uint32_t over = (uint32_t)(a - 20000);
        if (over > 131072u) over = 131072u;
        a = 20000 + (int32_t)((over * 12767u) / (over + 12767u));
    }
    return (int16_t)(x < 0 ? -a : a);
}

/* True while anything can still make sound (voices, or the reverb tail). */
static inline uint32_t syn_busy(const syn_t *s) {
    return (syn_active_voices(s) != 0u || s->tail != 0u) ? 1u : 0u;
}

/* Render `frames` stereo frames (interleaved L,R int16) into out. */
static inline void syn_render(syn_t *s, int16_t *out, uint32_t frames) {
    int32_t acc[SYN_BLOCK * 2u];
    int32_t send[SYN_BLOCK];
    uint32_t done = 0;

    while (done < frames) {
        uint32_t n = frames - done, i;
        uint32_t voices = 0u;
        if (n > SYN_BLOCK) n = SYN_BLOCK;
        for (i = 0; i < n * 2u; i++) acc[i] = 0;
        for (i = 0; i < n; i++) send[i] = 0;
        for (i = 0; i < SYN_VOICES; i++) {
            if (s->v[i].active) {
                syn_render_voice(s, &s->v[i], acc, send, n);
                voices++;
            }
        }
        if (syn_active_voices(s) != 0u || voices != 0u) {
            s->tail = SYN_TAIL_FRAMES;
        }
        if (s->tail != 0u) {
            for (i = 0; i < n; i++) {
                int32_t wl, wr;
                syn_reverb_run(&s->rv, send[i], &wl, &wr);
                acc[i * 2u]      += wl;
                acc[i * 2u + 1u] += wr;
            }
            if (voices == 0u) {
                s->tail = (s->tail > n) ? s->tail - n : 0u;
                if (s->tail == 0u) syn_reverb_flush(&s->rv);
            }
        }
        for (i = 0; i < n * 2u; i++) {
            out[(done * 2u) + i] = syn_limit((int32_t)(((int64_t)acc[i] * (int64_t)s->master) >> 15));
        }
        done += n;
    }
}

/* =========================================================================
 * Timestamped events
 *
 * Messages are stamped on arrival (in 48 kHz frame units of a free-running
 * clock) and applied at their exact sample position while rendering, so the
 * spacing between notes survives late wake-ups and bursty senders.
 * ========================================================================= */
#define SYN_EVQ_SIZE 1024u

typedef struct syn_event {
    uint32_t when;
    uint32_t msg;
    uint8_t  sxlen;                     /* nonzero: SysEx of this many bytes in sx[] */
    uint8_t  sx[8];
} syn_event_t;

typedef struct syn_evq {
    uint32_t    head, tail;             /* free-running counters */
    uint32_t    last_when;
    uint32_t    dropped;
    syn_event_t e[SYN_EVQ_SIZE];
} syn_evq_t;

static inline uint32_t syn_evq_count(const syn_evq_t *q) {
    return q->tail - q->head;
}

/* Returns 0 (and counts a drop) when full. Stamps never go backwards. */
static inline int syn_evq_push(
    syn_evq_t *q, uint32_t when, uint32_t msg, const uint8_t *sx, uint32_t sxlen)
{
    syn_event_t *e;
    uint32_t i;
    if (syn_evq_count(q) >= SYN_EVQ_SIZE) {
        q->dropped++;
        return 0;
    }
    if (syn_evq_count(q) != 0u && (int32_t)(when - q->last_when) < 0)
        when = q->last_when;
    q->last_when = when;
    e = &q->e[q->tail % SYN_EVQ_SIZE];
    e->when  = when;
    e->msg   = msg;
    e->sxlen = 0;
    if (sx && sxlen != 0u && sxlen <= sizeof(e->sx)) {
        for (i = 0; i < sxlen; i++) e->sx[i] = sx[i];
        e->sxlen = (uint8_t)sxlen;
    }
    q->tail++;
    return 1;
}

/*
 * Render `frames` frames covering timeline positions [pos, pos + frames), applying
 * every queued event whose stamp falls inside. Events stamped before `pos` (late)
 * are applied at the start of the block. Events after the block stay queued.
 */
static inline void syn_render_timed(
    syn_t *s, syn_evq_t *q, uint32_t pos, int16_t *out, uint32_t frames)
{
    uint32_t cur = 0u;
    while (cur < frames) {
        uint32_t seg_end = frames;
        while (q->head != q->tail) {
            const syn_event_t *e = &q->e[q->head % SYN_EVQ_SIZE];
            int32_t rel = (int32_t)(e->when - (pos + cur));
            if (rel <= 0) {
                if (e->sxlen) syn_sysex(s, e->sx, e->sxlen);
                else          syn_short(s, e->msg);
                q->head++;
                continue;
            }
            if ((uint32_t)rel < frames - cur) seg_end = cur + (uint32_t)rel;
            break;
        }
        if (seg_end > cur) {
            syn_render(s, out + cur * 2u, seg_end - cur);
            cur = seg_end;
        }
    }
}

#endif /* HDANT4_SYNTH_H */
