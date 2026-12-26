/* Native PSP Nitro Sound Engine (ARM7 SSEQ / SBNK / SWAR / PSG / Noise / PCM Stream).
 * Consumes SNDCommand lists directly from SndCommand.cpp (zero ARM7 CPU emulation!) and
 * mixes 16 DS sound channels natively on a dedicated PSP audio thread at 44100 Hz stereo. */
#include <pspkernel.h>
#include <pspaudio.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "Nitro/SndDriver.hpp"
#include "psp_port.h"

#define AUDIO_RATE        44100
#define AUDIO_SAMPLES     512
#define TICK_SAMPLES      230    /* 44100 / 192 Hz ~= 229.69 samples per Nitro sound tick */
#define DS_SND_CLOCK      16756991.0f

/* IMA-ADPCM tables */
static const int8_t k_ima_idx[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static const int16_t k_ima_step[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,
    130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,
    1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,
    5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,
    27086,29794,32767
};

/* DS hardware channel (0..15) */
struct DsChannel {
    int active;
    int owner_player;   /* -1 = direct/stream, 0..15 = seq player */
    int owner_track;
    int priority;
    int type;           /* 0=PCM8, 1=PCM16, 2=ADPCM, 3=PSG, 4=NOISE */
    const uint8_t* data;
    uint32_t loop_start; /* in samples */
    uint32_t length;     /* total samples */
    int repeat_mode;     /* 0=manual, 1=loop, 2=oneshot */
    uint32_t pos_fp;     /* 20.12 fixed-point sample index */
    uint32_t step_fp;    /* 20.12 fixed-point step per output sample */
    int volume;          /* 0..127 */
    int pan;             /* 0..127 (64=center) */
    int duty;            /* PSG duty 0..7 */
    uint16_t lfsr;       /* noise state */
    /* ADPCM decoder state */
    int32_t adpcm_val;
    int32_t adpcm_prev;
    int32_t adpcm_idx;
    int32_t adpcm_loop_val;
    int32_t adpcm_loop_idx;
    uint32_t adpcm_cur_sample;
    /* Smoothed per-channel L/R gain (12-bit fixed point) for click-free ramping */
    int32_t smooth_gl;
    int32_t smooth_gr;
    /* Envelope (ADSR) in Nitro millibels (1/128 tenth-dB: 0 = max, -92544 = silence) */
    int env_stage;       /* 0=attack, 1=decay, 2=sustain, 3=release */
    int32_t env_db;      /* -92544 .. 0 */
    int env_attack;
    int env_decay;
    int env_sustain;
    int env_release;
    int note_len;        /* >0: ticks left, -1: tied/held, -2: one-shot until sample end */
    int base_key;
    int cur_key;
    int timer_base;
    float base_rate;
    /* Portamento / pitch sweep (192 Hz smooth glide in semitones toward cur_key) */
    float sweep_start;
    int sweep_len;
    int sweep_cnt;
    /* LFO vibrato / tremolo */
    int mod_depth;
    int mod_speed;
    int mod_type;
    int mod_range;
    int mod_delay;
    int mod_cnt;
    uint32_t mod_phase;
    int track_vol;
    int track_expr;
    int player_vol;
};

struct DsTrack {
    int active;
    const uint8_t* pc;
    const uint8_t* stack[4];
    uint8_t loop_cnt[4];
    int sp;
    int wait_ticks;
    int wait_ch;         /* >=0: wait until one-shot channel finishes (len==0 & note_wait) */
    int cmp_flag;
    int prg;
    int vol;
    int expr;
    int pan;
    int pitch_bend;
    int pitch_range;
    int transpose;
    int priority;
    int muted;
    int tie;
    int note_wait;
    int porta_key;
    int porta_sw;
    int porta_time;
    int sweep_pitch;
    int mod_depth;
    int mod_speed;
    int mod_type;
    int mod_range;
    int mod_delay;
    int attack, decay, sustain, release;
};

struct DsPlayer {
    int active;
    int paused;
    const uint8_t* base;
    const SNDBankData* bank;
    int tempo;
    int tempo_ratio; /* 256 = 1.0x */
    int tempo_acc;
    int volume;      /* 0..127 */
    int priority;
    uint32_t tick_counter;
    uint16_t alloc_ch_mask;
    DsTrack tracks[16];
};

static SNDSharedWork* g_shared = NULL;
static DsChannel g_ch[16];
static DsPlayer  g_pl[16];
static volatile int g_audio_running = 0;
static SceUID g_audio_th = -1;
static SceUID g_snd_sema = -1;
static int16_t g_mix_buf[2][AUDIO_SAMPLES * 2] __attribute__((aligned(64)));

/* Semitone ratio table: 2^((k - 60) / 12), Nitro sustain dB, LFO sine & quadratic volume tables */
#define ENV_DB_MIN (-723 * 128)
static float g_key_ratio[128];
static float g_lfo_sin[256];
static int32_t g_sustain_db[128];
static uint8_t g_vol_sq[128];

static inline int db_to_vol127(int32_t db)
{
    if (db >= 0) return 127;
    if (db <= SND_DECIBEL_MIN) return 0;
    return (int)SNDi_ChannelVolumeTable[db - SND_DECIBEL_MIN];
}

/* Exact Nitro ARM7 attack multiplier (0..255): env_db = -((-env_db * mult) >> 8) per 192Hz tick */
static inline int nitro_calc_attack(int a)
{
    static const uint8_t k_att_hi[19] = {
        146, 136, 127, 118, 109, 100, 91, 82, 73, 64, 55, 46, 37, 28, 19, 10, 4, 1, 0
    };
    if (a >= 127) return 0;
    if (a < 0) a = 0;
    if (a < 109) return 255 - a;
    return k_att_hi[a - 109];
}

/* Exact Nitro ARM7 decay/release step per 192Hz tick in 1/128 tenth-dB units */
static inline int32_t nitro_calc_decay(int d)
{
    if (d >= 127) return 0xFFFF;
    if (d == 126) return 0x3C00;
    if (d < 50)   return (d > 0) ? (d * 2 + 1) : 1;
    return 0x1E00 / (126 - d);
}

static void init_ima_table(void);

static void init_tables(void)
{
    init_ima_table();
    for (int k = 0; k < 128; k++)
        g_key_ratio[k] = powf(2.0f, ((float)k - 60.0f) * (1.0f / 12.0f));
    for (int i = 0; i < 256; i++)
        g_lfo_sin[i] = sinf((float)i * (6.2831853f / 256.0f));
    g_sustain_db[0] = ENV_DB_MIN;
    for (int s = 1; s < 128; s++) {
        /* Exact Nitro ARM7 DecibelSquare curve: 40 * log10(s / 127) = 2 * SNDi_DecibelTable[s] */
        int32_t db10 = (int32_t)SNDi_DecibelTable[s] * 2;
        if (db10 < SND_DECIBEL_MIN) db10 = SND_DECIBEL_MIN;
        if (db10 > 0) db10 = 0;
        g_sustain_db[s] = db10 << 7;
    }
    for (int v = 0; v < 128; v++)
        g_vol_sq[v] = (uint8_t)((v * v + 63) / 127);
}

static inline uint32_t rd_vlq(const uint8_t*& p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b = *p++;
        v = (v << 7) | (b & 0x7Fu);
        if (!(b & 0x80u)) break;
    }
    return v;
}

