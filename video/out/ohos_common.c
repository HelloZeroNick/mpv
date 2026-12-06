/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "config.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/tone_mapping.h>

#include "osdep/threads.h"
#include "osdep/timer.h"

#include "ohos_common.h"
#include "ohos_hdr_vivid.h"
#include "common/msg.h"
#include "video/mp_image.h"
#include "vo.h"

// Vsync clock; see the comment above vsync_lock below.
#if HAVE_NATIVE_VSYNC
#include <native_vsync/native_vsync.h>
#endif

// Display refresh rate for VOCTRL_GET_DISPLAY_FPS; see vo_ohos_display_fps().
// Guarded so a build whose SDK predates API 12 and has no display manager
// header still compiles, in which case the VOCTRL keeps reporting
// VO_NOTIMPL-ish behaviour and display-synced modes stay off.
#if HAVE_NATIVE_DISPLAY_MANAGER
#include <window_manager/oh_display_manager.h>
#endif

#if HAVE_NATIVE_VSYNC
/*
 * The vsync clock.
 *
 * This is the only source of truth about when the display actually shows a
 * frame, and therefore the only thing that can tell mpv the real frame
 * interval. Without it vo.c falls back to "make up some crap": it stamps each
 * flip with mp_time_ns() and measures the interval between *flips* instead of
 * between *vsyncs*. That is harmless as long as the swapchain throttles to the
 * display, but the HarmonyOS Vulkan surface does not - mpv then flips as fast
 * as it can draw (measured: ~320 Hz on a 60 Hz panel), the measured interval
 * collapses to the draw time, and vo.c's estimated-display-fps adopts that as
 * the refresh rate and schedules frames every 3 ms. The renderer then has no
 * reason to slow down, so the loop is self-consistent and pins itself there,
 * which is what made --video-sync=display-resample run away.
 *
 * The connection and the clock it feeds are process-wide on purpose: the
 * platform may dispatch a callback while the VO is being torn down, so the
 * callback must not touch memory owned by the VO. It only reads and writes the
 * statics below, and the generation token drops callbacks that belong to a
 * session that has already been stopped.
 */
static mp_static_mutex vsync_lock = MP_STATIC_MUTEX_INITIALIZER;
static OH_NativeVSync *vsync_conn;
static bool vsync_alive;
static uintptr_t vsync_generation;
static int64_t vsync_period_ns;
static int64_t vsync_last_cb_ns;
static int64_t vsync_last_arm_ns;
static int64_t vsync_reported_ns;
// Set by the callback, consumed by the VO thread; see vo_ohos_get_vsync().
static bool vsync_period_changed;
static bool vsync_arm_failed;
// The period last announced to the core, and when. Compared against instead of
// the previous measurement so that a rate-limited change is not forgotten, and
// so that a period which jitters around the threshold does not wake the core on
// every frame.
static int64_t vsync_announced_period_ns;
static int64_t vsync_changed_ns;

// The band of display intervals mpv can sensibly sync to, the same one vo.c's
// check_estimated_display_fps() trusts for a measured interval. Anything
// outside it is not a refresh rate to schedule frames against.
#define VSYNC_PERIOD_MIN_NS INT64_C(2500000)  // 400 Hz
#define VSYNC_PERIOD_MAX_NS INT64_C(50000000) // 20 Hz

static void vsync_stop(void);

// One vsync of the display, on the platform's vsync thread, once per refresh.
static void vsync_on_frame(long long timestamp, void *data)
{
    // The platform timestamp is on a clock mpv does not otherwise use. The
    // time of the callback on mpv's own clock is the same instant, and the
    // dispatch delay is small and constant, so it cancels out of the intervals
    // this clock is used for.
    (void)timestamp;

    mp_mutex_lock(&vsync_lock);
    if (!vsync_conn || !vsync_alive || (uintptr_t)data != vsync_generation) {
        // Dispatched before the connection was stopped.
        mp_mutex_unlock(&vsync_lock);
        return;
    }

    int64_t now = mp_time_ns();
    long long period = 0;
    if (OH_NativeVSync_GetPeriod(vsync_conn, &period) != 0 || period <= 0)
        period = 0;

    // Only trust a period the core itself would accept. Taking an out-of-band
    // one is worse than taking none: update_display_fps() turns it straight
    // into nominal_vsync_interval, which schedules frames. The concrete case
    // is an LTPO panel idling at a few Hz while playback is paused - a 100 ms
    // period would become display_fps = 10, num_vsyncs would round to 0, and
    // every frame would then be dropped once playback resumes, with no flip
    // left to drive the measurement back up.
    if (period > 0 && period >= VSYNC_PERIOD_MIN_NS &&
        period <= VSYNC_PERIOD_MAX_NS) {
        vsync_period_ns = period;

        // The core only re-reads the refresh rate when it is told the window
        // state changed, so a rate change has to be announced. The flag is
        // picked up by the VO thread in vo_ohos_get_vsync(), which keeps this
        // callback free of any core-facing call: it only touches the statics
        // above and the platform connection.
        int64_t announced = vsync_announced_period_ns;
        bool first = announced <= 0;
        bool changed = first ||
            period > announced + announced / 20 ||
            period < announced - announced / 20;
        // Rate-limited: the period is noisy for a few frames around a switch,
        // and each announcement costs a core wakeup.
        if (changed && (first ||
                        now - vsync_changed_ns > MP_TIME_MS_TO_NS(200))) {
            vsync_period_changed = true;
            vsync_announced_period_ns = period;
            vsync_changed_ns = now;
        }
    }
    vsync_last_cb_ns = now;

    // One request covers exactly one vsync, so the clock only keeps running
    // while it is re-armed from inside the callback.
    if (OH_NativeVSync_RequestFrame(vsync_conn, vsync_on_frame, data) != 0) {
        // The connection itself is still valid; vsync_stop() destroys it. Only
        // stop trusting the clock, so that a stale period is never reported.
        vsync_alive = false;
        vsync_arm_failed = true;
    }

    mp_mutex_unlock(&vsync_lock);
}

