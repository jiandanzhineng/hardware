#include "hx01_dsp.h"
#include "hx01_model_weights.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HX01_EMA_ALPHA          0.45f
#define HX01_INTENSITY_ALPHA    0.50f
#define HX01_START_FRAMES       3
#define HX01_REVERSAL_FRAMES    5
#define HX01_INHALE_SCORE       10
#define HX01_BIN_FRAMES         5
#define HX01_WEAK_SENSITIVITY   70
#define HX01_EVENT_FRAMES       20
#define HX01_RELEASE_FRAMES     9
#define HX01_DEFAULT_NOISE_RMS  245.0f
#define HX01_MIN_NOISE_RMS      40.0f
#define HX01_MAX_NOISE_RMS      1200.0f
#define HX01_PARSEVAL_SCALE     ((float)HX01_WIN_SAMPLES / (float)HX01_FFT_SIZE)
#define HX01_FFT_HALF           (HX01_FFT_SIZE / 2)

/* 静态定点 FFT 缓冲区（仅由 hx01_audio_task 单任务调用，避免占任务栈） */
static int32_t s_fft_re[HX01_FFT_HALF];
static int32_t s_fft_im[HX01_FFT_HALF];
static int16_t s_hann_q15[HX01_WIN_SAMPLES];
static int16_t s_tw_cos_q15[HX01_FFT_HALF]; /* W_1024^k, k = 0..511 */
static int16_t s_tw_sin_q15[HX01_FFT_HALF];
static float   s_psd[HX01_FFT_BINS];
static bool    s_tables_inited = false;

static void init_dsp_tables(void)
{
    if (s_tables_inited) {
        return;
    }
    /* Hann 窗（Q15，与 numpy.hanning(800) 一致） */
    for (int i = 0; i < HX01_WIN_SAMPLES; i++) {
        float w = 0.5f - 0.5f * cosf((2.0f * (float)M_PI * (float)i) / (float)(HX01_WIN_SAMPLES - 1));
        int32_t q = (int32_t)(w * 32767.0f + 0.5f);
        if (q > 32767) q = 32767;
        s_hann_q15[i] = (int16_t)q;
    }
    /* 1024 点旋转因子表（Q15），512 点 FFT 步进 2 复用同一张表 */
    for (int i = 0; i < HX01_FFT_HALF; i++) {
        float ang = -2.0f * (float)M_PI * (float)i / (float)HX01_FFT_SIZE;
        float c = cosf(ang) * 32767.0f;
        float s = sinf(ang) * 32767.0f;
        s_tw_cos_q15[i] = (int16_t)(c >= 0.0f ? (c + 0.5f) : (c - 0.5f));
        s_tw_sin_q15[i] = (int16_t)(s >= 0.0f ? (s + 0.5f) : (s - 0.5f));
    }
    s_tables_inited = true;
}

/* 原地 512 点基-2 定点 Cooley-Tukey FFT（Q15 旋转因子，64-bit 中间乘积防溢出） */
static void fft_radix2_512_fixed(int32_t *re, int32_t *im)
{
    const int n = HX01_FFT_HALF;
    int j = 0;
    for (int i = 1; i < n; i++) {
        int bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            int32_t tr = re[i]; re[i] = re[j]; re[j] = tr;
            int32_t ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }

    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1;
        int step = HX01_FFT_SIZE / len; /* 复用 1024 点表，512 点时最小步进为 2 */
        for (int i = 0; i < n; i += len) {
            int tw = 0;
            for (int k = 0; k < half; k++) {
                int32_t wr = s_tw_cos_q15[tw];
                int32_t wi = s_tw_sin_q15[tw];
                tw += step;

                int idx = i + k + half;
                int32_t ur = re[i + k];
                int32_t ui = im[i + k];
                int32_t xr = re[idx];
                int32_t xi = im[idx];

                int32_t vr = (int32_t)(((int64_t)xr * wr - (int64_t)xi * wi) >> 15);
                int32_t vi = (int32_t)(((int64_t)xr * wi + (int64_t)xi * wr) >> 15);

                re[i + k] = ur + vr;
                im[i + k] = ui + vi;
                re[idx]   = ur - vr;
                im[idx]   = ui - vi;
            }
        }
    }
}

