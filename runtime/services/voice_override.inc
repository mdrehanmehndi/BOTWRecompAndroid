// Optional runtime sidecar WAV -> Nintendo FSTM (DSP-ADPCM) voice override helper.
// Included by runtime/services/fs.c. Strictly additive: only activates when a mod provides
// a sidecar .wav matching a RomFS .bfstm path; vanilla .bfstm paths are untouched.

#include <math.h>
#include <pthread.h>

typedef struct {
    bool active;
    uint8_t out_ch;
    uint32_t out_sr;
    uint32_t out_samples;
} VoiceOverrideMeta;

static pthread_mutex_t g_vo_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint16_t vo_rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t vo_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void vo_wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void vo_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

typedef struct {
    uint16_t fmt;      // 1 = PCM, 3 = IEEE float
    uint16_t ch;
    uint32_t sr;
    uint16_t bits;
    uint64_t data_off;
    uint64_t data_size;
    uint64_t frames;
} WavInfo;

static bool vo_parse_wav(FILE *f, WavInfo *w) {
    memset(w, 0, sizeof *w);
    uint8_t riff[12];
    if (fread(riff, 1, 12, f) != 12) return false;
    if (memcmp(riff, "RIFF", 4) || memcmp(riff + 8, "WAVE", 4)) return false;

    bool got_fmt = false, got_data = false;
    uint8_t chdr[8];
    while (fread(chdr, 1, 8, f) == 8) {
        uint32_t csz = vo_rd32(chdr + 4);
        long pos = ftell(f);
        if (pos < 0) return false;
        if (!memcmp(chdr, "fmt ", 4)) {
            if (csz < 16) return false;
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, f) != 16) return false;
            w->fmt = vo_rd16(fmt);
            w->ch = vo_rd16(fmt + 2);
            w->sr = vo_rd32(fmt + 4);
            w->bits = vo_rd16(fmt + 14);
            if (w->fmt == 0xFFFE && csz >= 40) {  // WAVE_FORMAT_EXTENSIBLE
                uint8_t ext[24];
                if (fread(ext, 1, 24, f) == 24) w->fmt = vo_rd16(ext + 8);
            }
            got_fmt = true;
        } else if (!memcmp(chdr, "data", 4)) {
            w->data_off = (uint64_t)pos;
            w->data_size = csz;
            got_data = true;
        }
        if (got_fmt && got_data) break;
        uint64_t next = (uint64_t)pos + csz + (csz & 1u);
        if (fseek(f, (long)next, SEEK_SET) != 0) break;
    }
    if (!got_fmt || !got_data || !w->ch || !w->sr) return false;
    if (!((w->fmt == 1 && (w->bits == 16 || w->bits == 24 || w->bits == 32)) ||
          (w->fmt == 3 && w->bits == 32)))
        return false;
    uint32_t frame_bytes = (uint32_t)w->ch * (w->bits / 8);
    if (!frame_bytes) return false;
    w->frames = w->data_size / frame_bytes;
    return w->frames > 0;
}

static size_t vo_fstm_size(uint32_t samples, uint8_t ch, uint32_t *out_blk_cnt, uint32_t *out_last_sz,
                           uint32_t *out_last_samp, uint32_t *out_last_pad, uint32_t *out_seek_sz,
                           uint32_t *out_data_sz) {
    const uint32_t blk_samp = 14336;
    const uint32_t blk_sz = 8192;
    if (samples == 0) samples = 1;
    uint32_t blk_cnt = (samples + blk_samp - 1) / blk_samp;
    uint32_t last_samp = samples - (blk_cnt - 1) * blk_samp;
    uint32_t full_frames = last_samp / 14;
    uint32_t rem = last_samp % 14;
    uint32_t last_sz = full_frames * 8 + (rem ? (1u + (rem + 1u) / 2u) : 0u);
    uint32_t last_pad = (last_sz + 31u) & ~31u;
    uint32_t info_sz = (ch <= 1) ? 0xC0u : 0x100u;
    uint32_t seek_sz = (8u + blk_cnt * ch * 4u + 31u) & ~31u;
    uint32_t data_sz = 0x20u + (blk_cnt - 1u) * ch * blk_sz + ch * last_pad;
    if (out_blk_cnt) *out_blk_cnt = blk_cnt;
    if (out_last_sz) *out_last_sz = last_sz;
    if (out_last_samp) *out_last_samp = last_samp;
    if (out_last_pad) *out_last_pad = last_pad;
    if (out_seek_sz) *out_seek_sz = seek_sz;
    if (out_data_sz) *out_data_sz = data_sz;
    return 0x40u + info_sz + seek_sz + data_sz;
}