// Start the clock, or restart it on the connection that is already there.
// Done on first use rather than at init, so that the VO which does not ask for
// presentation feedback (ohcodec_embed) does not keep a callback running at the
// refresh rate for nothing.
static void vsync_start(struct vo *vo)
{
    int ret = -1;

    mp_mutex_lock(&vsync_lock);
    // Created once for the life of the process and deliberately never
    // destroyed. The platform dispatches callbacks on its own vsync thread and
    // does not synchronise OH_NativeVSync_Destroy() with a callback that is
    // already being dispatched, so tearing the connection down at VO teardown
    // can free the receiver underneath that thread. One small object, reused
    // across VO lifetimes, removes the race instead of narrowing it.
    if (!vsync_conn) {
        static const char name[] = "mpv"; // only labels it in system traces
        vsync_conn = OH_NativeVSync_Create(name,
                                          (unsigned int)(sizeof(name) - 1));
    }

    // Timestamped even on failure, so a platform without a vsync does not get
    // asked again on every frame.
    vsync_last_arm_ns = mp_time_ns();
    if (vsync_conn) {
        // The new generation drops any callback still in flight from the
        // previous session: it fails the token check and is not re-armed.
        vsync_generation++;
        vsync_alive = true;
        vsync_period_ns = 0;
        vsync_last_cb_ns = 0;
        vsync_reported_ns = 0;
        vsync_period_changed = false;
        vsync_arm_failed = false;
        vsync_announced_period_ns = 0;
        vsync_changed_ns = 0;
        ret = OH_NativeVSync_RequestFrame(vsync_conn, vsync_on_frame,
                                          (void *)vsync_generation);
        if (ret != 0)
            vsync_alive = false;
    }
    mp_mutex_unlock(&vsync_lock);

    if (!vsync_conn) {
        MP_VERBOSE(vo, "No vsync clock available, display timing falls back "
                       "to the reported refresh rate.\n");
    } else if (ret != 0) {
        MP_VERBOSE(vo, "Vsync request failed (%d), display timing falls back "
                       "to the reported refresh rate.\n", ret);
    }
}

// Keep the clock running. One request covers exactly one vsync, and the
// platform drops pending requests when the app is suspended, so the clock can
// go quiet without ever reporting an error: staleness has to be detected here
// rather than waited for in the callback. A failed re-arm stops it on purpose,
// and is retried the same way. Rate-limited so that a platform with no working
// vsync is not asked again on every frame.
static void vsync_ensure(struct vo *vo)
{
    int64_t now = mp_time_ns();

    mp_mutex_lock(&vsync_lock);
    bool have_conn = vsync_conn != NULL;
    // Nothing has ticked for many refreshes: suspended, or stopped after a
    // failed re-arm. Either way the last known period is no longer trustworthy
    // until a callback confirms the clock is running again.
    bool stalled = vsync_last_cb_ns <= 0 ||
                   now - vsync_last_cb_ns > MP_TIME_MS_TO_NS(500);
    // mp_time_ns() counts from mp_time_init(), so 0 is not "long ago": without
    // the first term a VO created in the first second of the process would
    // wait a full second before the clock is ever started.
    bool retry = !vsync_last_arm_ns ||
                 now - vsync_last_arm_ns > MP_TIME_MS_TO_NS(1000);
    if (have_conn && stalled && retry) {
        vsync_last_arm_ns = now;
        vsync_alive = OH_NativeVSync_RequestFrame(vsync_conn, vsync_on_frame,
                                                  (void *)vsync_generation) == 0;
    }
    mp_mutex_unlock(&vsync_lock);

    if (!have_conn && retry)
        vsync_start(vo);
}

