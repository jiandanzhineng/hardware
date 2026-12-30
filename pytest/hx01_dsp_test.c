#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../components/base_device/hx01_dsp.c"

static void repeat(hx01_dsp_ctx_t *ctx, int state, int frames)
{
    for (int frame = 0; frame < frames; frame++) {
        track_breath(ctx, state, false);
    }
}

static void test_binary_prob_merge(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 120.0f, 50);
    /* probs[1] 与 probs[2] 单独都低于 probs[0]，但合并后 p_breath=0.58 > p_none=0.42 */
    const float split_probs[HX01_N_CLASSES] = {0.42f, 0.30f, 0.28f};
    for (int frame = 0; frame < 6; frame++) {
        update_binary_prob_ema(&ctx, split_probs);
    }
    assert(ctx.prob_ema[1] > ctx.prob_ema[0]);
    assert(fabsf((ctx.prob_ema[0] + ctx.prob_ema[1]) - 1.0f) < 1e-4f);

    const float quiet_probs[HX01_N_CLASSES] = {0.95f, 0.025f, 0.025f};
    for (int frame = 0; frame < 6; frame++) {
        update_binary_prob_ema(&ctx, quiet_probs);
    }
    assert(ctx.prob_ema[0] > ctx.prob_ema[1]);
}

static void test_start_and_noise_rejection(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 120.0f, 50);

    /* 1-2 帧偶发脉冲噪声不应触发呼吸中 */
    for (int pulse = 0; pulse < 10; pulse++) {
        repeat(&ctx, HX01_BREATH_ACTIVE, 2);
        assert(ctx.stable_state == HX01_BREATH_NONE);
        repeat(&ctx, HX01_BREATH_NONE, 1);
        assert(ctx.stable_state == HX01_BREATH_NONE);
    }

    /* 连续 3 帧触发起判 */
    repeat(&ctx, HX01_BREATH_ACTIVE, 2);
    assert(ctx.stable_state == HX01_BREATH_NONE);
    repeat(&ctx, HX01_BREATH_ACTIVE, 1);
    assert(ctx.stable_state == HX01_BREATH_ACTIVE);
    assert(ctx.active_frames == HX01_START_FRAMES);

    /* 短呼吸（< HX01_EVENT_FRAMES）连续 3 帧静默即释放 */
    repeat(&ctx, HX01_BREATH_NONE, 2);
    assert(ctx.stable_state == HX01_BREATH_ACTIVE);
    repeat(&ctx, HX01_BREATH_NONE, 1);
    assert(ctx.stable_state == HX01_BREATH_NONE);
    assert(ctx.active_frames == 0);

    /* 兼容非零预测值一律归一为 HX01_BREATH_ACTIVE (1)，绝不输出 2 */
    repeat(&ctx, HX01_BREATH_INHALE, 3);
    assert(ctx.stable_state == HX01_BREATH_ACTIVE);
}

static void test_sustained_release_hysteresis(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 120.0f, 50);

    repeat(&ctx, HX01_BREATH_ACTIVE, 3);
    assert(ctx.stable_state == HX01_BREATH_ACTIVE);
    repeat(&ctx, HX01_BREATH_ACTIVE, 100);
    assert(ctx.active_frames == HX01_EVENT_FRAMES);

    /* 持续呼吸后的短暂缺口（< HX01_RELEASE_FRAMES）保持呼吸中 */
    repeat(&ctx, HX01_BREATH_NONE, HX01_RELEASE_FRAMES - 1);
    assert(ctx.stable_state == HX01_BREATH_ACTIVE);

    /* 缺口中途恢复呼吸后重新计时 */
    repeat(&ctx, HX01_BREATH_ACTIVE, 1);
    repeat(&ctx, HX01_BREATH_NONE, HX01_RELEASE_FRAMES - 1);
    assert(ctx.stable_state == HX01_BREATH_ACTIVE);

    /* 连续 HX01_RELEASE_FRAMES 帧静默后释放 */
    repeat(&ctx, HX01_BREATH_NONE, 1);
    assert(ctx.stable_state == HX01_BREATH_NONE);
    assert(ctx.active_frames == 0);
}

static void test_weak_window(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 40.0f, 100);

    /* 持续高能量但无分类证据（breath_hint=false）的非呼吸噪声绝不误触发 */
    for (int frame = 0; frame < 160; frame++) {
        assert(!weak_breath(&ctx, true, false));
    }
    assert(ctx.active_bins == UINT16_MAX && ctx.breath_bins == 0);

    /* 灵敏度 < 70 时不启用弱呼吸窗口，且切换灵敏度清空窗口 */
    hx01_dsp_set_sensitivity(&ctx, 50);
    assert(!ctx.active_bins && !ctx.breath_bins);
    for (int frame = 0; frame < 80; frame++) {
        assert(!weak_breath(&ctx, true, true));
    }
    assert(!ctx.active_bins && !ctx.breath_bins);

    /* 灵敏度 >= 70 时，持续 8 个活跃 125ms 段且含分类证据后补判呼吸中 */
    hx01_dsp_set_sensitivity(&ctx, 100);
    for (int frame = 0; frame < 80; frame++) {
        bool audible = (frame % 5) != 0;
        bool hint = (frame % 10) == 4;
        bool weak = weak_breath(&ctx, audible, hint);
        track_breath(&ctx, HX01_BREATH_NONE, weak);
        if (frame < 39) {
            assert(ctx.stable_state == HX01_BREATH_NONE);
        } else {
            assert(ctx.stable_state == HX01_BREATH_ACTIVE);
        }
    }

    /* 静音持续 HX01_RELEASE_FRAMES 帧后释放并清空弱呼吸窗口 */
    for (int frame = 0; frame < HX01_RELEASE_FRAMES - 1; frame++) {
        bool weak = weak_breath(&ctx, false, false);
        assert(!weak);
        track_breath(&ctx, HX01_BREATH_NONE, weak);
        assert(ctx.stable_state == HX01_BREATH_ACTIVE);
    }
    track_breath(&ctx, HX01_BREATH_NONE, weak_breath(&ctx, false, false));
    assert(ctx.stable_state == HX01_BREATH_NONE);
    assert(!ctx.active_bins && !ctx.breath_bins && !ctx.bin_frames && !ctx.bin_active && !ctx.bin_breath);
}