static inline uint16_t rd_u16(const uint8_t* p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_u24(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

static inline uint32_t rd_u32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Lookup instrument in SNDBankData for (prg, key) */
static int lookup_inst(const SNDBankData* bank, int prg, int key, SNDInstData* out)
{
    if (!bank || prg < 0 || (uint32_t)prg >= bank->instCount)
        return 0;
    uint32_t entry = bank->instOffsets[prg];
    uint8_t type = (uint8_t)(entry & 0xFFu);
    uint32_t ofs = entry >> 8;
    const uint8_t* base = (const uint8_t*)bank;
    if (type == 0 || type == SND_INST_NULL)
        return 0;
    if (type >= SND_INST_PCM && type <= SND_INST_DIRECT_PCM) {
        out->type = type;
        memcpy(&out->param, base + ofs, sizeof(SNDInstParam));
        return 1;
    }
    if (type == SND_INST_DRUM_SET) {
        const SNDDrumSet* ds = (const SNDDrumSet*)(base + ofs);
        if (key < ds->firstKey || key > ds->lastKey) return 0;
        *out = ds->insts[key - ds->firstKey];
        return out->type != 0 && out->type != SND_INST_NULL;
    }
    if (type == SND_INST_KEY_SPLIT) {
        const SNDKeySplit* ks = (const SNDKeySplit*)(base + ofs);
        for (int i = 0; i < 8; i++) {
            if (ks->lastKeys[i] == 0) break;
            if (key <= ks->lastKeys[i]) {
                *out = ks->insts[i];
                return out->type != 0 && out->type != SND_INST_NULL;
            }
        }
    }
    return 0;
}

static void adpcm_reset(DsChannel* ch)
{
    if (!ch->data) return;
    ch->adpcm_val = (int16_t)rd_u16(ch->data);
    ch->adpcm_prev = ch->adpcm_val;
    ch->adpcm_idx = ch->data[2] & 0x7F;
    if (ch->adpcm_idx > 88) ch->adpcm_idx = 88;
    ch->adpcm_cur_sample = 0;
    ch->adpcm_loop_val = ch->adpcm_val;
    ch->adpcm_loop_idx = ch->adpcm_idx;
}

/* One IMA step for every (index, nibble): (difference << 8) | next index */
static int32_t g_ima_tab[89 * 16];

static void init_ima_table(void)
{
    for (int i = 0; i < 89; i++) {
        for (int nib = 0; nib < 16; nib++) {
            int step = k_ima_step[i];
            int diff = step >> 3;
            if (nib & 1) diff += step >> 2;
            if (nib & 2) diff += step >> 1;
            if (nib & 4) diff += step;
            if (nib & 8) diff = -diff;
            int next = i + k_ima_idx[nib & 7];
            if (next < 0)  next = 0;
            if (next > 88) next = 88;
            g_ima_tab[i * 16 + nib] = diff * 256 + next;
        }
    }
}

/* Adds an ADPCM channel to the mix. Music plays up to a dozen of these at once, at up to 6 source samples per output
 * sample, so the decoder's state stays in registers. Gains are 20.12 fixed point and move by dgl/dgr per sample. */
static __attribute__((noinline)) void mix_adpcm(DsChannel* ch, int32_t* acc_l, int32_t* acc_r, int chunk,
                                                int32_t gl_fp, int32_t gr_fp, int32_t dgl_fp, int32_t dgr_fp)
{
    const uint8_t* data = ch->data + 4;
    const int32_t* tab = g_ima_tab;
    uint32_t len = ch->length, lstart = ch->loop_start;
    uint32_t llen = (len > lstart) ? (len - lstart) : 1u;
    int rep = (ch->repeat_mode == 1 && len > lstart);
    uint32_t p = ch->pos_fp, step = ch->step_fp;
    int32_t val = ch->adpcm_val, prev = ch->adpcm_prev, st = ch->adpcm_idx;
    uint32_t cs = ch->adpcm_cur_sample;

    for (int s = 0; s < chunk; s++) {
        uint32_t idx = p >> 12;
        if (__builtin_expect(idx >= len, 0)) {
            if (!rep) {
                ch->active = 0;
                break;
            }
            while (idx >= len) idx -= llen;
            p = (idx << 12) | (p & 0xFFFu);
            val = prev = ch->adpcm_loop_val;
            st = ch->adpcm_loop_idx;
            cs = lstart;
        }
        uint32_t need = (idx + 1u < len) ? (idx + 1u) : idx;
        while (cs <= need) {
            if (__builtin_expect(cs == lstart, 0)) {
                ch->adpcm_loop_val = val;
                ch->adpcm_loop_idx = st;
            }
            uint32_t nib = ((uint32_t)data[cs >> 1] >> ((cs & 1u) * 4u)) & 0xFu;
            int32_t t = tab[(uint32_t)st * 16u + nib];
            prev = val;
            val += t >> 8;
            st = t & 0xFF;
            val = (val < -32768) ? -32768 : val;
            val = (val > 32767) ? 32767 : val;
            cs++;
        }
        int32_t smp = prev + (((val - prev) * (int32_t)(p & 0xFFFu)) >> 12);
        acc_l[s] += (smp * (gl_fp >> 8)) >> 11;
        acc_r[s] += (smp * (gr_fp >> 8)) >> 11;
        gl_fp += dgl_fp;
        gr_fp += dgr_fp;
        p += step;
    }
    ch->pos_fp = p;
    ch->adpcm_val = val;
    ch->adpcm_prev = prev;
    ch->adpcm_idx = st;
    ch->adpcm_cur_sample = cs;
}

static int alloc_channel(int want_psg, int want_noise, int prio, uint16_t mask)
{
    int start = 0, end = 16;
    if (want_psg)   { start = 8;  end = 14; }
    if (want_noise) { start = 14; end = 16; }

    /* First prefer inactive channel */
    for (int i = start; i < end; i++) {
        if (mask && !(mask & (1u << i))) continue;
        if (!g_ch[i].active) return i;
    }
    /* Otherwise steal lowest priority or releasing channel */
    int best = -1, best_score = 99999;
    for (int i = start; i < end; i++) {
        if (mask && !(mask & (1u << i))) continue;
        if (g_ch[i].owner_player < 0) continue; /* never steal locked stream channel */
        int score = g_ch[i].priority * 4 + (g_ch[i].env_stage == 3 ? 0 : 100);
        if (score < best_score && g_ch[i].priority <= prio) {
            best_score = score;
            best = i;
        }
    }
    return best;
}

static inline void update_ch_pitch(DsChannel* ch, const DsTrack* tr)
{
    float offset = 0.0f;
    if (tr && tr->pitch_bend != 0)
        offset += ((float)tr->pitch_bend * (float)tr->pitch_range) * (1.0f / 128.0f);
    if (ch->sweep_len > 0 && ch->sweep_cnt < ch->sweep_len) {
        float rem = (float)(ch->sweep_len - ch->sweep_cnt) / (float)ch->sweep_len;
        offset += ch->sweep_start * rem;
    }
    if (ch->mod_depth > 0 && ch->mod_type == 0 && ch->mod_cnt >= ch->mod_delay) {
        /* Nitro sine LFO in semitones: range * (depth/127) */
        uint32_t ph = (ch->mod_phase >> 8) & 0xFFu;
        offset += g_lfo_sin[ph] * ((float)ch->mod_depth * (1.0f / 127.0f)) * (float)ch->mod_range;
    }

    if (ch->type == 3) {
        float semi = (float)ch->cur_key + offset;
        float freq = 440.0f * powf(2.0f, (semi - 69.0f) * (1.0f / 12.0f));
        ch->step_fp = (uint32_t)((freq * 8.0f / (float)AUDIO_RATE) * 4096.0f);
    } else if (ch->type == 4) {
        float semi = (float)ch->cur_key + offset;
        float freq = 440.0f * powf(2.0f, (semi - 69.0f) * (1.0f / 12.0f)) * 4.0f;
        ch->step_fp = (uint32_t)((freq / (float)AUDIO_RATE) * 4096.0f);
    } else {
        float pitch;
        if (offset == 0.0f) {
            pitch = g_key_ratio[ch->cur_key] / g_key_ratio[ch->base_key];
        } else {
            float semi = (float)ch->cur_key + offset;
            pitch = powf(2.0f, (semi - (float)ch->base_key) * (1.0f / 12.0f));
        }
        float rate = ch->base_rate * pitch;
        ch->step_fp = (uint32_t)((rate / (float)AUDIO_RATE) * 4096.0f);
    }
    if (ch->step_fp == 0) ch->step_fp = 1;
}

static void setup_ch_sweep(DsChannel* ch, const DsPlayer* pl, DsTrack* tr, int eff_key, int len)
{
    ch->sweep_start = 0.0f;
    ch->sweep_len = 0;
    ch->sweep_cnt = 0;

    int eff_tempo = (pl->tempo * pl->tempo_ratio) >> 8;
    if (eff_tempo < 1) eff_tempo = 120;

    /* Nitro ARM7: both portamento (0xC9/0xCE) and 0xE3 SWEEP_PITCH sweep FROM
     * (eff_key + sweep_pitch_64/64) TO eff_key so the note ends on pitch. */
    int sweep_pitch_64 = tr->sweep_pitch;
    if (tr->porta_sw)
        sweep_pitch_64 += (tr->porta_key - eff_key) << 6;

    if (sweep_pitch_64 != 0) {
        ch->sweep_start = (float)sweep_pitch_64 * (1.0f / 64.0f);
        if (tr->porta_time == 0) {
            int slen = (len > 0) ? ((len * 240) / eff_tempo) : 0;
            ch->sweep_len = slen;
        } else {
            /* Timed sweep: (abs(sweep_pitch_64) * porta_time^2) >> 11 in 192 Hz ticks */
            int abs_p = (sweep_pitch_64 < 0) ? -sweep_pitch_64 : sweep_pitch_64;
            int slen = (abs_p * tr->porta_time * tr->porta_time) >> 11;
            ch->sweep_len = (slen > 0) ? slen : 1;
        }
    }
    tr->porta_key = eff_key;
}

static void release_track_notes(int pl_idx, int tr_idx, int only_tied)
{
    for (int i = 0; i < 16; i++) {
        DsChannel* ch = &g_ch[i];
        if (ch->active && ch->owner_player == pl_idx && ch->owner_track == tr_idx) {
            if (only_tied && ch->note_len != -1) continue;
            ch->note_len = 0;
            ch->env_stage = 3;
        }
    }
}

static int start_note(int pl_idx, int tr_idx, int key, int vel, int len)
{
    DsPlayer* pl = &g_pl[pl_idx];
    DsTrack* tr = &pl->tracks[tr_idx];
    if (tr->muted || !pl->bank) return -1;

    int eff_key = key + tr->transpose;
    if (eff_key < 0) eff_key = 0;
    if (eff_key > 127) eff_key = 127;

    /* TIE mode: glide/re-pitch existing tied note on this track instead of spawning a new voice */
    if (tr->tie) {
        for (int i = 0; i < 16; i++) {
            DsChannel* ch = &g_ch[i];
            if (ch->active && ch->owner_player == pl_idx && ch->owner_track == tr_idx && ch->env_stage < 3) {
                ch->cur_key = eff_key;
                ch->volume = vel;
                ch->note_len = -1;
                setup_ch_sweep(ch, pl, tr, eff_key, len);
                update_ch_pitch(ch, tr);
                return i;
            }
        }
    }

    SNDInstData inst;
    if (!lookup_inst(pl->bank, tr->prg, eff_key, &inst))
        return -1;

    int want_psg = (inst.type == SND_INST_PSG);
    int want_noise = (inst.type == SND_INST_NOISE);
    int ci = alloc_channel(want_psg, want_noise, pl->priority + tr->priority, pl->alloc_ch_mask);
    if (ci < 0) return -1;

    DsChannel* ch = &g_ch[ci];
    memset(ch, 0, sizeof(*ch));
    ch->owner_player = pl_idx;
    ch->owner_track = tr_idx;
    ch->priority = pl->priority + tr->priority;
    ch->base_key = inst.param.originalKey ? inst.param.originalKey : 60;
    ch->cur_key = eff_key;
    ch->volume = vel;
    ch->track_vol = tr->vol;
    ch->track_expr = tr->expr;
    ch->player_vol = pl->volume;
    ch->pan = (tr->pan + inst.param.pan) - 64;
    if (ch->pan < 0) ch->pan = 0;
    if (ch->pan > 127) ch->pan = 127;
    ch->env_stage = 0;
    ch->env_attack  = (tr->attack  >= 0) ? tr->attack  : inst.param.attack;
    ch->env_decay   = (tr->decay   >= 0) ? tr->decay   : inst.param.decay;
    ch->env_sustain = (tr->sustain >= 0) ? tr->sustain : inst.param.sustain;
    ch->env_release = (tr->release >= 0) ? tr->release : inst.param.release;
    ch->env_db = (ch->env_attack >= 127) ? 0 : ENV_DB_MIN;
    if (ch->env_attack >= 127) ch->env_stage = 1;
    ch->mod_depth = tr->mod_depth;
    ch->mod_speed = tr->mod_speed;
    ch->mod_type  = tr->mod_type;
    ch->mod_range = tr->mod_range;
    ch->mod_delay = tr->mod_delay;

    setup_ch_sweep(ch, pl, tr, eff_key, len);

    if (want_psg) {
        ch->type = 3;
        ch->duty = inst.param.wave & 7;
        ch->note_len = tr->tie ? -1 : (len > 0 ? len : -2);
        update_ch_pitch(ch, tr);
        ch->active = 1;
        return ci;
    }
    if (want_noise) {
        ch->type = 4;
        ch->lfsr = 0x7FFFu;
        ch->note_len = tr->tie ? -1 : (len > 0 ? len : -2);
        update_ch_pitch(ch, tr);
        ch->active = 1;
        return ci;
    }

    /* PCM / ADPCM sample from SNDWaveArc */
    const uint8_t* wave_hdr = NULL;
    if (inst.type == SND_INST_DIRECT_PCM)
        return -1;
    if (inst.param.waveArc >= 4) return -1;
    SNDWaveArc* wa = pl->bank->waveArcs[inst.param.waveArc].waveArc;
    if (!wa || inst.param.wave >= wa->waveCount) return -1;
    uint32_t wofs = wa->waveOffsets[inst.param.wave];
    if (wofs == 0) return -1;
    wave_hdr = (wofs < 0x02000000u) ? ((const uint8_t*)wa + wofs) : (const uint8_t*)(uintptr_t)wofs;

    /* SWAV header: u8 type, u8 loop, u16 rate, u16 timer, u16 loopStart(words), u32 nonLoopLen(words) */
    uint8_t wtype = wave_hdr[0];
    uint8_t wloop = wave_hdr[1];
    uint16_t wrate = rd_u16(wave_hdr + 2);
    uint16_t wloop_w = rd_u16(wave_hdr + 6);
    uint32_t wlen_w  = rd_u32(wave_hdr + 8);
    if (wrate == 0) wrate = 16000;

    ch->type = wtype;
    ch->data = wave_hdr + 12;
    ch->base_rate = (float)wrate;
    ch->repeat_mode = wloop ? 1 : 2;
    if (wtype == 0) {
        ch->loop_start = (uint32_t)wloop_w * 4u;
        ch->length = ((uint32_t)wloop_w + wlen_w) * 4u;
    } else if (wtype == 1) {
        ch->loop_start = (uint32_t)wloop_w * 2u;
        ch->length = ((uint32_t)wloop_w + wlen_w) * 2u;
    } else {
        ch->loop_start = (wloop_w > 0) ? (((uint32_t)wloop_w - 1u) * 8u) : 0u;
        ch->length = ((uint32_t)wloop_w + wlen_w - 1u) * 8u;
        adpcm_reset(ch);
    }
    if (ch->length == 0) return -1;

    /* Nitro ARM7: len == 0 has no countdown release (-2); note_wait parks on wait_ch until
     * one-shot sample ends, decay reaches silence, channel is stolen, or STOP_SEQ stops the player. */
    if (tr->tie) ch->note_len = -1;
    else if (len > 0) ch->note_len = len;
    else ch->note_len = -2;

    update_ch_pitch(ch, tr);
    ch->pos_fp = 0;
    ch->active = 1;
    return ci;
}

static uint32_t g_snd_rng = 0x12345678u;
static inline int16_t snd_rand_range(int16_t lo, int16_t hi)
{
    g_snd_rng = g_snd_rng * 1664525u + 1013904223u;
    if (hi <= lo) return lo;
    uint32_t span = (uint32_t)((int32_t)hi - (int32_t)lo + 1);
    return (int16_t)((int32_t)lo + (int32_t)((g_snd_rng >> 16) % span));
}

/* Enemies hop to the music: they look at variables that the sequences set. The mixer's thread is not tied to the game's
 * frames, so while the bot plays the sequences have variables of their own and the game sees the ones from their start. */
static s16 g_bot_vars[16][16];

static inline s16* get_seq_var(int pl_idx, uint8_t var)
{
    if (!g_shared || var >= 32) return NULL;
    if (var < 16 && psp_bot_active()) return &g_bot_vars[pl_idx][var];
    return (var < 16) ? &g_shared->players[pl_idx].variables[var]
                      : &g_shared->globalVariables[var - 16];
}

/* Read an SSEQ argument whose encoding may be overridden by 0xA0 (RANDOM) or 0xA1 (FROM_VAR).
 * arg_kind: 0=u8, 1=s8, 2=u16, 3=s16, 4=VLQ. */
static int32_t read_arg_ov(int pl_idx, const uint8_t*& p, int arg_kind, int ov_mode)
{
    if (ov_mode == 1) {
        int16_t lo = (int16_t)rd_u16(p); p += 2;
        int16_t hi = (int16_t)rd_u16(p); p += 2;
        return (int32_t)snd_rand_range(lo, hi);
    }
    if (ov_mode == 2) {
        uint8_t var = *p++;
        s16* vp = get_seq_var(pl_idx, var);
        return vp ? (int32_t)(*vp) : 0;
    }
    switch (arg_kind) {
    case 0: return (int32_t)(*p++);
    case 1: return (int32_t)(int8_t)(*p++);
    case 2: { uint16_t v = rd_u16(p); p += 2; return (int32_t)v; }
    case 3: { int16_t  v = (int16_t)rd_u16(p); p += 2; return (int32_t)v; }
    default: return (int32_t)rd_vlq(p);
    }
}

static void exec_seq_op(int pl_idx, int tr_idx, int exec, int ov_mode)
{
    DsPlayer* pl = &g_pl[pl_idx];
    DsTrack* tr = &pl->tracks[tr_idx];
    uint8_t op = *tr->pc++;

    if (op < 0x80) {
        uint8_t vel = *tr->pc++;
        int32_t len = read_arg_ov(pl_idx, tr->pc, 4, ov_mode);
        if (exec) {
            int ci = start_note(pl_idx, tr_idx, op, vel, (int)len);
            if (tr->note_wait) {
                if (len > 0) {
                    tr->wait_ticks = (int)len;
                } else if (ci >= 0 && g_ch[ci].note_len == -2) {
                    tr->wait_ch = ci;
                }
            }
        }
        return;
    }

    switch (op) {
    case 0x80: /* WAIT */
    {
        int32_t w = read_arg_ov(pl_idx, tr->pc, 4, ov_mode);
        if (exec) tr->wait_ticks = (int)(w > 0 ? w : 0);
        break;
    }
    case 0x81: /* PRG */
    {
        int32_t prg = read_arg_ov(pl_idx, tr->pc, 4, ov_mode);
        if (exec) tr->prg = (int)prg;
        break;
    }
    case 0x93: /* OPEN_TRACK */
    {
        uint8_t tn = *tr->pc++;
        uint32_t ofs = rd_u24(tr->pc); tr->pc += 3;
        if (exec && tn < 16 && pl->base) {
            DsTrack* nt = &pl->tracks[tn];
            memset(nt, 0, sizeof(*nt));
            nt->active = 1;
            nt->pc = pl->base + ofs;
            nt->wait_ch = -1;
            nt->cmp_flag = 1;
            nt->vol = 127; nt->expr = 127; nt->pan = 64; nt->pitch_range = 2; nt->note_wait = 1;
            nt->porta_key = 60; nt->mod_speed = 16; nt->mod_range = 1;
            nt->attack = nt->decay = nt->sustain = nt->release = -1;
        }
        break;
    }
    case 0x94: /* JUMP */
    {
        uint32_t ofs = rd_u24(tr->pc); tr->pc += 3;
        if (exec && pl->base) tr->pc = pl->base + ofs;
        break;
    }
    case 0x95: /* CALL */
    {
        uint32_t ofs = rd_u24(tr->pc); tr->pc += 3;
        if (exec && tr->sp < 4 && pl->base) {
            tr->stack[tr->sp++] = tr->pc;
            tr->pc = pl->base + ofs;
        }
        break;
    }
    case 0xA0: /* RANDOM prefix */
        exec_seq_op(pl_idx, tr_idx, exec, 1);
        break;
    case 0xA1: /* FROM_VAR prefix */
        exec_seq_op(pl_idx, tr_idx, exec, 2);
        break;
    case 0xA2: /* IF prefix */
        exec_seq_op(pl_idx, tr_idx, exec && (tr->cmp_flag != 0), ov_mode);
        break;
    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6:
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD:
    {
        uint8_t var = *tr->pc++;
        int16_t val = (int16_t)read_arg_ov(pl_idx, tr->pc, 3, ov_mode);
        if (exec) {
            s16* vp = get_seq_var(pl_idx, var);
            if (vp) {
                int16_t cur = *vp;
                switch (op) {
                case 0xB0: *vp = val; break;
                case 0xB1: *vp = (s16)(cur + val); break;
                case 0xB2: *vp = (s16)(cur - val); break;
                case 0xB3: *vp = (s16)(cur * val); break;
                case 0xB4: if (val != 0) *vp = (s16)(cur / val); break;
                case 0xB5: *vp = (val >= 0) ? (s16)(cur << val) : (s16)(cur >> (-val)); break;
                case 0xB6: *vp = (val >= 0) ? snd_rand_range(0, val) : (s16)(-snd_rand_range(0, (int16_t)(-val))); break;
                case 0xB8: tr->cmp_flag = (cur == val); break;
                case 0xB9: tr->cmp_flag = (cur >= val); break;
                case 0xBA: tr->cmp_flag = (cur >  val); break;
                case 0xBB: tr->cmp_flag = (cur <= val); break;
                case 0xBC: tr->cmp_flag = (cur <  val); break;
                case 0xBD: tr->cmp_flag = (cur != val); break;
                }
            }
        }
        break;
    }
    case 0xC0: /* PAN */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->pan = (int)(v & 0x7F);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    g_ch[i].pan = tr->pan;
        }
        break;
    }
    case 0xC1: /* VOLUME */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->vol = (int)(v & 0x7F);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    g_ch[i].track_vol = tr->vol;
        }
        break;
    }
    case 0xC2: /* MASTER_VOL */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            pl->volume = (int)(v & 0x7F);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx)
                    g_ch[i].player_vol = pl->volume;
        }
        break;
    }
    case 0xC3: /* TRANSPOSE */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 1, ov_mode);
        if (exec) tr->transpose = (int)(int8_t)v;
        break;
    }
    case 0xC4: /* PITCH_BEND */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 1, ov_mode);
        if (exec) {
            tr->pitch_bend = (int)(int8_t)v;
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    update_ch_pitch(&g_ch[i], tr);
        }
        break;
    }
    case 0xC5: /* BEND_RANGE */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) tr->pitch_range = (int)(v & 0xFF);
        break;
    }
    case 0xC6: /* PRIORITY */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) tr->priority = (int)(v & 0xFF);
        break;
    }
    case 0xC7: /* NOTE_WAIT */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) tr->note_wait = (v != 0);
        break;
    }
    case 0xC8: /* TIE */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->tie = (v != 0);
            release_track_notes(pl_idx, tr_idx, 0);
        }
        break;
    }
    case 0xC9: /* PORTA_KEY: sets starting key & enables portamento until 0xCE 0 */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->porta_key = (int)(v & 0x7F);
            tr->porta_sw = 1;
        }
        break;
    }
    case 0xCA:
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->mod_depth = (int)(v & 0xFF);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    g_ch[i].mod_depth = tr->mod_depth;
        }
        break;
    }
    case 0xCB:
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->mod_speed = (int)(v & 0xFF);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    g_ch[i].mod_speed = tr->mod_speed;
        }
        break;
    }
    case 0xCC:
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->mod_type = (int)(v & 0xFF);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    g_ch[i].mod_type = tr->mod_type;
        }
        break;
    }
    case 0xCD:
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->mod_range = (int)(v & 0xFF);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    g_ch[i].mod_range = tr->mod_range;
        }
        break;
    }
    case 0xCE: { int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode); if (exec) tr->porta_sw  = (v != 0); break; }
    case 0xCF: { int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode); if (exec) tr->porta_time = (int)(v & 0xFF); break; }
    case 0xD0: { int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode); if (exec) tr->attack  = (int)(v & 0x7F); break; }
    case 0xD1: { int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode); if (exec) tr->decay   = (int)(v & 0x7F); break; }
    case 0xD2: { int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode); if (exec) tr->sustain = (int)(v & 0x7F); break; }
    case 0xD3: { int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode); if (exec) tr->release = (int)(v & 0x7F); break; }
    case 0xD4: /* LOOP_START */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec && tr->sp < 4) {
            tr->loop_cnt[tr->sp] = (uint8_t)(v & 0xFF);
            tr->stack[tr->sp++] = tr->pc;
        }
        break;
    }
    case 0xD5: /* EXPRESSION */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        if (exec) {
            tr->expr = (int)(v & 0x7F);
            for (int i = 0; i < 16; i++)
                if (g_ch[i].active && g_ch[i].owner_player == pl_idx && g_ch[i].owner_track == tr_idx)
                    g_ch[i].track_expr = tr->expr;
        }
        break;
    }
    case 0xD6: /* PRINTVAR */
        (void)read_arg_ov(pl_idx, tr->pc, 0, ov_mode);
        break;
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: /* 2-byte args: mod_delay, tempo, sweep_pitch */
    {
        int32_t v = read_arg_ov(pl_idx, tr->pc, 3, ov_mode);
        if (exec) {
            if (op == 0xE0) tr->mod_delay = (int)(v > 0 ? v : 0);
            else if (op == 0xE1) pl->tempo = (v > 0) ? (int)v : 120;
            else if (op == 0xE3) tr->sweep_pitch = (int)(int16_t)v;
        }
        break;
    }
    case 0xFC: /* LOOP_END */
        if (exec && tr->sp > 0) {
            uint8_t& c = tr->loop_cnt[tr->sp - 1];
            if (c == 0) {
                tr->pc = tr->stack[tr->sp - 1];
            } else if (--c > 0) {
                tr->pc = tr->stack[tr->sp - 1];
            } else {
                tr->sp--;
            }
        }
        break;
    case 0xFD: /* RET */
        if (exec && tr->sp > 0) tr->pc = tr->stack[--tr->sp];
        break;
    case 0xFE: /* ALLOC_TRACKS */
        tr->pc += 2;
        break;
    case 0xFF: /* FIN */
        if (exec) {
            tr->active = 0;
            release_track_notes(pl_idx, tr_idx, 1); /* only release tied notes; let finite/one-shot finish! */
        }
        break;
    default:
        if (exec) {
            tr->active = 0;
            release_track_notes(pl_idx, tr_idx, 1);
        }
        break;
    }
}