// Stop the clock but keep the connection (see vsync_start(): it must never be
// destroyed while a callback can still be dispatched on it).
static void vsync_stop(void)
{
    mp_mutex_lock(&vsync_lock);
    vsync_generation++;
    vsync_alive = false;
    vsync_period_ns = 0;
    vsync_last_cb_ns = 0;
    vsync_last_arm_ns = 0;
    vsync_reported_ns = 0;
    vsync_period_changed = false;
    vsync_arm_failed = false;
    vsync_announced_period_ns = 0;
    vsync_changed_ns = 0;
    mp_mutex_unlock(&vsync_lock);
}

// The period the panel currently runs at, in ns, or 0 when the clock has not
// delivered a callback yet. The last measured value survives a stall on
// purpose: the panel keeps its rate across a suspend, and the 120 Hz default
// the display manager reports is exactly the wrong answer for a 60 Hz panel.
// Only vsync_stop() clears it, because then nothing is being measured at all.
static int64_t vsync_period(void)
{
    mp_mutex_lock(&vsync_lock);
    int64_t period = vsync_period_ns;
    mp_mutex_unlock(&vsync_lock);
    return period;
}

/*
 * Presentation feedback, for vo_vsync_info.
 *
 * vo.c only ever uses the *difference* between two of these times, so what
 * matters is that they land on the display's vsync grid: then the measured
 * interval is one period (or a multiple, when a vsync was actually missed),
 * instead of the time the renderer happened to take. That is the whole
 * difference between "this frame was shown now" and "we finished drawing now",
 * and it is what keeps --video-sync=display-resample from chasing the draw
 * time.
 *
 * Deliberately built on mp_time_ns() rather than the callback's timestamp: the
 * platform stamp is on a clock mpv does not use anywhere else, and mixing the
 * two domains would put every derived target on the wrong timeline.
 */
void vo_ohos_get_vsync(struct vo *vo, struct vo_vsync_info *info)
{
    vsync_ensure(vo);

    int64_t now = mp_time_ns();

    mp_mutex_lock(&vsync_lock);

    int64_t period = vsync_alive ? vsync_period_ns : 0;
    int64_t last = vsync_alive ? vsync_last_cb_ns : 0;

    bool changed = vsync_period_changed;
    bool failed = vsync_arm_failed;
    vsync_period_changed = false;
    vsync_arm_failed = false;

    int64_t display_time = 0;

    if (period > 0 && last > 0) {
        // The next vsync after the last callback is when this frame goes out.
        int64_t next = last + period;

        if (now - next > 2 * period || next < vsync_reported_ns) {
            // No usable grid time this frame: the clock stalled (the panel or
            // the app was suspended), or two flips landed inside one refresh
            // and both are shown by the same vsync.
            //
            // Echo the last reported time rather than leaving the field unset.
            // Unset makes vo.c substitute mp_time_ns(), which is exactly the
            // off-grid stamp this clock exists to replace, and it poisons
            // in->vsync_samples with a phase-random interval. A time that does
            // not advance instead makes the core take its "did not advance"
            // branch and reset its timing history - deterministic, and over
            // within two frames. Never invent a later grid time: that is a
            // prediction, and the core would schedule into the future on it.
            display_time = vsync_reported_ns;
        } else {
            vsync_reported_ns = next;
            display_time = next;
        }
    }

    mp_mutex_unlock(&vsync_lock);

    if (display_time > 0) {
        info->last_queue_display_time = display_time;
        info->vsync_duration = period;
        // The interval is all --video-sync=display-* needs. How many refreshes
        // a frame waited is not reported by the swapchain, and guessing would
        // be worse than saying nothing.
        info->skipped_vsyncs = -1;
    }
    // Otherwise nothing has been measured yet, or the clock is dead; the core
    // falls back to its own estimate for that frame.
    // Announced from the VO thread, which is where vo_event() is meant to be
    // called from: the core then re-reads the refresh rate through
    // VOCTRL_GET_DISPLAY_FPS, and that is what makes a rate change take effect.
    if (changed)
        vo_event(vo, VO_EVENT_WIN_STATE);
    if (failed)
        MP_WARN(vo, "Vsync re-arm failed, display timing falls back to the "
                    "reported refresh rate.\n");
}
#else
static void vsync_stop(void)
{
}
static void vsync_ensure(struct vo *vo)
{
    // Said once: without the library there is nothing to retry.
    static bool said;
    if (!said) {
        said = true;
        MP_VERBOSE(vo, "Built without native_vsync, display timing falls back "
                       "to the reported refresh rate.\n");
    }
}
static int64_t vsync_period(void)
{
    return 0;
}
void vo_ohos_get_vsync(struct vo *vo, struct vo_vsync_info *info)
{
}
#endif

struct vo_ohos_state {
    struct mp_log *log;
    OHNativeWindow *native_window;