static bool vo_probe_bfstm_wav(int img_fd, uint64_t bfstm_off, uint64_t bfstm_size, const char *wav_host,
                               uint64_t *out_fstm_size, VoiceOverrideMeta *meta) {
    uint8_t out_ch = 2;
    uint32_t out_sr = 32000;
    if (bfstm_size >= 0x80) {
        uint8_t hdr[0x100];
        size_t n = bfstm_size < sizeof hdr ? (size_t)bfstm_size : sizeof hdr;
        if (img_pread(img_fd, hdr, n, bfstm_off) == (ssize_t)n && !memcmp(hdr, "FSTM", 4)) {
            uint32_t info_off = vo_rd32(hdr + 0x18);
            if (info_off + 0x28 <= n) {
                uint8_t c = hdr[info_off + 0x22];
                uint32_t sr = vo_rd32(hdr + info_off + 0x24);
                if (c >= 1 && c <= 2) out_ch = c;
                if (sr >= 8000 && sr <= 48000) out_sr = sr;
            }
        }
    }
    FILE *f = fopen(wav_host, "rb");
    if (!f) return false;
    WavInfo w;
    bool ok = vo_parse_wav(f, &w);
    fclose(f);
    if (!ok) return false;

    uint64_t out_samples = (w.frames * out_sr + w.sr / 2) / w.sr;
    if (out_samples == 0) out_samples = 1;
    if (out_samples > 0xFFFFFFFFull) return false;

    meta->active = true;
    meta->out_ch = out_ch;
    meta->out_sr = out_sr;
    meta->out_samples = (uint32_t)out_samples;
    *out_fstm_size = vo_fstm_size(meta->out_samples, out_ch, NULL, NULL, NULL, NULL, NULL, NULL);
    return true;
}

static const int16_t k_vo_coefs[16] = {
    0, 0,
    2048, 0,
    0, 2048,
    1024, 1024,
    3072, -1024,
    3584, -1536,
    4096, -2048,
    2560, -512,
};

static inline int16_t vo_clamp16(int32_t v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }

// Encode 1..14 samples into one 8-byte Nintendo DSP-ADPCM frame, updating h0/h1.
static void vo_encode_frame(const int16_t *pcm, int nsamp, int16_t *io_h0, int16_t *io_h1, uint8_t *out8) {
    int best_ci = 0, best_scale = 0;
    uint8_t best_nibs[14] = {0};
    int16_t best_h0 = *io_h0, best_h1 = *io_h1;
    double best_err = 1e30;

    for (int ci = 0; ci < 8; ci++) {
        int32_t c0 = k_vo_coefs[ci * 2], c1 = k_vo_coefs[ci * 2 + 1];
        int32_t h0 = *io_h0, h1 = *io_h1;
        int32_t max_res = 0;
        for (int s = 0; s < nsamp; s++) {
            int32_t pred = (c0 * h0 + c1 * h1 + 1024) >> 11;
            int32_t res = abs((int32_t)pcm[s] - pred);
            if (res > max_res) max_res = res;
            h1 = h0;
            h0 = pcm[s];
        }
        int scale = 0;
        while (scale < 12 && (7 << scale) < max_res) scale++;

        // Try scale and scale-1 (sometimes tighter quantization wins)
        for (int try_s = scale; try_s >= (scale > 0 ? scale - 1 : 0); try_s--) {
            h0 = *io_h0;
            h1 = *io_h1;
            double err = 0.0;
            uint8_t nibs[14] = {0};
            int32_t step = 2048 << try_s;
            for (int s = 0; s < nsamp; s++) {
                int32_t pred = c0 * h0 + c1 * h1;
                int32_t target = ((int32_t)pcm[s] << 11) - pred;
                int32_t nib = (int32_t)llround((double)target / (double)step);
                if (nib > 7) nib = 7;
                if (nib < -8) nib = -8;
                int32_t dec = vo_clamp16(((nib * step) + pred + 1024) >> 11);
                double d = (double)(dec - pcm[s]);
                err += d * d;
                h1 = h0;
                h0 = dec;
                nibs[s] = (uint8_t)(nib & 0x0F);
            }
            if (err < best_err) {
                best_err = err;
                best_ci = ci;
                best_scale = try_s;
                best_h0 = (int16_t)h0;
                best_h1 = (int16_t)h1;
                memcpy(best_nibs, nibs, sizeof best_nibs);
            }
        }
    }

    out8[0] = (uint8_t)((best_ci << 4) | best_scale);
    for (int i = 0; i < 7; i++) {
        out8[1 + i] = (uint8_t)((best_nibs[i * 2] << 4) | best_nibs[i * 2 + 1]);
    }
    *io_h0 = best_h0;
    *io_h1 = best_h1;
}