static inline float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* 快速自然对数近似（误差 < 0.002，避免软浮点 logf 拖慢单核 ESP32-C3） */
static inline float fast_logf_mantissa(float x, int *exp_acc)
{
    union {
        float f;
        uint32_t u;
    } v = { .f = x };
    *exp_acc += (int)((v.u >> 23) & 0xFFu) - 127;
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u; /* m in [1.0, 2.0) */
    float m = v.f - 1.0f;
    return m * (0.9981958f + m * (-0.4836776f + m * 0.1786290f));
}

static void extract_base_feature(const uint16_t *win, float dc, float *out_feat, float *out_rms)
{
    /* Q4 去直流 + Hann 窗（保留 1/16 ADC 精度），同时累加整数平方和并打包为 512 点复数 */
    int32_t dc_q4 = (int32_t)(dc * 16.0f + 0.5f);
    int64_t sum_sq_q8 = 0;

    for (int k = 0; k < HX01_WIN_SAMPLES / 2; k++) {
        int i0 = k << 1;
        int i1 = i0 + 1;
        int32_t x0 = ((int32_t)win[i0] << 4) - dc_q4;
        int32_t x1 = ((int32_t)win[i1] << 4) - dc_q4;
        sum_sq_q8 += (int64_t)x0 * x0 + (int64_t)x1 * x1;
        s_fft_re[k] = (x0 * (int32_t)s_hann_q15[i0]) >> 15;
        s_fft_im[k] = (x1 * (int32_t)s_hann_q15[i1]) >> 15;
    }
    memset(&s_fft_re[HX01_WIN_SAMPLES / 2], 0,
           (HX01_FFT_HALF - HX01_WIN_SAMPLES / 2) * sizeof(int32_t));
    memset(&s_fft_im[HX01_WIN_SAMPLES / 2], 0,
           (HX01_FFT_HALF - HX01_WIN_SAMPLES / 2) * sizeof(int32_t));

    float rms = sqrtf(((float)sum_sq_q8 / 256.0f) / (float)HX01_WIN_SAMPLES) + 1e-9f;
    *out_rms = rms;

    /* 512 点定点复数 FFT */
    fft_radix2_512_fixed(s_fft_re, s_fft_im);

    /* 实数 FFT 拆包得到 513 个正频率 bin 的功率谱（Parseval 缩放 / 256 还原 Q4^2） */
    const float psd_scale = HX01_PARSEVAL_SCALE / 256.0f;

    int32_t x0_re = s_fft_re[0] + s_fft_im[0];
    int32_t x512_re = s_fft_re[0] - s_fft_im[0];
    s_psd[0] = (float)((int64_t)x0_re * x0_re) * psd_scale;
    s_psd[HX01_FFT_HALF] = (float)((int64_t)x512_re * x512_re) * psd_scale;

    int32_t x256_re = s_fft_re[HX01_FFT_HALF / 2];
    int32_t x256_im = -s_fft_im[HX01_FFT_HALF / 2];
    s_psd[HX01_FFT_HALF / 2] = (float)((int64_t)x256_re * x256_re + (int64_t)x256_im * x256_im) * psd_scale;

    for (int k = 1; k < HX01_FFT_HALF / 2; k++) {
        int m = HX01_FFT_HALF - k;
        int32_t er  = (s_fft_re[k] + s_fft_re[m]) >> 1;
        int32_t ei  = (s_fft_im[k] - s_fft_im[m]) >> 1;
        int32_t or_ = (s_fft_im[k] + s_fft_im[m]) >> 1;
        int32_t oi  = (s_fft_re[m] - s_fft_re[k]) >> 1;

        int32_t wr = s_tw_cos_q15[k];
        int32_t wi = s_tw_sin_q15[k];
        int32_t tr = (int32_t)(((int64_t)or_ * wr - (int64_t)oi * wi) >> 15);
        int32_t ti = (int32_t)(((int64_t)or_ * wi + (int64_t)oi * wr) >> 15);

        int32_t kr = er + tr;
        int32_t ki = ei + ti;
        int32_t mr = er - tr;
        int32_t mi = ti - ei;

        s_psd[k] = (float)((int64_t)kr * kr + (int64_t)ki * ki) * psd_scale;
        s_psd[m] = (float)((int64_t)mr * mr + (int64_t)mi * mi) * psd_scale;
    }

    /* 16 个对数频带能量 + 相对频谱 */
    float band_e[HX01_N_BANDS];
    float band_sum = 0.0f;
    for (int b = 0; b < HX01_N_BANDS; b++) {
        int s = HX01_BAND_EDGES[b];
        int e = HX01_BAND_EDGES[b + 1];
        float acc = 0.0f;
        for (int k = s; k < e && k < HX01_FFT_BINS; k++) {
            acc += s_psd[k];
        }
        band_e[b] = acc;
        band_sum += acc;
    }
    float log_band_sum = log10f(band_sum + 1e-12f);

    out_feat[0] = log10f(rms);
    for (int b = 0; b < HX01_N_BANDS; b++) {
        float le = log10f(band_e[b] + 1e-12f);
        out_feat[1 + b] = le;
        out_feat[1 + HX01_N_BANDS + b] = le - log_band_sum;
    }

    /* 谱质心（归一化频率 bin / N_FFT）与谱平坦度（排除 DC bin 0） */
    float tot = 1e-12f;
    float weighted_k = 0.0f;
    float log_mant_sum = 0.0f;
    int exp_sum = 0;
    const int nz_bins = HX01_FFT_BINS - 1;
    for (int k = 1; k < HX01_FFT_BINS; k++) {
        float p = s_psd[k];
        tot += p;
        weighted_k += p * (float)k;
        log_mant_sum += fast_logf_mantissa(p + 1e-12f, &exp_sum);
    }
    float log_sum = (float)exp_sum * 0.69314718f + log_mant_sum;
    float centroid = (weighted_k / tot) / (float)HX01_FFT_SIZE;
    float flat = expf(log_sum / (float)nz_bins) / (tot / (float)nz_bins);

    out_feat[33] = centroid;
    out_feat[34] = flat;
}