    // The frame being drawn, captured by vo_ohos_set_frame(), with the
    // dynamic metadata of its stream.
    struct mp_image_params source;
    const struct pl_color_map_params *color_map;
    struct ohos_vivid_tracker vivid;
    // The tone mapping from the frame to the current render target.
    struct pl_tone_map_params tone;
    // The brightest the stream has shown so far (PQ): the peaks its frames
    // carry (Dolby Vision, HDR Vivid) and libplacebo has measured, see
    // vo_ohos_set_frame() and vo_ohos_set_measured_peak().
    float observed_peak;
    // The stream's Dolby Vision RPU as last logged, see log_dovi().
    char dovi_desc[128];

    // What the NativeWindow was last told, so that only changes are sent.
    bool color_space_valid;
    OH_NativeBuffer_ColorSpace color_space;
    bool metadata_type_valid;
    OH_NativeBuffer_MetadataType metadata_type;
    bool static_metadata_valid;
    OH_NativeBuffer_StaticMetadata static_metadata;
    uint8_t dynamic_metadata[OHOS_VIVID_MAX_SIZE];
    size_t dynamic_metadata_size;
    bool hdr_brightness_valid;
    float hdr_brightness;
};

static const char *const dynamic_names[] = {
    [OHOS_DYNAMIC_HDR_NONE]  = "none",
    [OHOS_DYNAMIC_HDR_DOVI]  = "Dolby Vision",
    [OHOS_DYNAMIC_HDR_VIVID] = "HDR Vivid",
    [OHOS_DYNAMIC_HDR_PLUS]  = "HDR10+",
};

static bool is_hdr(const struct pl_color_space *color)
{
    return color->transfer == PL_COLOR_TRC_PQ ||
           color->transfer == PL_COLOR_TRC_HLG;
}

static OH_NativeBuffer_ColorSpace get_color_space(
    const struct pl_color_space *color)
{
    if (color->transfer == PL_COLOR_TRC_PQ)
        return OH_COLORSPACE_DISPLAY_BT2020_PQ;
    if (color->transfer == PL_COLOR_TRC_HLG)
        return OH_COLORSPACE_DISPLAY_BT2020_HLG;
    return OH_COLORSPACE_DISPLAY_SRGB;
}

static const char *metadata_type_name(OH_NativeBuffer_MetadataType type)
{
    switch (type) {
    case OH_VIDEO_HDR_HLG:   return "HLG";
    case OH_VIDEO_HDR_HDR10: return "HDR10";
    case OH_VIDEO_HDR_VIVID: return "HDR Vivid";
    default:                 return "none";
    }
}

// The output as the window's metadata describes it: the render target, with
// the light levels the picture actually reaches. libplacebo never raises a
// stream's light levels unless asked to expand it (--inverse-tone-mapping):
// it compresses what is brighter than the target into it and passes the rest
// untouched. So a stream no brighter than the target, by its metadata and by
// what it has shown so far, keeps its own light levels and is described
// exactly as without a target peak: a target peak (--target-peak) above it
// never makes the system show it any brighter. A brighter stream gets the
// target's, as the colourspace hint set them. (An HLG target carries the
// stream's own light levels already.)
static struct pl_color_space get_output_color(
    const struct vo_ohos_state *ctx, const struct pl_color_space *target)
{
    struct pl_color_space out = *target;
    if (ctx->color_map && ctx->color_map->inverse_tone_mapping)
        return out;

    struct pl_color_space source = ctx->source.color;
    pl_color_space_infer(&source);
    const struct pl_hdr_metadata *hdr = &source.hdr;
    float peak = MPMAX(hdr->max_cll ? hdr->max_cll : hdr->max_luma,
                       pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS,
                                      ctx->observed_peak));
    if (peak > target->hdr.max_luma)
        return out;

    out.hdr.max_luma = hdr->max_luma;
    out.hdr.max_cll = peak;
    out.hdr.max_fall = hdr->max_fall;
    return out;
}

// The render service sizes the layer's HDR brightness from MaxCLL, so it is
// never left at 0 (which grants no headroom at all): without a content light
// level the peak stands in, as libplacebo itself assumes.
static OH_NativeBuffer_StaticMetadata get_static_metadata(
    const struct pl_color_space *color)
{
    const struct pl_raw_primaries *prim = &color->hdr.prim;
    float max_cll = color->hdr.max_cll ? color->hdr.max_cll
                                       : color->hdr.max_luma;
    return (OH_NativeBuffer_StaticMetadata){
        .smpte2086 = {
            .displayPrimaryRed = {prim->red.x, prim->red.y},
            .displayPrimaryGreen = {prim->green.x, prim->green.y},
            .displayPrimaryBlue = {prim->blue.x, prim->blue.y},
            .whitePoint = {prim->white.x, prim->white.y},
            .maxLuminance = color->hdr.max_luma,
            .minLuminance = color->hdr.min_luma,
        },
        .cta861 = {
            .maxContentLightLevel = max_cll,
            .maxFrameAverageLightLevel = color->hdr.max_fall <= max_cll
                                             ? color->hdr.max_fall : 0,
        },
    };
}

