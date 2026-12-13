#include <assert.h>
#include <stdio.h>
#include "../components/base_device/hx01_dsp.c"

static void repeat(hx01_dsp_ctx_t *ctx, int phase, int frames)
{
    for (int frame = 0; frame < frames; frame++) {
        track_phase(ctx, phase, phase == HX01_BREATH_INHALE, false);
    }
}

static void test_inhale(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 120, 100);
    repeat(&ctx, HX01_BREATH_INHALE, 9);
    assert(ctx.stable_state == HX01_BREATH_NONE);
    repeat(&ctx, HX01_BREATH_NONE, 20);
    assert(ctx.inhale_score == 0);
    for (int pulse = 0; pulse < 12; pulse++) {
        repeat(&ctx, HX01_BREATH_INHALE, 6);
        assert(ctx.stable_state == HX01_BREATH_NONE);
        repeat(&ctx, HX01_BREATH_NONE, 3);
    }
    for (int frame = 0; frame < 30; frame++) {
        track_phase(&ctx, HX01_BREATH_INHALE, 0, false);
    }
    assert(ctx.stable_state == HX01_BREATH_NONE);
    repeat(&ctx, HX01_BREATH_INHALE, 7);
    repeat(&ctx, HX01_BREATH_NONE, 1);
    repeat(&ctx, HX01_BREATH_INHALE, 4);
    assert(ctx.stable_state == HX01_BREATH_NONE);
    repeat(&ctx, HX01_BREATH_INHALE, 1);
    assert(ctx.stable_state == HX01_BREATH_INHALE);
    repeat(&ctx, HX01_BREATH_NONE, 3);
    assert(ctx.stable_state == HX01_BREATH_NONE);

    repeat(&ctx, HX01_BREATH_INHALE, 10);
    assert(ctx.stable_state == HX01_BREATH_INHALE);
    repeat(&ctx, HX01_BREATH_INHALE, 3000);
    assert(ctx.inhale_frames == HX01_EVENT_FRAMES);
    repeat(&ctx, HX01_BREATH_NONE, 8);
    assert(ctx.stable_state == HX01_BREATH_INHALE);
    repeat(&ctx, HX01_BREATH_INHALE, 2);
    repeat(&ctx, HX01_BREATH_NONE, 9);
    assert(ctx.stable_state == HX01_BREATH_NONE);
    assert(!ctx.inhale_score && !ctx.inhale_frames);
}

static void test_weak_continuity(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 120, 100);
    repeat(&ctx, HX01_BREATH_INHALE, 10);
    for (int frame = 0; frame < 10; frame++) {
        track_phase(&ctx, HX01_BREATH_INHALE, frame % 2 == 0, false);
    }
    repeat(&ctx, HX01_BREATH_NONE, 8);
    assert(ctx.stable_state == HX01_BREATH_INHALE);
    repeat(&ctx, HX01_BREATH_NONE, 1);
    assert(ctx.stable_state == HX01_BREATH_NONE);
}

static void test_strong_start(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 40, 100);
    for (int frame = 0; frame < 4; frame++) {
        track_phase(&ctx, HX01_BREATH_INHALE, 2, false);
        assert(ctx.stable_state == HX01_BREATH_NONE);
    }
    track_phase(&ctx, HX01_BREATH_INHALE, 2, false);
    assert(ctx.stable_state == HX01_BREATH_INHALE);
}

static void test_weak_window(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 40, 100);
    for (int frame = 0; frame < 160; frame++) {
        assert(!weak_inhale(&ctx, true, false));
    }
    assert(ctx.active_bins == UINT16_MAX && ctx.inhale_bins == 0);
    hx01_dsp_set_sensitivity(&ctx, 50);
    for (int frame = 0; frame < 80; frame++) {
        assert(!weak_inhale(&ctx, true, true));
    }
    assert(!ctx.active_bins && !ctx.inhale_bins);
    hx01_dsp_set_sensitivity(&ctx, 100);
    for (int frame = 0; frame < 160; frame++) {
        bool audible = frame % 5 != 0;
        bool weak = weak_inhale(&ctx, audible, frame % 10 == 4);
        track_phase(&ctx, HX01_BREATH_NONE, 0, weak);
        if (frame < 39) assert(ctx.stable_state == HX01_BREATH_NONE);
        else assert(ctx.stable_state == HX01_BREATH_INHALE);
    }
    for (int frame = 0; frame < 9; frame++) {
        track_phase(&ctx, HX01_BREATH_NONE, 0, weak_inhale(&ctx, false, false));
    }
    assert(ctx.stable_state == HX01_BREATH_NONE);
    assert(!ctx.active_bins && !ctx.inhale_bins);
    for (int frame = 0; frame < 80; frame++) {
        bool audible = frame % 10 >= 5;
        bool weak = weak_inhale(&ctx, audible, audible);
        track_phase(&ctx, HX01_BREATH_NONE, 0, weak);
    }
    assert(ctx.stable_state == HX01_BREATH_INHALE);
    repeat(&ctx, HX01_BREATH_NONE, 9);
    for (int frame = 0; frame < 80; frame++) {
        weak_inhale(&ctx, true, true);
    }
    track_phase(&ctx, HX01_BREATH_EXHALE, 0, true);
    assert(ctx.stable_state == HX01_BREATH_NONE);
    repeat(&ctx, HX01_BREATH_EXHALE, 2);
    assert(ctx.stable_state == HX01_BREATH_EXHALE);
    assert(!ctx.active_bins && !ctx.inhale_bins);
}

static void test_reversal(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_init(&ctx, 120, 50);
    repeat(&ctx, HX01_BREATH_INHALE, 80);
    repeat(&ctx, HX01_BREATH_EXHALE, 3);
    assert(ctx.stable_state == HX01_BREATH_EXHALE);
    repeat(&ctx, HX01_BREATH_INHALE, 4);
    assert(ctx.stable_state == HX01_BREATH_EXHALE);
    repeat(&ctx, HX01_BREATH_INHALE, 1);
    assert(ctx.stable_state == HX01_BREATH_INHALE);
}

static void test_calibration(void)
{
    hx01_dsp_ctx_t ctx;
    hx01_dsp_result_t result;
    uint16_t samples[400];
    for (int index = 0; index < 400; index++) samples[index] = 1800 + (index % 2 ? 100 : -100);
    hx01_dsp_init(&ctx, 245, 100);
    repeat(&ctx, HX01_BREATH_INHALE, 70);
    for (int frame = 0; frame < 30; frame++) weak_inhale(&ctx, true, true);
    ctx.intensity_ema = 35;
    hx01_dsp_start_calibration(&ctx, 80);
    assert(!ctx.active_bins && !ctx.inhale_bins);
    assert(!hx01_dsp_feed(&ctx, samples, 400, &result));
    for (int frame = 0; frame < 100; frame++) {
        assert(hx01_dsp_feed(&ctx, samples, 400, &result));
        assert(result.state_changed == (frame == 0));
        assert(result.cal_just_done == (frame == 79));
        assert(!result.breath_intensity && result.breath_state == HX01_BREATH_NONE);
    }
    assert(ctx.noise_rms == 100 && ctx.sensitivity == 100);
    assert(!ctx.inhale_frames && !ctx.inhale_score);
}

int main(void)
{
    test_inhale();
    test_weak_continuity();
    test_strong_start();
    test_weak_window();
    test_reversal();
    test_calibration();
    puts("HX01 DSP tests passed");
    return 0;
}