static void tick_track(int pl_idx, int tr_idx)
{
    DsPlayer* pl = &g_pl[pl_idx];
    DsTrack* tr = &pl->tracks[tr_idx];
    if (!tr->active || !tr->pc) return;
    if (tr->wait_ch >= 0) {
        DsChannel* wc = &g_ch[tr->wait_ch];
        if (wc->active && wc->owner_player == pl_idx && wc->owner_track == tr_idx)
            return;
        tr->wait_ch = -1;
    }
    if (tr->wait_ticks > 0) {
        tr->wait_ticks--;
        if (tr->wait_ticks > 0) return;
    }

    for (int safety = 0; safety < 64 && tr->active && tr->wait_ticks == 0 && tr->wait_ch < 0; safety++)
        exec_seq_op(pl_idx, tr_idx, 1, 0);
}

static void tick_sequencers(void)
{
    uint32_t pl_mask = 0;
    for (int i = 0; i < 16; i++) {
        DsPlayer* pl = &g_pl[i];
        if (!pl->active) continue;
        if (pl->paused) { pl_mask |= (1u << i); continue; }

        int step_tempo = (pl->tempo * pl->tempo_ratio) >> 8;
        if (step_tempo < 1) step_tempo = 1;
        pl->tempo_acc += step_tempo;
        while (pl->tempo_acc >= 240) {
            pl->tempo_acc -= 240;
            pl->tick_counter++;
            for (int c = 0; c < 16; c++) {
                DsChannel* ch = &g_ch[c];
                if (ch->active && ch->owner_player == i && ch->note_len > 0) {
                    if (--ch->note_len == 0)
                        ch->env_stage = 3; /* release */
                }
            }
            int any = 0;
            for (int t = 0; t < 16; t++) {
                if (pl->tracks[t].active) {
                    tick_track(i, t);
                    if (pl->tracks[t].active) any = 1;
                }
            }
            if (!any) {
                /* Release any stray tied or unbounded looping/PSG notes, and keep ticking finite note_len notes */
                int any_pending = 0;
                for (int c = 0; c < 16; c++) {
                    DsChannel* ch = &g_ch[c];
                    if (ch->active && ch->owner_player == i) {
                        if (ch->note_len == -1 ||
                            (ch->note_len == -2 && (ch->repeat_mode == 1 || ch->type >= 3))) {
                            ch->note_len = 0;
                            ch->env_stage = 3;
                        } else if (ch->note_len > 0) {
                            any_pending = 1;
                        }
                    }
                }
                if (!any_pending) {
                    pl->active = 0;
                    break;
                }
            }
        }
        if (pl->active) pl_mask |= (1u << i);
        if (g_shared) g_shared->players[i].tickCounter = pl->tick_counter;
    }

    /* Update channel Nitro ADSR dB envelopes, portamento sweeps, and LFO modulation (192 Hz) */
    uint16_t ch_mask = 0;
    for (int i = 0; i < 16; i++) {
        DsChannel* ch = &g_ch[i];
        if (!ch->active) continue;
        if (ch->owner_player >= 0) {
            int pitch_dirty = 0;
            if (ch->sweep_len > 0 && ch->sweep_cnt < ch->sweep_len) {
                ch->sweep_cnt++;
                pitch_dirty = 1;
            }
            if (ch->mod_depth > 0) {
                if (ch->mod_cnt < ch->mod_delay) {
                    ch->mod_cnt++;
                } else {
                    /* Exact Nitro ARM7 LFO rate: speed * 128 over 65536 = 6.0 Hz at speed=16 */
                    ch->mod_phase += (uint32_t)ch->mod_speed * 128u;
                    if (ch->mod_type == 0) pitch_dirty = 1;
                }
            }
            if (pitch_dirty) {
                const DsTrack* tr = &g_pl[ch->owner_player].tracks[ch->owner_track];
                update_ch_pitch(ch, tr);
            }

            if (ch->env_stage == 0) {
                int mult = nitro_calc_attack(ch->env_attack);
                uint32_t mag = (ch->env_db < 0) ? (uint32_t)(-ch->env_db) : 0u;
                ch->env_db = -(int32_t)((mag * (uint32_t)mult) >> 8);
                if (ch->env_db >= 0) { ch->env_db = 0; ch->env_stage = 1; }
            } else if (ch->env_stage == 1) {
                int32_t target = g_sustain_db[ch->env_sustain & 127];
                ch->env_db -= nitro_calc_decay(ch->env_decay);
                if (ch->env_db <= target) {
                    ch->env_db = target;
                    if (ch->note_len == -2 && target <= ENV_DB_MIN) {
                        ch->active = 0;
                        continue;
                    }
                    ch->env_stage = 2;
                }
            } else if (ch->env_stage == 3) {
                ch->env_db -= nitro_calc_decay(ch->env_release);
                if (ch->env_db <= ENV_DB_MIN) { ch->env_db = ENV_DB_MIN; ch->active = 0; continue; }
            }
        }
        ch_mask |= (uint16_t)(1u << i);
    }

    if (g_shared) {
        g_shared->playerStatus = pl_mask;
        g_shared->channelStatus = ch_mask;
    }
}