// HarmonyOS only ramps the panel to its HDR brightness for the HDR types, and
// HDR Vivid is its only format with dynamic metadata: Dolby Vision and HDR10+
// travel in it too, their metadata converted.
static OH_NativeBuffer_MetadataType get_metadata_type(
    struct vo *vo, const struct pl_color_space *color)
{
    if (!is_hdr(color))
        return OH_VIDEO_NONE;
    if (vo->ohos->vivid.dynamic != OHOS_DYNAMIC_HDR_NONE &&
        vo->opts->ohos_hdr_mode == OHOS_HDR_MODE_AUTO)
        return OH_VIDEO_HDR_VIVID;
    return color->transfer == PL_COLOR_TRC_HLG ? OH_VIDEO_HDR_HLG
                                               : OH_VIDEO_HDR_HDR10;
}

// HDR Vivid metadata describing the picture as it leaves the renderer. A
// stream that passes through untouched keeps its own (curve parameters
// included); otherwise it is described by its statistics, mapped through the
// tone curve when libplacebo compresses it into the target.
//
// A surface keeps the last dynamic metadata it was given (it cannot be
// cleared), so an HDR10 picture gets one matching its static metadata, in
// place of whatever an earlier HDR Vivid picture left behind.
static size_t get_dynamic_metadata(struct vo_ohos_state *ctx,
                                   OH_NativeBuffer_MetadataType type,
                                   const struct pl_color_space *target,
                                   uint8_t *buf, size_t size)
{
    const struct ohos_vivid_tracker *vivid = &ctx->vivid;
    struct ohos_vivid_stats stats;
    if (type == OH_VIDEO_HDR_VIVID) {
        if (vivid->native_size && pl_tone_map_params_noop(&ctx->tone)) {
            memcpy(buf, vivid->native, vivid->native_size);
            return vivid->native_size;
        }
        stats = vivid->stats;
        ohos_vivid_tone_map(&stats, &ctx->tone);
    } else {
        ohos_vivid_stats_from_static(&stats, &target->hdr);
    }

    AVDynamicHDRVivid md;
    ohos_vivid_from_stats(&md, &stats);
    return ohos_vivid_write(&md, buf, size);
}

static void log_dynamic_metadata(struct vo_ohos_state *ctx,
                                 const uint8_t *md, size_t size)
{
    const struct ohos_vivid_tracker *vivid = &ctx->vivid;
    // The four 12 bit statistics following the 8 bit system_start_code, which
    // any payload (8 bytes at least) holds.
    int min = md[1] << 4 | md[2] >> 4;
    int avg = (md[2] & 0xf) << 8 | md[3];
    int var = md[4] << 4 | md[5] >> 4;
    int max = (md[5] & 0xf) << 8 | md[6];
    // When libplacebo compresses the picture, the curve and the average and
    // peak it tone maps by as well: which curve (Dolby's for Dolby Vision, see
    // video/dovi_tone_map.c) and which luminance (Dolby Vision level 1 with
    // level 3, say) map the picture.
    char tone[80] = "";
    if (!pl_tone_map_params_noop(&ctx->tone)) {
        snprintf(tone, sizeof(tone), ", tone mapped (%s) from avg %ld max %ld",
                 ctx->tone.function->name,
                 lrintf(ctx->tone.input_avg * 4095),
                 lrintf(ctx->tone.input_max * 4095));
    }
    MP_DBG(ctx, "HDR Vivid metadata (%s%s): maxRGB min %d avg %d var %d max %d "
           "of 4095, %zu bytes%s\n", dynamic_names[vivid->dynamic],
           size == vivid->native_size && !memcmp(md, vivid->native, size)
               ? ", native" : "",
           min, avg, var, max, size, tone);
}

static bool set_window_metadata(struct vo_ohos_state *ctx,
                                OH_NativeBuffer_MetadataKey key,
                                const void *value, size_t size,
                                const char *name)
{
    int ret = OH_NativeWindow_SetMetadataValue(ctx->native_window, key, size,
                                               (uint8_t *)value);
    if (ret)
        MP_WARN(ctx, "Failed to set NativeWindow %s: %d\n", name, ret);
    return !ret;
}