static void clear_weak_window(hx01_dsp_ctx_t *ctx)
{
    ctx->active_bins = 0;
    ctx->inhale_bins = 0;
    ctx->bin_frames = 0;
    ctx->bin_active = 0;
    ctx->bin_inhale = false;
}

static bool weak_inhale(hx01_dsp_ctx_t *ctx, bool audible, bool direction)
{
    if (ctx->sensitivity < HX01_WEAK_SENSITIVITY || ctx->stable_state == HX01_BREATH_EXHALE) {
        return false;
    }
    if (audible) {
        ctx->bin_active++;
        ctx->bin_inhale |= direction;
    }
    if (++ctx->bin_frames == HX01_BIN_FRAMES) {
        bool active = ctx->bin_active >= 3;
        ctx->active_bins = (uint16_t)((ctx->active_bins << 1) | active);
        ctx->inhale_bins = (uint16_t)((ctx->inhale_bins << 1) | (active && ctx->bin_inhale));
        ctx->bin_frames = 0;
        ctx->bin_active = 0;
        ctx->bin_inhale = false;
    }
    if (!audible) return false;
    bool holding = ctx->stable_state == HX01_BREATH_INHALE;
    return __builtin_popcount(ctx->active_bins) >= (holding ? 6 : 8) &&
           __builtin_popcount(ctx->inhale_bins) >= (holding ? 1 : 2) &&
           (ctx->inhale_bins & 0x0fu);
}