static void fill_airflow_pcm(uint16_t *buf, size_t n, int amp)
{
    uint32_t seed = 0x12345678u;
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        int32_t r = (int32_t)((seed >> 21) & 0x7FFu) - 1024; /* [-1024, 1023] */
        int32_t val = 1800 + (r * amp) / 1024;
        if (val < 0) val = 0;
        if (val > 4095) val = 4095;
        buf[i] = (uint16_t)val;
    }
}

static void test_feed_main_classifier_and_pulse(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_result_t result;
    uint16_t quiet[400];
    uint16_t breath[400];

    for (int i = 0; i < 400; i++) {
        quiet[i] = (uint16_t)(1800 + ((i % 2) ? 15 : -15));
    }
    fill_airflow_pcm(breath, 400, 900);

    /* sensitivity=50（<70，禁用弱呼吸补判），验证主分类路径本身起判与释放 */
    hx01_dsp_init(&ctx, 100.0f, 50);
    assert(!hx01_dsp_feed(&ctx, quiet, 400, &result));
    for (int frame = 0; frame < 10; frame++) {
        assert(hx01_dsp_feed(&ctx, quiet, 400, &result));
        assert(result.breath_state == HX01_BREATH_NONE);
        assert(!result.state_changed);
    }

    /* 1 帧短脉冲噪声经过重叠窗与 EMA 后仍不应误触发 */
    assert(hx01_dsp_feed(&ctx, breath, 400, &result));
    assert(result.breath_state == HX01_BREATH_NONE);
    for (int frame = 0; frame < 10; frame++) {
        assert(hx01_dsp_feed(&ctx, quiet, 400, &result));
        assert(result.breath_state == HX01_BREATH_NONE);
    }

    /* 持续气流输入：验证精确起判边沿且绝不输出 2 */
    int start_edges = 0;
    for (int frame = 0; frame < 30; frame++) {
        assert(hx01_dsp_feed(&ctx, breath, 400, &result));
        assert(result.breath_state == HX01_BREATH_NONE || result.breath_state == HX01_BREATH_ACTIVE);
        if (result.state_changed && result.breath_state == HX01_BREATH_ACTIVE) {
            start_edges++;
        }
    }
    assert(start_edges == 1);
    assert(result.breath_state == HX01_BREATH_ACTIVE);
    assert(ctx.active_bins == 0 && ctx.breath_bins == 0);

    /* 恢复静音：验证精确释放边沿 */
    int stop_edges = 0;
    for (int frame = 0; frame < 20; frame++) {
        assert(hx01_dsp_feed(&ctx, quiet, 400, &result));
        assert(result.breath_state == HX01_BREATH_NONE || result.breath_state == HX01_BREATH_ACTIVE);
        if (result.state_changed && result.breath_state == HX01_BREATH_NONE) {
            stop_edges++;
        }
    }
    assert(stop_edges == 1);
    assert(result.breath_state == HX01_BREATH_NONE);
}

static void test_calibration(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_result_t result;
    uint16_t samples[400];
    for (int index = 0; index < 400; index++) {
        samples[index] = (uint16_t)(1800 + (index % 2 ? 100 : -100));
    }
    hx01_dsp_init(&ctx, 245.0f, 100);
    repeat(&ctx, HX01_BREATH_ACTIVE, 30);
    for (int frame = 0; frame < 30; frame++) {
        weak_breath(&ctx, true, true);
    }
    ctx.intensity_ema = 35.0f;
    hx01_dsp_start_calibration(&ctx, 80);
    assert(!ctx.active_bins && !ctx.breath_bins);
    assert(!hx01_dsp_feed(&ctx, samples, 400, &result));
    for (int frame = 0; frame < 100; frame++) {
        assert(hx01_dsp_feed(&ctx, samples, 400, &result));
        assert(result.state_changed == (frame == 0));
        assert(result.cal_just_done == (frame == 79));
        assert(!result.breath_intensity && result.breath_state == HX01_BREATH_NONE);
    }
    assert(ctx.noise_rms == 100.0f && ctx.sensitivity == 100);
    assert(!ctx.active_frames);
}

int main(void)
{
    test_binary_prob_merge();
    test_start_and_noise_rejection();
    test_sustained_release_hysteresis();
    test_weak_window();
    test_feed_main_classifier_and_pulse();
    test_calibration();
    puts("HX01 DSP tests passed");
    return 0;
}