static void send_static_metadata(struct vo_ohos_state *ctx,
                                 const struct pl_color_space *color)
{
    if (!is_hdr(color)) {
        ctx->static_metadata_valid = false;
        return;
    }

    OH_NativeBuffer_StaticMetadata md = get_static_metadata(color);
    if (ctx->static_metadata_valid &&
        !memcmp(&md, &ctx->static_metadata, sizeof(md)))
        return;

    ctx->static_metadata = md;
    ctx->static_metadata_valid = set_window_metadata(ctx,
        OH_HDR_STATIC_METADATA, &md, sizeof(md), "HDR static metadata");
    const OH_NativeBuffer_Smpte2086 *m = &md.smpte2086;
    MP_VERBOSE(ctx, "NativeWindow HDR static metadata: mastering "
               "%.4f-%.0f nits, MaxCLL %.0f, MaxFALL %.0f, primaries "
               "R %.4f,%.4f G %.4f,%.4f B %.4f,%.4f W %.4f,%.4f\n",
               m->minLuminance, m->maxLuminance,
               md.cta861.maxContentLightLevel,
               md.cta861.maxFrameAverageLightLevel,
               m->displayPrimaryRed.x, m->displayPrimaryRed.y,
               m->displayPrimaryGreen.x, m->displayPrimaryGreen.y,
               m->displayPrimaryBlue.x, m->displayPrimaryBlue.y,
               m->whitePoint.x, m->whitePoint.y);
}

static void send_dynamic_metadata(struct vo_ohos_state *ctx,
                                  OH_NativeBuffer_MetadataType type,
                                  const struct pl_color_space *color)
{
    // HLG and SDR carry none.
    if (type != OH_VIDEO_HDR_VIVID && type != OH_VIDEO_HDR_HDR10)
        return;

    uint8_t md[OHOS_VIVID_MAX_SIZE];
    size_t size = get_dynamic_metadata(ctx, type, color, md, sizeof(md));
    if (!size || (size == ctx->dynamic_metadata_size &&
                  !memcmp(md, ctx->dynamic_metadata, size)))
        return;
    if (!set_window_metadata(ctx, OH_HDR_DYNAMIC_METADATA, md, size,
                             "HDR dynamic metadata"))
        return;

    memcpy(ctx->dynamic_metadata, md, size);
    ctx->dynamic_metadata_size = size;
    log_dynamic_metadata(ctx, md, size);
}

static void update_window(struct vo *vo, const struct pl_color_space *color)
{
    struct vo_ohos_state *ctx = vo->ohos;
    bool hdr = is_hdr(color);

    OH_NativeBuffer_ColorSpace color_space = get_color_space(color);
    if (!ctx->color_space_valid || ctx->color_space != color_space) {
        int ret = OH_NativeWindow_SetColorSpace(ctx->native_window, color_space);
        ctx->color_space = color_space;
        ctx->color_space_valid = !ret;
        if (ret) {
            MP_WARN(ctx, "Failed to set NativeWindow color space: %d\n", ret);
        } else {
            MP_VERBOSE(ctx, "NativeWindow output switched to %s\n",
                       !hdr ? "sRGB" : color->transfer == PL_COLOR_TRC_HLG
                                           ? "BT.2020 HLG" : "BT.2020 PQ");
        }
    }

    OH_NativeBuffer_MetadataType type = get_metadata_type(vo, color);
    if (!ctx->metadata_type_valid || ctx->metadata_type != type) {
        ctx->metadata_type = type;
        ctx->metadata_type_valid = set_window_metadata(ctx,
            OH_HDR_METADATA_TYPE, &type, sizeof(type), "HDR metadata type");
        // The dynamic metadata is tied to the type; send it afresh.
        ctx->dynamic_metadata_size = 0;
        MP_VERBOSE(ctx, "NativeWindow HDR type %s (dynamic metadata: %s)\n",
                   metadata_type_name(type), dynamic_names[ctx->vivid.dynamic]);
    }

    send_static_metadata(ctx, color);
    send_dynamic_metadata(ctx, type, color);

    float hdr_brightness = hdr ? 1.0f : 0.0f;
    if (!ctx->hdr_brightness_valid || ctx->hdr_brightness != hdr_brightness) {
        int ret = OH_NativeWindow_NativeWindowHandleOpt(
            ctx->native_window, SET_HDR_WHITE_POINT_BRIGHTNESS, hdr_brightness);
        ctx->hdr_brightness = hdr_brightness;
        ctx->hdr_brightness_valid = !ret;
        if (ret)
            MP_WARN(ctx, "Failed to set NativeWindow HDR brightness: %d\n", ret);
    }
}

bool vo_ohos_init(struct vo *vo)
{
    vo->ohos = talloc_zero(vo, struct vo_ohos_state);
    struct vo_ohos_state *ctx = vo->ohos;

    *ctx = (struct vo_ohos_state){
        .log = mp_log_new(ctx, vo->log, "ohos"),
    };

    if (vo->opts->WinID == 0 || vo->opts->WinID == -1) {
        MP_FATAL(ctx, "Missing surface pointer\n");
        goto fail;
    }

    uint64_t surface = 0;
    memcpy(&surface, &vo->opts->WinID, sizeof(vo->opts->WinID));
    OH_NativeWindow_CreateNativeWindowFromSurfaceId(surface, &ctx->native_window);
    if (!ctx->native_window) {
        MP_FATAL(ctx, "Failed to create OHNativeWindow\n");
        goto fail;
    }

    return true;
fail:
    talloc_free(ctx);
    vo->ohos = NULL;
    return false;
}