static void mix_audio_block(int16_t* out, int nsamples)
{
    static int tick_rem = 0;
    static int32_t lpf_l = 0, lpf_r = 0;
    int pos = 0;
    while (pos < nsamples) {
        if (tick_rem <= 0) {
            tick_rem = TICK_SAMPLES;
            if (g_snd_sema >= 0) sceKernelWaitSema(g_snd_sema, 1, NULL);
            tick_sequencers();
            if (g_snd_sema >= 0) sceKernelSignalSema(g_snd_sema, 1);
        }
        int chunk = nsamples - pos;
        if (chunk > tick_rem) chunk = tick_rem;
        if (chunk > 256) chunk = 256;
        tick_rem -= chunk;

        /* Accumulate active channels channel-by-channel with 14-bit ramped gain & linear interp */
        int32_t acc_l[256], acc_r[256];
        memset(acc_l, 0, (size_t)chunk * sizeof(int32_t));
        memset(acc_r, 0, (size_t)chunk * sizeof(int32_t));

        for (int i = 0; i < 16; i++) {
            DsChannel* ch = &g_ch[i];
            if (!ch->active) continue;

            /* Nitro quadratic (dB-square) velocity/track/expression/player gain curve in 0..4096 */
            int32_t env_db10 = ch->env_db >> 7;
            int32_t pan_r = ch->pan;
            if (ch->owner_player >= 0 && ch->mod_depth > 0 && ch->mod_cnt >= ch->mod_delay) {
                float lfo = g_lfo_sin[(ch->mod_phase >> 8) & 0xFFu] * ((float)ch->mod_depth * (1.0f / 127.0f)) * (float)ch->mod_range;
                if (ch->mod_type == 1) {
                    env_db10 += (int32_t)(lfo * 60.0f);
                } else if (ch->mod_type == 2) {
                    pan_r += (int32_t)(lfo * 64.0f);
                    if (pan_r < 0) pan_r = 0; else if (pan_r > 127) pan_r = 127;
                }
            }
            int32_t env_vol = (ch->owner_player >= 0) ? db_to_vol127(env_db10) : 127;
            int32_t gain = ((int32_t)g_vol_sq[ch->volume & 127] * env_vol) >> 2; /* 0..4032 */
            if (ch->owner_player >= 0) {
                gain = (gain * (int32_t)g_vol_sq[ch->track_vol & 127]) >> 7;
                gain = (gain * (int32_t)g_vol_sq[ch->track_expr & 127]) >> 7;
                gain = (gain * (int32_t)g_vol_sq[ch->player_vol & 127]) >> 7;
            }
            /* Combine gain (0..4032) with pan (0..127) -> target gl/gr ~0..727 centered (~0.355x peak) */
            int32_t pan_l = 127 - pan_r;
            int32_t target_gl = (gain * pan_l * 3) >> 10;
            int32_t target_gr = (gain * pan_r * 3) >> 10;

            int32_t cur_gl = ch->smooth_gl;
            int32_t cur_gr = ch->smooth_gr;
            if (target_gl == 0 && target_gr == 0 && cur_gl == 0 && cur_gr == 0) {
                /* Still advance channel phase so looping/end stays exact */
                ch->pos_fp += ch->step_fp * (uint32_t)chunk;
                if (ch->type <= 2 && (ch->pos_fp >> 12) >= ch->length && ch->repeat_mode != 1)
                    ch->active = 0;
                continue;
            }

            /* Linear ramp from cur_gl -> target_gl over chunk (20.12 fixed point, zero clicks!) */
            int32_t gl_fp = cur_gl << 8;
            int32_t gr_fp = cur_gr << 8;
            int32_t dgl_fp = ((target_gl - cur_gl) << 8) / chunk;
            int32_t dgr_fp = ((target_gr - cur_gr) << 8) / chunk;
            ch->smooth_gl = target_gl;
            ch->smooth_gr = target_gr;

            uint32_t p = ch->pos_fp;
            uint32_t step = ch->step_fp;

            if (ch->type == 3) {
                uint32_t duty = (uint32_t)ch->duty;
                for (int s = 0; s < chunk; s++) {
                    int32_t smp = (((p >> 12) & 7u) <= duty) ? -9000 : 9000;
                    acc_l[s] += (smp * (gl_fp >> 8)) >> 11;
                    acc_r[s] += (smp * (gr_fp >> 8)) >> 11;
                    gl_fp += dgl_fp;
                    gr_fp += dgr_fp;
                    p += step;
                }
                ch->pos_fp = p;
            } else if (ch->type == 4) {
                uint16_t lfsr = ch->lfsr;
                for (int s = 0; s < chunk; s++) {
                    uint32_t prev = p >> 12;
                    p += step;
                    uint32_t cur = p >> 12;
                    while (prev++ < cur) {
                        uint16_t carry = lfsr & 1u;
                        lfsr >>= 1;
                        if (carry) lfsr ^= 0x6000u;
                    }
                    int32_t smp = (lfsr & 1u) ? 7500 : -7500;
                    acc_l[s] += (smp * (gl_fp >> 8)) >> 11;
                    acc_r[s] += (smp * (gr_fp >> 8)) >> 11;
                    gl_fp += dgl_fp;
                    gr_fp += dgr_fp;
                }
                ch->lfsr = lfsr;
                ch->pos_fp = p;
            } else if (ch->data && ch->type == 2) {
                mix_adpcm(ch, acc_l, acc_r, chunk, gl_fp, gr_fp, dgl_fp, dgr_fp);
            } else if (ch->data) {
                const uint8_t* data = ch->data;
                uint32_t len = ch->length;
                uint32_t lstart = ch->loop_start;
                uint32_t llen = (len > lstart) ? (len - lstart) : 1u;
                int rep = (ch->repeat_mode == 1 && len > lstart);
                int type = ch->type;

                for (int s = 0; s < chunk; s++) {
                    uint32_t idx = p >> 12;
                    if (idx >= len) {
                        if (rep) {
                            while (idx >= len) idx -= llen;
                            p = (idx << 12) | (p & 0xFFFu);
                        } else {
                            ch->active = 0;
                            break;
                        }
                    }
                    int32_t frac = (int32_t)(p & 0xFFFu);
                    int32_t smp;
                    if (type == 0) {
                        uint32_t idx1 = (idx + 1u < len) ? (idx + 1u) : (rep ? lstart : idx);
                        int32_t s0 = (int32_t)(int8_t)data[idx] << 8;
                        int32_t s1 = (int32_t)(int8_t)data[idx1] << 8;
                        smp = s0 + (((s1 - s0) * frac) >> 12);
                    } else {
                        uint32_t idx1 = (idx + 1u < len) ? (idx + 1u) : (rep ? lstart : idx);
                        int32_t s0 = (int16_t)(data[idx * 2u] | (data[idx * 2u + 1u] << 8));
                        int32_t s1 = (int16_t)(data[idx1 * 2u] | (data[idx1 * 2u + 1u] << 8));
                        smp = s0 + (((s1 - s0) * frac) >> 12);
                    }
                    acc_l[s] += (smp * (gl_fp >> 8)) >> 11;
                    acc_r[s] += (smp * (gr_fp >> 8)) >> 11;
                    gl_fp += dgl_fp;
                    gr_fp += dgr_fp;
                    p += step;
                }
                ch->pos_fp = p;
            }
        }

        /* Warm Nintendo DS-style gentle output LPF (~11 kHz rolloff at 44.1 kHz) + soft clip */
        int16_t* dst = out + pos * 2;
        for (int s = 0; s < chunk; s++) {
            lpf_l += ((acc_l[s] - lpf_l) * 180) >> 8;
            lpf_r += ((acc_r[s] - lpf_r) * 180) >> 8;
            int32_t l = lpf_l, r = lpf_r;
            /* Soft-knee limiter above +/-28000 prevents harsh digital clipping */
            if (l > 28000)      l = 28000 + ((l - 28000) >> 2);
            else if (l < -28000) l = -28000 + ((l + 28000) >> 2);
            if (r > 28000)      r = 28000 + ((r - 28000) >> 2);
            else if (r < -28000) r = -28000 + ((r + 28000) >> 2);
            if (l < -32768) l = -32768; else if (l > 32767) l = 32767;
            if (r < -32768) r = -32768; else if (r > 32767) r = 32767;
            dst[s * 2 + 0] = (int16_t)l;
            dst[s * 2 + 1] = (int16_t)r;
        }
        pos += chunk;
    }
}

