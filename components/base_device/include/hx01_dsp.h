#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HX01_BREATH_NONE   = 0,
    HX01_BREATH_ACTIVE = 1,
    /* 兼容旧枚举名：底层已将呼气/吸气合并为二态（0=静息, 1=呼吸中），不再输出 2 */
    HX01_BREATH_EXHALE = HX01_BREATH_ACTIVE,
    HX01_BREATH_INHALE = 2,
} hx01_breath_state_t;

typedef struct {
    int   breath_state;     /* 0=静息(HX01_BREATH_NONE), 1=呼吸中(HX01_BREATH_ACTIVE)，不再输出 2 */
    int   breath_intensity; /* 0-100 归一化气流强度 */
    float frame_rms;        /* 当前帧 AC RMS（调试用） */
    bool  state_changed;    /* 本帧是否发生稳定状态跳变 */
    bool  cal_just_done;    /* 本帧是否刚完成底噪校准 */
} hx01_dsp_result_t;

typedef struct {
    /* 800 样本滑动窗（400 上帧 + 400 当前帧） */
    uint16_t win_buf[800];
    size_t   win_fill;

    /* 3 帧基础特征滑窗 [prev, curr, next] */
    float base_hist[3][35];
    int   hist_count;

    /* 自适应 DC 基准与底噪 RMS */
    float dc_est;
    bool  dc_inited;
    float noise_rms;

    /* 参数：灵敏度 0-100（默认 50） */
    int   sensitivity;

    /* 二分类概率 EMA（[0]=静息, [1]=呼吸中）与防抖状态机 */
    float prob_ema[2];
    int   stable_state;
    int   cand_state;
    int   cand_count;
    float intensity_ema;
    uint16_t active_bins;
    uint16_t breath_bins;
    uint8_t  bin_frames;
    uint8_t  bin_active;
    bool     bin_breath;
    uint8_t  active_frames;
    bool  calibration_stopped_event;

    /* 底噪校准状态 */
    bool  cal_active;
    int   cal_frames_left;
    int   cal_frames_total;
    float cal_rms_sum;
    float cal_dc_sum;
} hx01_dsp_ctx_t;

/* 初始化 DSP 上下文与静态查表（Hann 窗 + FFT 旋转因子） */
void hx01_dsp_init(hx01_dsp_ctx_t *ctx, float noise_rms, int sensitivity);

/* 运行时更新灵敏度（0-100） */
void hx01_dsp_set_sensitivity(hx01_dsp_ctx_t *ctx, int sensitivity);

/* 启动底噪校准（frames 帧，如 80 帧 = 2.0 秒） */
void hx01_dsp_start_calibration(hx01_dsp_ctx_t *ctx, int frames);

/* 查询校准中状态 */
bool hx01_dsp_is_calibrating(const hx01_dsp_ctx_t *ctx);

/* 喂入新采集的原始 12-bit ADC 样本；每攒满 400 样本 (25ms) 执行一次推理并返回 true */
bool hx01_dsp_feed(hx01_dsp_ctx_t *ctx, const uint16_t *samples, size_t count, hx01_dsp_result_t *out);

#ifdef __cplusplus
}
#endif