static uint8_t *vo_build_fstm_from_wav(const char *wav_host, const VoiceOverrideMeta *meta, size_t *out_size) {
    FILE *f = fopen(wav_host, "rb");
    if (!f) return NULL;
    WavInfo w;
    if (!vo_parse_wav(f, &w)) { fclose(f); return NULL; }
    if (fseek(f, (long)w.data_off, SEEK_SET) != 0) { fclose(f); return NULL; }

    size_t raw_bytes = (size_t)w.data_size;
    uint8_t *raw = malloc(raw_bytes ? raw_bytes : 1);
    if (!raw || fread(raw, 1, raw_bytes, f) != raw_bytes) {
        free(raw);
        fclose(f);
        return NULL;
    }
    fclose(f);

    uint8_t ch = meta->out_ch;
    uint32_t sr = meta->out_sr;
    uint32_t nsamples = meta->out_samples;
    int16_t *pcm[2] = {calloc(nsamples, sizeof(int16_t)), ch > 1 ? calloc(nsamples, sizeof(int16_t)) : NULL};
    if (!pcm[0] || (ch > 1 && !pcm[1])) {
        free(raw); free(pcm[0]); free(pcm[1]);
        return NULL;
    }

    // Decode & resample WAV frames -> ch x nsamples int16
    for (uint32_t i = 0; i < nsamples; i++) {
        double src_pos = (double)i * (double)w.sr / (double)sr;
        uint64_t i0 = (uint64_t)src_pos;
        if (i0 >= w.frames) i0 = w.frames - 1;
        uint64_t i1 = (i0 + 1 < w.frames) ? i0 + 1 : i0;
        double frac = src_pos - (double)i0;

        for (uint8_t c = 0; c < ch; c++) {
            uint16_t sc = (w.ch == 1) ? 0 : (c < w.ch ? c : (uint16_t)(w.ch - 1));
            double s0 = 0.0, s1 = 0.0;
            uint32_t b_per_samp = w.bits / 8;
            const uint8_t *p0 = raw + (i0 * w.ch + sc) * b_per_samp;
            const uint8_t *p1 = raw + (i1 * w.ch + sc) * b_per_samp;
            if (w.fmt == 1 && w.bits == 16) {
                s0 = (int16_t)vo_rd16(p0);
                s1 = (int16_t)vo_rd16(p1);
            } else if (w.fmt == 1 && w.bits == 24) {
                int32_t v0 = (p0[0] << 8) | (p0[1] << 16) | ((int32_t)(int8_t)p0[2] << 24);
                int32_t v1 = (p1[0] << 8) | (p1[1] << 16) | ((int32_t)(int8_t)p1[2] << 24);
                s0 = v0 / 65536.0;
                s1 = v1 / 65536.0;
            } else if (w.fmt == 1 && w.bits == 32) {
                s0 = (double)(int32_t)vo_rd32(p0) / 65536.0;
                s1 = (double)(int32_t)vo_rd32(p1) / 65536.0;
            } else if (w.fmt == 3 && w.bits == 32) {
                float f0, f1;
                memcpy(&f0, p0, 4); memcpy(&f1, p1, 4);
                s0 = f0 * 32767.0;
                s1 = f1 * 32767.0;
            }
            pcm[c][i] = vo_clamp16((int32_t)llround(s0 + (s1 - s0) * frac));
        }
    }
    free(raw);

    uint32_t blk_cnt, last_sz, last_samp, last_pad, seek_sz, data_sz;
    size_t total = vo_fstm_size(nsamples, ch, &blk_cnt, &last_sz, &last_samp, &last_pad, &seek_sz, &data_sz);
    uint32_t info_sz = (ch <= 1) ? 0xC0u : 0x100u;
    uint32_t info_off = 0x40u;
    uint32_t seek_off = info_off + info_sz;
    uint32_t data_off = seek_off + seek_sz;

    uint8_t *out = calloc(1, total);
    if (!out) { free(pcm[0]); free(pcm[1]); return NULL; }

    // FSTM header (0x40 bytes)
    memcpy(out, "FSTM", 4);
    vo_wr16(out + 4, 0xFEFF);
    vo_wr16(out + 6, 0x0040);
    vo_wr32(out + 8, 0x00040000);
    vo_wr32(out + 12, (uint32_t)total);
    vo_wr16(out + 16, 3);
    vo_wr16(out + 20, 0x4000); vo_wr32(out + 24, info_off); vo_wr32(out + 28, info_sz);
    vo_wr16(out + 32, 0x4001); vo_wr32(out + 36, seek_off); vo_wr32(out + 40, seek_sz);
    vo_wr16(out + 44, 0x4002); vo_wr32(out + 48, data_off); vo_wr32(out + 52, data_sz);

    // INFO block
    uint8_t *info = out + info_off;
    memcpy(info, "INFO", 4);
    vo_wr32(info + 4, info_sz);
    vo_wr16(info + 8, 0x4100); vo_wr32(info + 12, 0x18);
    vo_wr16(info + 16, 0x0000); vo_wr32(info + 20, 0xFFFFFFFFu);
    vo_wr16(info + 24, 0x0101); vo_wr32(info + 28, 0x64);

    uint8_t *si = info + 0x20;
    si[0] = 2; si[1] = 0; si[2] = ch; si[3] = 0;
    vo_wr32(si + 0x04, sr);
    vo_wr32(si + 0x08, 0);
    vo_wr32(si + 0x0C, nsamples);
    vo_wr32(si + 0x10, blk_cnt);
    vo_wr32(si + 0x14, 8192);
    vo_wr32(si + 0x18, 14336);
    vo_wr32(si + 0x1C, last_sz);
    vo_wr32(si + 0x20, last_samp);
    vo_wr32(si + 0x24, last_pad);
    vo_wr32(si + 0x28, 4);
    vo_wr32(si + 0x2C, 14336);
    vo_wr16(si + 0x30, 0x1F00); vo_wr32(si + 0x34, 0x18);
    vo_wr16(si + 0x38, 0x0100); vo_wr32(si + 0x3C, 0xFFFFFFFFu);
    vo_wr32(si + 0x40, 0);
    vo_wr32(si + 0x44, nsamples);
    vo_wr32(si + 0x48, 0);

    // ChannelInfo table at info + 0x6C
    uint8_t *ctab = info + 0x6C;
    vo_wr32(ctab, ch);
    uint32_t cinfo_rel = 4u + ch * 8u;
    uint32_t dsp_rel = cinfo_rel + ch * 8u;
    for (uint8_t c = 0; c < ch; c++) {
        vo_wr16(ctab + 4 + c * 8, 0x4102);
        vo_wr32(ctab + 8 + c * 8, cinfo_rel + c * 8u);
        uint8_t *ci = ctab + cinfo_rel + c * 8u;
        uint32_t my_dsp_off = dsp_rel + c * 0x2Eu - (cinfo_rel + c * 8u);
        vo_wr16(ci, 0x0300);
        vo_wr32(ci + 4, my_dsp_off);
        uint8_t *dsp = ctab + dsp_rel + c * 0x2Eu;
        for (int k = 0; k < 16; k++) vo_wr16(dsp + k * 2, (uint16_t)k_vo_coefs[k]);
    }

    // SEEK + DATA blocks
    uint8_t *seek = out + seek_off;
    memcpy(seek, "SEEK", 4);
    vo_wr32(seek + 4, seek_sz);

    uint8_t *data = out + data_off;
    memcpy(data, "DATA", 4);
    vo_wr32(data + 4, data_sz);
    uint8_t *dptr = data + 0x20;

    int16_t h0[2] = {0, 0}, h1[2] = {0, 0};
    for (uint32_t b = 0; b < blk_cnt; b++) {
        uint32_t bsamp = (b + 1 < blk_cnt) ? 14336u : last_samp;
        uint32_t bstride = (b + 1 < blk_cnt) ? 8192u : last_pad;
        uint32_t start_s = b * 14336u;
        for (uint8_t c = 0; c < ch; c++) {
            uint8_t *sk = seek + 8 + (b * ch + c) * 4;
            vo_wr16(sk, (uint16_t)h0[c]);
            vo_wr16(sk + 2, (uint16_t)h1[c]);
            uint8_t *dst = dptr;
            uint32_t nframes = (bsamp + 13u) / 14u;
            for (uint32_t fr = 0; fr < nframes; fr++) {
                uint32_t s_off = start_s + fr * 14u;
                uint32_t take = bsamp - fr * 14u;
                if (take > 14u) take = 14u;
                vo_encode_frame(pcm[c] + s_off, (int)take, &h0[c], &h1[c], dst + fr * 8u);
            }
            dptr += bstride;
        }
    }

    // Write initial pred_scale into DspAdpcmInfo for each channel
    for (uint8_t c = 0; c < ch; c++) {
        uint8_t *dsp = ctab + dsp_rel + c * 0x2Eu;
        dsp[32] = data[0x20 + c * ((blk_cnt > 1) ? 8192u : last_pad)];
    }

    free(pcm[0]);
    free(pcm[1]);
    *out_size = total;
    return out;
}