void vo_ohos_uninit(struct vo *vo)
{
    struct vo_ohos_state *ctx = vo->ohos;
    if (!ctx)
        return;

    vsync_stop();

    if (ctx->native_window)
        OH_NativeWindow_DestroyNativeWindow(ctx->native_window);

    talloc_free(ctx);
    vo->ohos = NULL;
}

OHNativeWindow *vo_ohos_native_window(struct vo *vo)
{
    struct vo_ohos_state *ctx = vo->ohos;
    return ctx->native_window;
}

/*
 * Display refresh rate, for VOCTRL_GET_DISPLAY_FPS.
 *
 * Without this the core has no vsync interval at all: vo_get_vsync_interval()
 * returns -1, handle_display_sync_frame() bails out immediately, and every
 * --video-sync=display-* mode degrades to plain audio sync without saying so.
 * That silent degradation is why --display-fps-override used to be the only
 * way to make those modes do anything on HarmonyOS.
 *
 * Prefers the measured vsync period, so this is a fractional rate (60.0000024
 * rather than 60) once the clock has ticked; the display manager can only
 * report whole Hz and only its *default* rate.
 */
double vo_ohos_display_fps(struct vo *vo)
{
    // The vsync clock is the only source that follows the panel: the display
    // manager reports the display's *default* rate, which on an LTPO panel is
    // the maximum (120) even while the panel is running at 60, and using that
    // makes every frame schedule land on the wrong grid.
    vsync_ensure(vo);
    int64_t period = vsync_period();
    if (period > 0)
        return 1e9 / period;

#if HAVE_NATIVE_DISPLAY_MANAGER
    uint32_t rate = 0;
    NativeDisplayManager_ErrorCode err =
        OH_NativeDisplayManager_GetDefaultDisplayRefreshRate(&rate);
    if (err == DISPLAY_MANAGER_OK && rate > 0)
        return (double)rate;
    MP_VERBOSE(vo, "Display refresh rate unavailable (err %d), "
                   "display-synced modes stay disabled.\n", (int)err);
#else
    MP_VERBOSE(vo, "Built without native_display_manager, display-synced "
                   "modes stay disabled.\n");
#endif
    return 0.0;
}

// Reads the geometry the producer buffer queue currently carries. HarmonyOS
// keeps it on the Surface, so it is also what the consumer side set: Flutter's
// SetTextureBufferSize and a native XComponent both end up here.
static bool get_buffer_geometry(struct vo_ohos_state *ctx, int *out_w, int *out_h)
{
    if (!ctx->native_window)
        return false;

    // GET_BUFFER_GEOMETRY writes height first, width second.
    int w = 0, h = 0;
    int ret = OH_NativeWindow_NativeWindowHandleOpt(ctx->native_window,
                                                    GET_BUFFER_GEOMETRY, &h, &w);
    if (ret || w <= 0 || h <= 0)
        return false;

    *out_w = w;
    *out_h = h;
    return true;
}

static void set_buffer_geometry(struct vo_ohos_state *ctx, int w, int h)
{
    if (!ctx->native_window)
        return;

    // SET_BUFFER_GEOMETRY takes width first, height second -- the opposite of
    // the GET above.
    int ret = OH_NativeWindow_NativeWindowHandleOpt(ctx->native_window,
                                                    SET_BUFFER_GEOMETRY, w, h);
    if (ret)
        MP_WARN(ctx, "Failed to set NativeWindow geometry %dx%d: %d\n", w, h, ret);
}

bool vo_ohos_ensure_surface_size(struct vo *vo, int *out_w, int *out_h)
{
    struct vo_ohos_state *ctx = vo->ohos;
    if (!ctx)
        return false;

    int qw, qh;
    bool queue_sized = get_buffer_geometry(ctx, &qw, &qh);

    int w = vo->opts->ohos_surface_size.w,
        h = vo->opts->ohos_surface_size.h;
    if (w > 0 && h > 0) {
        // --ohos-surface-size names the size to render at. Push it into the
        // queue only when the queue does not already carry that geometry: the
        // embedder usually sizes the surface itself before it tells mpv, and
        // repeating the SET makes the driver re-negotiate the producer buffer
        // pool on every video change.
        if (!queue_sized || qw != w || qh != h)
            set_buffer_geometry(ctx, w, h);
    } else if (queue_sized) {
        w = qw;
        h = qh;
    }

    if (w <= 0 || h <= 0) {
        MP_ERR(ctx, "Failed to get height and width.\n");
        return false;
    }
    *out_w = w;
    *out_h = h;
    return true;
}