static void track_phase(hx01_dsp_ctx_t *ctx, int prediction, int evidence, bool weak)
{
    if (ctx->stable_state == HX01_BREATH_NONE) {
        if (prediction == HX01_BREATH_INHALE && evidence) {
            ctx->inhale_score += evidence;
        } else if (prediction == HX01_BREATH_EXHALE || ctx->inhale_score <= 2) {
            ctx->inhale_score = 0;
        } else {
            ctx->inhale_score -= 2;
        }
        if (prediction != HX01_BREATH_EXHALE && (weak || ctx->inhale_score >= HX01_INHALE_SCORE)) {
            ctx->stable_state = HX01_BREATH_INHALE;
            ctx->inhale_frames = weak ? HX01_EVENT_FRAMES : HX01_INHALE_SCORE;
            ctx->inhale_score = 0;
            ctx->cand_count = 0;
            return;
        }
        if (prediction == HX01_BREATH_INHALE) {
            ctx->cand_count = 0;
            return;
        }
    }
    if (weak && ctx->stable_state == HX01_BREATH_INHALE && prediction == HX01_BREATH_NONE) {
        prediction = HX01_BREATH_INHALE;
    }
    if (prediction == ctx->stable_state) {
        if (prediction == HX01_BREATH_INHALE && ctx->inhale_frames < HX01_EVENT_FRAMES) {
            ctx->inhale_frames++;
        }
        ctx->cand_state = prediction;
        ctx->cand_count = 0;
        return;
    }
    if (prediction != ctx->cand_state) {
        ctx->cand_state = prediction;
        ctx->cand_count = 0;
    }
    int required = HX01_START_FRAMES;
    if (prediction == HX01_BREATH_INHALE) {
        required = HX01_REVERSAL_FRAMES;
    } else if (prediction == HX01_BREATH_NONE && ctx->inhale_frames >= HX01_EVENT_FRAMES) {
        required = HX01_RELEASE_FRAMES;
    }
    if (++ctx->cand_count < required) return;

    ctx->stable_state = prediction;
    ctx->cand_count = 0;
    ctx->inhale_frames = 0;
    ctx->inhale_score = 0;
    clear_weak_window(ctx);
}