static int audio_thread_fn(SceSize args, void* argp)
{
    (void)args; (void)argp;
    psp_fpu_disable_traps();
    int ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, AUDIO_SAMPLES, PSP_AUDIO_FORMAT_STEREO);
    if (ch < 0) {
        psp_log("AUDIO: sceAudioChReserve failed (0x%08x)\n", (unsigned)ch);
        return 0;
    }
    int buf = 0;
    while (g_audio_running) {
        mix_audio_block(g_mix_buf[buf], AUDIO_SAMPLES);
        sceAudioOutputBlocking(ch, PSP_AUDIO_VOLUME_MAX, g_mix_buf[buf]);
        buf ^= 1;
    }
    sceAudioChRelease(ch);
    return 0;
}

/* ---- Process Nitro SNDCommand list submitted from SndCommand.cpp ---- */
static void exec_snd_cmd(const SNDCommand* c)
{
    switch (c->id) {
    case SND_COMMAND_SHARED_WORK:
        g_shared = (SNDSharedWork*)(uintptr_t)c->args[0];
        break;
    case SND_COMMAND_PREPARE_SEQ:
    {
        int pi = (int)c->args[0];
        if (pi < 0 || pi >= 16) break;
        for (int i = 0; i < 16; i++)
            if (g_ch[i].owner_player == pi) g_ch[i].active = 0;
        if (g_shared) {
            for (int v = 0; v < 16; v++)
                g_shared->players[pi].variables[v] = g_bot_vars[pi][v] = -1;
        }
        DsPlayer* pl = &g_pl[pi];
        memset(pl, 0, sizeof(*pl));
        pl->base = (const uint8_t*)(uintptr_t)c->args[1];
        uint32_t start_ofs = c->args[2];
        pl->bank = (const SNDBankData*)(uintptr_t)c->args[3];
        pl->tempo = 120;
        pl->tempo_ratio = 256;
        pl->volume = 127;
        pl->priority = 64;
        pl->tracks[0].active = 1;
        pl->tracks[0].pc = pl->base ? (pl->base + start_ofs) : NULL;
        pl->tracks[0].wait_ch = -1;
        pl->tracks[0].cmp_flag = 1;
        pl->tracks[0].vol = 127;
        pl->tracks[0].expr = 127;
        pl->tracks[0].pan = 64;
        pl->tracks[0].pitch_range = 2;
        pl->tracks[0].note_wait = 1;
        pl->tracks[0].porta_key = 60;
        pl->tracks[0].mod_speed = 16;
        pl->tracks[0].mod_range = 1;
        pl->tracks[0].attack = pl->tracks[0].decay = pl->tracks[0].sustain = pl->tracks[0].release = -1;
        pl->active = 0;
        break;
    }
    case SND_COMMAND_START_PREPARED_SEQ:
    {
        int pi = (int)c->args[0];
        if (pi >= 0 && pi < 16) {
            g_pl[pi].active = 1;
            g_pl[pi].paused = 0;
            static int s_logged_seq = 0;
            if (!s_logged_seq) {
                s_logged_seq = 1;
                psp_log("AUDIO: first SSEQ started (player=%d base=%p bank=%p)\n",
                        pi, (const void*)g_pl[pi].base, (const void*)g_pl[pi].bank);
            }
        }
        break;
    }
    case SND_COMMAND_STOP_SEQ:
    {
        int pi = (int)c->args[0];
        if (pi >= 0 && pi < 16) {
            g_pl[pi].active = 0;
            for (int i = 0; i < 16; i++)
                if (g_ch[i].owner_player == pi) g_ch[i].active = 0;
        }
        break;
    }
    case SND_COMMAND_PAUSE_SEQ:
    {
        int pi = (int)c->args[0];
        if (pi >= 0 && pi < 16) g_pl[pi].paused = c->args[1] ? 1 : 0;
        break;
    }
    case SND_COMMAND_ALLOCATABLE_CHANNEL:
    {
        int pi = (int)c->args[0];
        if (pi >= 0 && pi < 16) g_pl[pi].alloc_ch_mask = (uint16_t)c->args[1];
        break;
    }
    case SND_COMMAND_PLAYER_PARAM:
    {
        int pi = (int)c->args[0];
        uint32_t ofs = c->args[1];
        uint32_t val = c->args[2];
        if (pi >= 0 && pi < 16) {
            if (ofs == SND_PLAYER_PARAM_PRIORITY) {
                g_pl[pi].priority = (int)(val & 0x7Fu);
            } else if (ofs == SND_PLAYER_PARAM_VOLUME) {
                g_pl[pi].volume = db_to_vol127((int16_t)(val & 0xFFFFu));
            } else if (ofs == SND_PLAYER_PARAM_TEMPO_RATIO) {
                g_pl[pi].tempo_ratio = (int)(val & 0xFFFFu);
            }
        }
        break;
    }
    case SND_COMMAND_TRACK_PARAM:
    {
        int pi = (int)(c->args[0] & 0xFFu);
        uint32_t tmask = c->args[1];
        uint32_t param = c->args[2];
        uint32_t val = c->args[3];
        if (pi >= 0 && pi < 16) {
            for (int t = 0; t < 16; t++) {
                if (!(tmask & (1u << t))) continue;
                if (param == SND_TRACK_PARAM_VOLUME) {
                    g_pl[pi].tracks[t].vol = db_to_vol127((int16_t)(val & 0xFFFFu));
                } else if (param == SND_TRACK_PARAM_PAN) {
                    int p = 64 + (int)(int8_t)(val & 0xFFu);
                    if (p < 0) p = 0; else if (p > 127) p = 127;
                    g_pl[pi].tracks[t].pan = p;
                }
            }
        }
        break;
    }
    case SND_COMMAND_MUTE_TRACK:
    {
        int pi = (int)c->args[0];
        uint32_t tmask = c->args[1];
        int mute = (int)c->args[2];
        if (pi >= 0 && pi < 16) {
            for (int t = 0; t < 16; t++)
                if (tmask & (1u << t)) g_pl[pi].tracks[t].muted = mute;
        }
        break;
    }
    case SND_COMMAND_PLAYER_LOCAL_VAR:
        if (g_shared && c->args[0] < 16 && c->args[1] < 16)
            g_shared->players[c->args[0]].variables[c->args[1]] = (s16)c->args[2];
        break;
    case SND_COMMAND_PLAYER_GLOBAL_VAR:
        if (g_shared && c->args[0] < 16)
            g_shared->globalVariables[c->args[0]] = (s16)c->args[1];
        break;
    case SND_COMMAND_SETUP_CHANNEL_PCM:
    {
        int ci = (int)(c->args[0] & 0xFu);
        int fmt = (int)((c->args[3] >> 24) & 3u);
        int rep = (int)((c->args[3] >> 26) & 3u);
        uint32_t loop_w = c->args[3] & 0xFFFFu;
        uint32_t len_w  = c->args[2] & 0x3FFFFFu;
        uint32_t timer  = (c->args[0] >> 16) & 0xFFFFu;
        DsChannel* ch = &g_ch[ci];
        memset(ch, 0, sizeof(*ch));
        ch->owner_player = -1;
        ch->type = fmt;
        ch->data = (const uint8_t*)(uintptr_t)c->args[1];
        ch->repeat_mode = rep;
        ch->volume = (int)((c->args[0] >> 8) & 0x7Fu);
        ch->pan = (int)((c->args[2] >> 24) & 0x7Fu);
        ch->env_db = 0;
        if (fmt == 0)      { ch->loop_start = loop_w * 4u; ch->length = (loop_w + len_w) * 4u; }
        else if (fmt == 1) { ch->loop_start = loop_w * 2u; ch->length = (loop_w + len_w) * 2u; }
        else               { ch->loop_start = loop_w ? ((loop_w - 1u) * 8u) : 0u; ch->length = (loop_w + len_w) * 8u; adpcm_reset(ch); }
        float rate = (timer > 0) ? (DS_SND_CLOCK / (float)timer) : 16000.0f;
        ch->step_fp = (uint32_t)((rate / (float)AUDIO_RATE) * 4096.0f);
        break;
    }
    case SND_COMMAND_START_TIMER:
    {
        uint32_t cmask = c->args[0];
        for (int i = 0; i < 16; i++)
            if (cmask & (1u << i)) g_ch[i].active = 1;
        break;
    }
    case SND_COMMAND_STOP_TIMER:
    {
        uint32_t cmask = c->args[0];
        for (int i = 0; i < 16; i++)
            if (cmask & (1u << i)) g_ch[i].active = 0;
        break;
    }
    case SND_COMMAND_CHANNEL_VOLUME:
    {
        uint32_t cmask = c->args[0];
        int vol = (int)(c->args[1] & 0x7Fu);
        for (int i = 0; i < 16; i++)
            if (cmask & (1u << i)) g_ch[i].volume = vol;
        break;
    }
    case SND_COMMAND_INVALIDATE_SEQ:
    case SND_COMMAND_INVALIDATE_BANK:
    case SND_COMMAND_INVALIDATE_WAVE:
    {
        uintptr_t start = (uintptr_t)c->args[0];
        uintptr_t end   = (uintptr_t)c->args[1];
        for (int i = 0; i < 16; i++) {
            if (g_ch[i].active && (uintptr_t)g_ch[i].data >= start && (uintptr_t)g_ch[i].data < end)
                g_ch[i].active = 0;
            if (g_pl[i].active && ((uintptr_t)g_pl[i].base >= start && (uintptr_t)g_pl[i].base < end)) {
                g_pl[i].active = 0;
                for (int c = 0; c < 16; c++)
                    if (g_ch[c].owner_player == i) g_ch[c].active = 0;
            }
        }
        break;
    }
    default:
        break;
    }
}