struct pl_color_space vo_ohos_preferred_csp(struct vo *vo)
{
    const struct pl_color_space color = vo_get_current_params(vo).color;

    if (color.transfer == PL_COLOR_TRC_PQ)
        return pl_color_space_hdr10;
    if (color.transfer == PL_COLOR_TRC_HLG)
        return pl_color_space_bt2020_hlg;
    return pl_color_space_srgb;
}

bool vo_ohos_set_color(struct vo *vo, struct mp_image_params *params)
{
    struct vo_ohos_state *ctx = vo->ohos;
    struct pl_color_space color = params ? params->color
                                         : pl_color_space_srgb;

    // --ohos-hdr-mode=no keeps the surface in SDR, which makes libplacebo tone
    // map the stream down instead of handing PQ/HLG to the compositor.
    if (vo->opts->ohos_hdr_mode != OHOS_HDR_MODE_OFF && is_hdr(&color)) {
        color.primaries = PL_COLOR_PRIM_BT_2020;
        // HLG is scene referred and the system adapts it to the panel, so no
        // display peak (--target-peak) is baked into it here.
        if (color.transfer == PL_COLOR_TRC_HLG)
            color.hdr = ctx->source.color.hdr;
        pl_color_space_infer(&color);

        // The target's light levels are left as the colorspace hint set them,
        // the target peak (--target-peak) included: libplacebo compresses
        // only what is brighter, so lowering them to a stream's metadata
        // would compress a stream brighter than its metadata says.
        ohos_vivid_tone_map_params(&ctx->tone, ctx->color_map,
                                   &ctx->source.color, &color);
    } else {
        color = pl_color_space_srgb;
    }

    // This becomes the render target; the window metadata describes the
    // picture rendered into it, whether or not libplacebo tone maps.
    if (params)
        params->color = color;
    struct pl_color_space output = get_output_color(ctx, &color);
    update_window(vo, &output);
    return true;
}

// Which Dolby Vision metadata levels the stream carries, since what reaches
// HDR Vivid depends on it, and its raw level 3 offsets, which move the
// statistics HDR Vivid gets. Logged once, then on every change.
static void log_dovi(struct vo_ohos_state *ctx, const struct mp_image *mpi)
{
    char desc[sizeof(ctx->dovi_desc)];
    ohos_dovi_describe(mpi, desc, sizeof(desc));
    if (!desc[0] || !strcmp(desc, ctx->dovi_desc))
        return;
    MP_VERBOSE(ctx, "Dolby Vision RPU levels: %s\n", desc);
    memcpy(ctx->dovi_desc, desc, sizeof(desc));
}

void vo_ohos_set_frame(struct vo *vo, const struct vo_frame *frame,
                       const struct pl_color_map_params *color_map)
{
    struct vo_ohos_state *ctx = vo->ohos;
    struct mp_image *mpi = frame->current;
    if (!ctx || !mpi)
        return;

    // A new format or size is a new stream as much as a seek is.
    if (!mp_image_params_static_equal(&ctx->source, &mpi->params)) {
        ohos_vivid_tracker_reset(&ctx->vivid);
        ctx->observed_peak = 0;
        ctx->dovi_desc[0] = '\0';
    }
    ctx->source = mpi->params;
    ctx->color_map = color_map;
    // Dolby Vision and HDR Vivid carry each frame's own peak, which libplacebo
    // maps them by instead of measuring them.
    const struct pl_hdr_metadata *hdr = &mpi->params.color.hdr;
    if (pl_hdr_metadata_contains(hdr, PL_HDR_METADATA_CIE_Y))
        ctx->observed_peak = MPMAX(ctx->observed_peak, hdr->max_pq_y);
    ohos_vivid_tracker_update(&ctx->vivid, mpi, frame->frame_id);
    log_dovi(ctx, mpi);
}

// libplacebo measures afresh after a seek or for a new file as well
// (pl_renderer_flush_cache()).
void vo_ohos_reset(struct vo *vo)
{
    struct vo_ohos_state *ctx = vo->ohos;
    if (!ctx)
        return;
    ohos_vivid_tracker_reset(&ctx->vivid);
    ctx->observed_peak = 0;
}

void vo_ohos_set_measured_peak(struct vo *vo, float max_pq_y)
{
    struct vo_ohos_state *ctx = vo->ohos;
    if (ctx)
        ctx->observed_peak = MPMAX(ctx->observed_peak, max_pq_y);
}

void vo_ohos_invalidate_color(struct vo *vo)
{
    struct vo_ohos_state *ctx = vo->ohos;

    ctx->color_space_valid = false;
    ctx->metadata_type_valid = false;
    ctx->static_metadata_valid = false;
    ctx->dynamic_metadata_size = 0;
    ctx->hdr_brightness_valid = false;
}