static void process_one_frame(hx01_dsp_ctx_t *ctx, hx01_dsp_result_t *out)
{
    memset(out, 0, sizeof(*out));

    /* 计算当前 800 样本帧均值并慢速跟踪 DC */
    uint32_t sum = 0;
    for (int i = 0; i < HX01_WIN_SAMPLES; i++) {
        sum += ctx->win_buf[i];
    }
    float frame_mean = (float)sum / (float)HX01_WIN_SAMPLES;
    if (!ctx->dc_inited) {
        ctx->dc_est = frame_mean;
        ctx->dc_inited = true;
    } else {
        ctx->dc_est = 0.98f * ctx->dc_est + 0.02f * frame_mean;
    }

    /* 若正在执行环境底噪校准，只需计算 RMS 与 DC，跳过 FFT */
    if (ctx->cal_active) {
        out->state_changed = ctx->calibration_stopped_event;
        ctx->calibration_stopped_event = false;
        int32_t dc_q4 = (int32_t)(ctx->dc_est * 16.0f + 0.5f);
        int64_t sum_sq_q8 = 0;
        for (int i = 0; i < HX01_WIN_SAMPLES; i++) {
            int32_t x = ((int32_t)ctx->win_buf[i] << 4) - dc_q4;
            sum_sq_q8 += (int64_t)x * x;
        }
        float rms = sqrtf(((float)sum_sq_q8 / 256.0f) / (float)HX01_WIN_SAMPLES) + 1e-9f;
        out->frame_rms = rms;
        ctx->cal_rms_sum += rms;
        ctx->cal_dc_sum  += frame_mean;
        ctx->cal_frames_left--;
        if (ctx->cal_frames_left <= 0 && ctx->cal_frames_total > 0) {
            float avg_rms = ctx->cal_rms_sum / (float)ctx->cal_frames_total;
            ctx->noise_rms = clampf(avg_rms, HX01_MIN_NOISE_RMS, HX01_MAX_NOISE_RMS);
            ctx->dc_est    = ctx->cal_dc_sum / (float)ctx->cal_frames_total;
            ctx->cal_active = false;
            out->cal_just_done = true;
        }
        out->breath_state = ctx->stable_state;
        out->breath_intensity = (int)(ctx->intensity_ema + 0.5f);
        return;
    }

    float base[HX01_BASE_DIM];
    float rms = 0.0f;
    extract_base_feature(ctx->win_buf, ctx->dc_est, base, &rms);
    out->frame_rms = rms;

    /* 更新 3 帧上下文滑窗 [prev, curr, next] */
    if (ctx->hist_count == 0) {
        memcpy(ctx->base_hist[0], base, sizeof(base));
        memcpy(ctx->base_hist[1], base, sizeof(base));
        memcpy(ctx->base_hist[2], base, sizeof(base));
        ctx->hist_count = 1;
    } else if (ctx->hist_count == 1) {
        memcpy(ctx->base_hist[1], base, sizeof(base));
        memcpy(ctx->base_hist[2], base, sizeof(base));
        ctx->hist_count = 2;
    } else {
        memcpy(ctx->base_hist[0], ctx->base_hist[1], sizeof(base));
        memcpy(ctx->base_hist[1], ctx->base_hist[2], sizeof(base));
        memcpy(ctx->base_hist[2], base, sizeof(base));
        if (ctx->hist_count < 3) {
            ctx->hist_count = 3;
        }
    }

    /* 拼接 140 维特征：[prev, curr, next, curr - prev] */
    float feat[HX01_FEAT_DIM];
    memcpy(&feat[0],                  ctx->base_hist[0], HX01_BASE_DIM * sizeof(float));
    memcpy(&feat[HX01_BASE_DIM],      ctx->base_hist[1], HX01_BASE_DIM * sizeof(float));
    memcpy(&feat[HX01_BASE_DIM * 2],  ctx->base_hist[2], HX01_BASE_DIM * sizeof(float));
    for (int i = 0; i < HX01_BASE_DIM; i++) {
        feat[HX01_BASE_DIM * 3 + i] = ctx->base_hist[1][i] - ctx->base_hist[0][i];
    }

    float sens_norm = ((float)ctx->sensitivity - 50.0f) / 50.0f; /* -1.0 ~ +1.0 */
    float gate_rms  = ctx->noise_rms * (1.35f - 0.30f * sens_norm);

    float probs[HX01_N_CLASSES];
    if (rms < gate_rms) {
        /* 明显低于静默门限，直接快判无呼吸 */
        probs[0] = 0.95f;
        probs[1] = 0.025f;
        probs[2] = 0.025f;
    } else {
        float logits[HX01_N_CLASSES] = {
            HX01_B_EFF[0], HX01_B_EFF[1], HX01_B_EFF[2]
        };
        for (int i = 0; i < HX01_FEAT_DIM; i++) {
            float xi = feat[i];
            logits[0] += xi * HX01_W_EFF[i][0];
            logits[1] += xi * HX01_W_EFF[i][1];
            logits[2] += xi * HX01_W_EFF[i][2];
        }
        /* 灵敏度微调 class 0 (none) 偏置 */
        logits[0] -= 1.5f * sens_norm;

        float max_l = logits[0];
        if (logits[1] > max_l) max_l = logits[1];
        if (logits[2] > max_l) max_l = logits[2];

        float e0 = expf(logits[0] - max_l);
        float e1 = expf(logits[1] - max_l);
        float e2 = expf(logits[2] - max_l);
        float inv = 1.0f / (e0 + e1 + e2 + 1e-12f);
        probs[0] = e0 * inv;
        probs[1] = e1 * inv;
        probs[2] = e2 * inv;
    }

    /* 概率 EMA 平滑 */
    for (int c = 0; c < HX01_N_CLASSES; c++) {
        ctx->prob_ema[c] = HX01_EMA_ALPHA * probs[c] + (1.0f - HX01_EMA_ALPHA) * ctx->prob_ema[c];
    }

    int previous = ctx->stable_state;
    float ratio = rms / ctx->noise_rms;
    int pred = HX01_BREATH_NONE;
    if (ctx->prob_ema[1] > ctx->prob_ema[pred]) pred = HX01_BREATH_EXHALE;
    if (ctx->prob_ema[2] > ctx->prob_ema[pred]) pred = HX01_BREATH_INHALE;
    /* 归一化气流强度 0-100（相对底噪对数映射） */
    float raw_intensity = 0.0f;
    if (ratio > 1.25f) {
        /* ratio=1.25 -> 0, ratio=6.5 -> 100 */
        raw_intensity = 100.0f * log10f(ratio / 1.25f) / log10f(6.5f / 1.25f);
        raw_intensity = clampf(raw_intensity, 0.0f, 100.0f);
    }
    if (rms < gate_rms && ctx->stable_state == HX01_BREATH_NONE) {
        raw_intensity = 0.0f;
    }
    ctx->intensity_ema = HX01_INTENSITY_ALPHA * raw_intensity + (1.0f - HX01_INTENSITY_ALPHA) * ctx->intensity_ema;
    float inhale = probs[HX01_BREATH_INHALE];
    bool weak = weak_inhale(ctx, rms >= gate_rms && ctx->intensity_ema >= 2.5f,
                           inhale >= 0.20f && inhale > probs[HX01_BREATH_EXHALE]);
    int evidence = 0;
    if (inhale >= 0.55f && ratio > 1.25f) {
        evidence = ratio >= 2.0f ? 2 : 1;
    }
    track_phase(ctx, pred, evidence, weak);
    out->state_changed = previous != ctx->stable_state;
    int intensity_int = (int)(ctx->intensity_ema + 0.5f);
    if (intensity_int < 0) intensity_int = 0;
    if (intensity_int > 100) intensity_int = 100;
    if (ctx->stable_state == HX01_BREATH_NONE && intensity_int < 3) {
        intensity_int = 0;
    }

    out->breath_state     = ctx->stable_state;
    out->breath_intensity = intensity_int;
}