extern "C" {

void psp_audio_init(void)
{
    init_tables();
    memset(g_ch, 0, sizeof(g_ch));
    memset(g_pl, 0, sizeof(g_pl));
    g_snd_sema = sceKernelCreateSema("snd_sema", 0, 1, 1, NULL);
    g_audio_running = 1;
    /* Priority 24 (higher than main game thread 32) so audio never starves! */
    g_audio_th = sceKernelCreateThread("nsmb_audio", audio_thread_fn, 24, 0x8000, PSP_THREAD_ATTR_VFPU, NULL);
    if (g_audio_th >= 0)
        sceKernelStartThread(g_audio_th, 0, NULL);
    psp_log("AUDIO: Nitro SDAT 16-ch mixer started (44100 Hz stereo)\n");
}

void psp_audio_shutdown(void)
{
    g_audio_running = 0;
    if (g_audio_th >= 0) {
        sceKernelWaitThreadEnd(g_audio_th, NULL);
        sceKernelDeleteThread(g_audio_th);
        g_audio_th = -1;
    }
}

/* Soft reset: the sequences and samples lie in the game's memory, which is about to be cleared. */
void psp_audio_reset(void)
{
    if (g_snd_sema >= 0) sceKernelWaitSema(g_snd_sema, 1, NULL);
    memset(g_ch, 0, sizeof(g_ch));
    memset(g_pl, 0, sizeof(g_pl));
    g_shared = NULL;
    if (g_snd_sema >= 0) sceKernelSignalSema(g_snd_sema, 1);
}

void psp_snd_submit_commands(void* head_cmd)
{
    if (g_snd_sema >= 0) sceKernelWaitSema(g_snd_sema, 1, NULL);
    for (const SNDCommand* c = (const SNDCommand*)head_cmd; c != NULL; c = c->next)
        exec_snd_cmd(c);
    if (g_shared)
        g_shared->finishedCommandTag++;
    if (g_snd_sema >= 0) sceKernelSignalSema(g_snd_sema, 1);
}

void psp_snd_notify(void) {}

} /* extern "C" */