void hx01_dsp_init(hx01_dsp_ctx_t *ctx, float noise_rms, int sensitivity)
{
    init_dsp_tables();
    memset(ctx, 0, sizeof(*ctx));
    ctx->noise_rms = (noise_rms >= HX01_MIN_NOISE_RMS && noise_rms <= HX01_MAX_NOISE_RMS)
                     ? noise_rms : HX01_DEFAULT_NOISE_RMS;
    hx01_dsp_set_sensitivity(ctx, sensitivity);
    ctx->prob_ema[0] = 1.0f;
    ctx->stable_state = HX01_BREATH_NONE;
    ctx->cand_state   = HX01_BREATH_NONE;
}

void hx01_dsp_set_sensitivity(hx01_dsp_ctx_t *ctx, int sensitivity)
{
    if (sensitivity < 0) sensitivity = 0;
    if (sensitivity > 100) sensitivity = 100;
    if (ctx->sensitivity != sensitivity) {
        clear_weak_window(ctx);
        ctx->inhale_score = 0;
    }
    ctx->sensitivity = sensitivity;
}

void hx01_dsp_start_calibration(hx01_dsp_ctx_t *ctx, int frames)
{
    if (frames <= 0) frames = 80;
    bool active = ctx->stable_state != HX01_BREATH_NONE || ctx->calibration_stopped_event;
    hx01_dsp_init(ctx, ctx->noise_rms, ctx->sensitivity);
    ctx->calibration_stopped_event = active;
    ctx->cal_active       = true;
    ctx->cal_frames_left  = frames;
    ctx->cal_frames_total = frames;
    ctx->cal_rms_sum      = 0.0f;
    ctx->cal_dc_sum       = 0.0f;
}

bool hx01_dsp_is_calibrating(const hx01_dsp_ctx_t *ctx)
{
    return ctx->cal_active;
}

bool hx01_dsp_feed(hx01_dsp_ctx_t *ctx, const uint16_t *samples, size_t count, hx01_dsp_result_t *out)
{
    bool produced = false;
    size_t idx = 0;
    while (idx < count) {
        size_t need = HX01_WIN_SAMPLES - ctx->win_fill;
        size_t take = (count - idx < need) ? (count - idx) : need;
        memcpy(&ctx->win_buf[ctx->win_fill], &samples[idx], take * sizeof(uint16_t));
        ctx->win_fill += take;
        idx += take;

        if (ctx->win_fill == HX01_WIN_SAMPLES) {
            process_one_frame(ctx, out);
            produced = true;
            /* 滑动 400 样本（50% 重叠） */
            memmove(&ctx->win_buf[0], &ctx->win_buf[HX01_HOP_SAMPLES],
                    (HX01_WIN_SAMPLES - HX01_HOP_SAMPLES) * sizeof(uint16_t));
            ctx->win_fill = HX01_WIN_SAMPLES - HX01_HOP_SAMPLES;
        }
    }
    return produced;
}
