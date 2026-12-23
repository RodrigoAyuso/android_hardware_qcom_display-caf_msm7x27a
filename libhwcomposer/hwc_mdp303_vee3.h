/* vee3 MDP303 V2.1: conservative experimental compositor. SPDX-License-Identifier: Apache-2.0 */
#ifndef VEE3_MDP303_H
#define VEE3_MDP303_H
#ifdef USE_MDP3
#include <cutils/properties.h>
#include <hardware/gralloc.h>
#include <linux/msm_mdp.h>
#include <sync/sync.h>
#include <utils/Timers.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Only used under mDrawLock, in prepare/set/dump.
namespace vee3mdp {
enum { MAX_LAYERS = 3, W = 240, H = 320 };
enum Reject { ACCEPT, COUNT, FLAGS, FORMAT, MEMORY, GEOMETRY, COVERAGE,
              COST, OTHER_DISPLAY, BLENDING, REJECT_COUNT };
static const char* const rejectNames[REJECT_COUNT] = {
    "accept", "count", "flags", "format", "memory", "geometry",
    "coverage", "cost", "other_display", "blending"
};

static int mode() {
    char value[PROPERTY_VALUE_MAX];
    property_get("debug.hwc.mdp303", value, "0");
    return (value[0] >= '1' && value[0] <= '4' && !value[1])
        ? value[0] - '0' : 0;
}

static bool sameRect(const hwc_rect_t& a, const hwc_rect_t& b) {
    return a.left == b.left && a.top == b.top &&
        a.right == b.right && a.bottom == b.bottom;
}
static bool validRect(const hwc_rect_t& r, int w, int h) {
    return r.left >= 0 && r.top >= 0 && r.right <= w &&
        r.bottom <= h && r.right > r.left && r.bottom > r.top;
}
// The kernel's PPP RGBX and RGBA unpack patterns match. RGBX does not
// enable per-pixel alpha blending; only use it for HWC_BLENDING_NONE.
static int format(int f, bool blend) {
    switch (f) {
        case HAL_PIXEL_FORMAT_RGB_565: return MDP_RGB_565;
        case HAL_PIXEL_FORMAT_RGBX_8888: return MDP_RGBX_8888;
        case HAL_PIXEL_FORMAT_RGBA_8888:
            return blend ? MDP_RGBA_8888 : MDP_RGBX_8888;
        default: return -1;
    }
}
static int bpp(int f) {
    return f == HAL_PIXEL_FORMAT_RGB_565 ? 2 : 4;
}
static const private_handle_t* handle(buffer_handle_t h) {
    if (!h || private_handle_t::validate(h) != 0) return NULL;
    return static_cast<const private_handle_t*>(h);
}
static bool safeSource(const private_handle_t* h) {
    if (!h) return false;
    const int bad = private_handle_t::PRIV_FLAGS_FRAMEBUFFER |
        private_handle_t::PRIV_FLAGS_NONCONTIGUOUS_MEM |
        private_handle_t::PRIV_FLAGS_SECURE_BUFFER |
        private_handle_t::PRIV_FLAGS_PROTECTED_BUFFER |
        private_handle_t::PRIV_FLAGS_SECURE_DISPLAY |
        private_handle_t::PRIV_FLAGS_EXTERNAL_ONLY |
        private_handle_t::PRIV_FLAGS_VIDEO_ENCODER |
        private_handle_t::PRIV_FLAGS_CAMERA_WRITE |
        private_handle_t::PRIV_FLAGS_CAMERA_READ;
    return !(h->flags & bad) &&
        (h->flags & private_handle_t::PRIV_FLAGS_USES_ION) &&
        h->fd >= 0 && h->offset == 0 && h->size > 0 &&
        h->width > 0 && h->height > 0 &&
        h->width <= 2048 && h->height <= 2048 &&
        h->bufferType == BUFFER_TYPE_UI &&
        uint64_t(h->width) * h->height * bpp(h->format) <= uint64_t(h->size);
}

// The PPP turns the picture while it copies it, so a landscape game needs no
// GLES pass. Only for one layer: blending over a turned base is not validated.
static bool quarterTurn(uint32_t transform) {
    return transform == HWC_TRANSFORM_ROT_90 || transform == HWC_TRANSFORM_ROT_270;
}
static int rotationFlags(uint32_t transform) {
    switch (transform) {
        case HWC_TRANSFORM_ROT_90: return MDP_ROT_90;
        case HWC_TRANSFORM_ROT_270: return MDP_ROT_270;
        default: return MDP_ROT_NOP;
    }
}

// Validate the complete frame. Never mix GLES and PPP in one target.
static Reject eligible(hwc_context_t* c, const hwc_display_contents_1_t* l,
                       int expectedType, bool* needsAlpha) {
    *needsAlpha = false;
    if (!l || l->numHwLayers < 2 || l->numHwLayers > MAX_LAYERS + 1)
        return COUNT;
    if (c->mMDP.version != 303 || c->mMDP.hasOverlay ||
        c->dpyAttr[0].xres != W || c->dpyAttr[0].yres != H ||
        !c->mFbDev || c->dpyAttr[0].fd < 0 ||
        c->dpyAttr[HWC_DISPLAY_EXTERNAL].connected ||
        c->dpyAttr[HWC_DISPLAY_VIRTUAL].connected ||
        c->mVirtualonExtActive)
        return OTHER_DISPLAY;
    if (c->isPaddingRound || c->listStats[0].isDisplayAnimating ||
        c->listStats[0].secureUI) return FLAGS;
    const size_t n = l->numHwLayers - 1;
    if (l->hwLayers[n].compositionType != HWC_FRAMEBUFFER_TARGET) return FLAGS;
    const hwc_rect_t screen = {0, 0, W, H};
    unsigned area = 0;
    for (size_t i = 0; i < n; ++i) {
        const hwc_layer_1_t& a = l->hwLayers[i];
        const bool turned = quarterTurn(a.transform);
        if (a.compositionType != expectedType || a.flags ||
            (a.transform && !(turned && n == 1)) ||
            a.planeAlpha != 255) return FLAGS;
        const private_handle_t* h = handle(a.handle);
        if (!h) return MEMORY;
        const bool blend = a.blending == HWC_BLENDING_PREMULT;
        if (format(h->format, blend) < 0) return FORMAT;
        if (a.blending != HWC_BLENDING_NONE &&
                (!blend || i == 0 || h->format != HAL_PIXEL_FORMAT_RGBA_8888))
            return BLENDING;
        if (!safeSource(h)) return MEMORY;
        *needsAlpha |= blend;
        const hwc_frect_t& s = a.sourceCropf;
        if (!(s.left >= 0 && s.top >= 0 && s.right <= h->width &&
              s.bottom <= h->height && s.right > s.left && s.bottom > s.top))
            return GEOMETRY;
        // Bounds check precedes conversion, also rejects NaN/infinity.
        const hwc_rect_t src = {int(s.left), int(s.top), int(s.right), int(s.bottom)};
        if (src.left != s.left || src.top != s.top || src.right != s.right ||
            src.bottom != s.bottom) return GEOMETRY;
        const hwc_rect_t& d = a.displayFrame;
        if (!validRect(d, W, H) || !validRect(src, h->width, h->height) ||
            src.right - src.left != (turned ? d.bottom - d.top : d.right - d.left) ||
            src.bottom - src.top != (turned ? d.right - d.left : d.bottom - d.top))
            return GEOMETRY;
        if (i == 0 && !sameRect(d, screen)) return COVERAGE;
        // No complex clipping, holes or rounded regions.
        if (a.visibleRegionScreen.numRects != 1 || !a.visibleRegionScreen.rects ||
            !sameRect(a.visibleRegionScreen.rects[0], d)) return COVERAGE;
        area += (d.right - d.left) * (d.bottom - d.top);
    }
    return area > 5u * W * H / 2u ? COST : ACCEPT;
}

// All statistics are owned by the prepare/set/dump draw lock.
enum Phase { CHECK, WAIT, BLIT, SYNC, POST, SET_GLES, SET_PPP, PHASE_COUNT };
static const char* const phaseNames[PHASE_COUNT] = {
    "validate", "wait", "blit", "sync", "post", "set_gles", "set_ppp"
};
static unsigned elapsedUs(nsecs_t start) {
    const nsecs_t us = (systemTime() - start) / 1000;
    return us <= 0 ? 0 : (us > 0xffffffffLL ? 0xffffffffU : unsigned(us));
}
static void sample(hwc_context_t* c, Phase p, unsigned us) {
    hwc_context_t::Mdp303Timing& t = c->mdp303Stats[c->mdp303Mode].timing[p];
    ++t.count;
    t.sumUs += us;
    if (us > t.maxUs) t.maxUs = us;
    unsigned b = us <= 1000 ? 0 : us <= 2000 ? 1 : us <= 4000 ? 2 :
                 us <= 8000 ? 3 : us <= 16667 ? 4 : 5;
    ++t.bins[b];
}
static bool isTarget(const hwc_context_t* c) {
    return c->mMDP.version == 303 && c->dpyAttr[0].xres == W &&
           c->dpyAttr[0].yres == H && !c->mMDP.hasOverlay;
}
static void beginFrame(hwc_context_t* c) {
    static unsigned frame = 0;
    static int wanted = 0;
    if (frame++ % 30 == 0) wanted = mode(); // the property is polled, not free
    const int requested = isTarget(c) ? wanted : 0;
    if (requested != c->mdp303Mode) {
        c->mdp303Streak = 0;
        c->mdp303Profile = 0;
        c->mdp303CooldownUntil = 0;
        c->mdp303EwmaUs = 0;
        ++c->mdp303ModeChanges;
    }
    c->mdp303Mode = requested;
    c->mdp303Selected = false;
}
static bool cheapProfile(const hwc_display_contents_1_t* l, unsigned* profile) {
    const size_t n = l->numHwLayers - 1;
    if (n > 2 || (l->flags & HWC_GEOMETRY_CHANGED)) return false;
    // One opaque fullscreen base; optionally one small unscaled upper layer.
    // Never select two fullscreen passes in the adaptive mode.
    unsigned key = unsigned(n);
    if (n == 2) {
        const hwc_rect_t& r = l->hwLayers[1].displayFrame;
        const unsigned area = (r.right-r.left)*(r.bottom-r.top);
        if (area > unsigned(W*H/8)) return false;
        // Only for hysteresis, never used to bypass validation.
        key = key * 31 + unsigned(r.left);
        key = key * 31 + unsigned(r.top);
        key = key * 31 + unsigned(r.right);
        key = key * 31 + unsigned(r.bottom);
        key = key * 31 + unsigned(l->hwLayers[1].blending);
    }
    *profile = key;
    return true;
}
static void prepare(hwc_context_t* c, hwc_display_contents_1_t* l) {
    if (!c->mdp303Mode || c->mdp303Failed) return;
    hwc_context_t::Mdp303ModeStats& s = c->mdp303Stats[c->mdp303Mode];
    bool needsAlpha = false;
    Reject r = eligible(c, l, HWC_FRAMEBUFFER, &needsAlpha);
    ++c->mdp303Reject[r];
    ++s.decisions[r];
    if (r != ACCEPT) {
        c->mdp303Streak = 0;
        return;
    }
    if (needsAlpha) { ++c->mdp303AlphaOnly; ++s.alpha; }
    else { ++c->mdp303Opaque; ++s.opaque; }
    if (c->mdp303Mode == 1) return;
    if (c->mdp303Mode == 2 && needsAlpha) { ++s.rgbGate; return; }
    if (c->mdp303Mode == 4) {
        unsigned profile = 0;
        if (!cheapProfile(l, &profile)) {
            c->mdp303Streak = 0;
            ++s.costGate;
            return;
        }
        if (systemTime() < c->mdp303CooldownUntil) {
            c->mdp303Streak = 0;
            ++s.cooldownGate;
            return;
        }
        if (profile != c->mdp303Profile) {
            c->mdp303Profile = profile;
            c->mdp303Streak = 0;
        }
        if (c->mdp303Streak < 4) ++c->mdp303Streak;
        if (c->mdp303Streak < 4) { ++s.warmupGate; return; }
    }
    for (size_t i = 0; i + 1 < l->numHwLayers; ++i)
        l->hwLayers[i].compositionType = HWC_BLIT;
    c->mdp303Selected = true;
    ++s.selected;
}

// Called once after primary set; timing includes the HAL set path, not
// application rendering, SurfaceFlinger GLES work, or scanout completion.
static void finishSet(hwc_context_t* c, bool selected, int result, nsecs_t start) {
    const unsigned us = elapsedUs(start);
    hwc_context_t::Mdp303ModeStats& s = c->mdp303Stats[c->mdp303Mode];
    sample(c, selected ? SET_PPP : SET_GLES, us);
    if (!selected) { ++s.originalSets; if (result) ++s.originalErrors; return; }
    if (result) return;
    if (c->mdp303Mode != 4) return;
    // With a single layer (profile 1) the wait is the app's own rendering, which
    // GLES would have to wait for as well; only the copy itself is a cost.
    const bool single = c->mdp303Profile == 1;
    const uint64_t rawWork = uint64_t(single ? 0 : c->mdp303LastWaitUs) + c->mdp303LastUs;
    const unsigned work = rawWork > 1000000u ? 1000000u : unsigned(rawWork);
    c->mdp303EwmaUs = c->mdp303EwmaUs ?
        (7 * c->mdp303EwmaUs + work) / 8 : work;
    // Thresholds are experimental, not a measured GLES-vs-PPP crossover.
    if (c->mdp303LastUs > 6000 || work > 8000 ||
            c->mdp303EwmaUs > 6000 || (!single && us > 20000)) {
        c->mdp303CooldownUntil = systemTime() + 2000000000LL;
        c->mdp303Streak = 0;
        c->mdp303EwmaUs = 0;
        ++s.slowFallbacks;
    }
}

static void image(struct mdp_img& img, const private_handle_t* h,
                  unsigned w, unsigned height, unsigned fmt) {
    img.width = w;
    img.height = height;
    img.format = fmt;
    img.offset = h->offset;
    img.memory_id = h->fd;
}
static void rect(struct mdp_rect& out, const hwc_rect_t& in) {
    out.x = in.left;
    out.y = in.top;
    out.w = in.right - in.left;
    out.h = in.bottom - in.top;
}
static int fail(hwc_context_t* c, int error) {
    c->mdp303Failed = true;
    c->mdp303Invalidate = true;
    ++c->mdp303Errors;
    ++c->mdp303Stats[c->mdp303Mode].errors;
    c->mdp303LastError = error;
    ALOGE("MDP303 V2.1: disabled after error %d; next prepare uses original path", error);
    return error;
}
static int compose(hwc_context_t* c, hwc_display_contents_1_t* l) {
    const nsecs_t checkStart = systemTime();
    bool needsAlpha = false;
    if (eligible(c, l, HWC_BLIT, &needsAlpha) != ACCEPT ||
            (c->mdp303Mode == 2 && needsAlpha))
        return fail(c, -EINVAL);
    const size_t n = l->numHwLayers - 1;
    const private_handle_t* dst = handle(l->hwLayers[n].handle);
    const unsigned stride = c->mFbDev->stride;
    if (!dst || !(dst->flags & private_handle_t::PRIV_FLAGS_FRAMEBUFFER) ||
        dst->fd < 0 || dst->offset < 0 || dst->size <= 0 ||
        dst->format != HAL_PIXEL_FORMAT_RGBA_8888 ||
        c->mFbDev->format != HAL_PIXEL_FORMAT_RGBA_8888 ||
        stride < W || stride > 512 || dst->height != H ||
        (dst->width != W && unsigned(dst->width) != stride))
        return fail(c, -EINVAL);
    const unsigned frameBytes = stride * H * 4;
    if (unsigned(dst->size) < frameBytes || unsigned(dst->offset) % frameBytes ||
        unsigned(dst->offset) / frameBytes >= 3) return fail(c, -EINVAL);

    // Validate the actual fb allocation before writing. This also checks
    // stride rather than trusting the legacy DisplayAttributes::stride.
    struct fb_fix_screeninfo fix;
    if (ioctl(c->dpyAttr[0].fd, FBIOGET_FSCREENINFO, &fix) < 0)
        return fail(c, -errno);
    if (fix.line_length != stride * 4 ||
        uint64_t(dst->offset) + frameBytes > fix.smem_len)
        return fail(c, -EINVAL);

    // Shared time budget. No hardware writes until every producer is ready.
    sample(c, CHECK, elapsedUs(checkStart));
    const nsecs_t waitStart = systemTime();
    const nsecs_t deadline = waitStart + 100000000LL;
    for (size_t i = 0; i <= n; ++i) {
        const int fd = l->hwLayers[i].acquireFenceFd;
        if (fd >= 0) {
            const nsecs_t left = deadline - systemTime();
            const int timeout = left > 0 ? int((left + 999999LL) / 1000000LL) : 0;
            if (sync_wait(fd, timeout) < 0) {
                const int err = errno;
                c->mdp303LastWaitUs = elapsedUs(waitStart);
                sample(c, WAIT, c->mdp303LastWaitUs);
                return fail(c, err ? -err : -EIO);
            }
        }
    }

    c->mdp303LastWaitUs = elapsedUs(waitStart);
    sample(c, WAIT, c->mdp303LastWaitUs);

    // Reject a target reported as currently scanned out. This is a guard,
    // not proof of DMA retirement: producer/consumer fences still matter.
    struct fb_var_screeninfo var;
    if (ioctl(c->dpyAttr[0].fd, FBIOGET_VSCREENINFO, &var) < 0)
        return fail(c, -errno);
    if (var.xres != W || var.yres != H || var.bits_per_pixel != 32 ||
            var.xoffset != 0 || var.yoffset % H ||
            uint64_t(var.yoffset) + H > var.yres_virtual ||
            uint64_t(var.yoffset) * fix.line_length == uint64_t(dst->offset))
        return fail(c, -EBUSY);

    struct Batch { uint32_t count; struct mdp_blit_req req[MAX_LAYERS]; };
    Batch batch;
    memset(&batch, 0, sizeof(batch));
    batch.count = n;
    for (size_t i = 0; i < n; ++i) {
        const hwc_layer_1_t& a = l->hwLayers[i];
        const private_handle_t* h = handle(a.handle);
        const hwc_frect_t& s = a.sourceCropf;
        const hwc_rect_t src = {int(s.left), int(s.top), int(s.right), int(s.bottom)};
        struct mdp_blit_req& req = batch.req[i];
        image(req.src, h, h->width, h->height, format(h->format, a.blending == HWC_BLENDING_PREMULT));
        image(req.dst, dst, stride, H, MDP_FB_FORMAT);
        rect(req.src_rect, src);
        rect(req.dst_rect, a.displayFrame);
        req.alpha = MDP_ALPHA_NOP;
        req.transp_mask = MDP_TRANSP_NOP;
        req.flags = MDP_MEMORY_ID_TYPE_FB | rotationFlags(a.transform);
        if (a.blending == HWC_BLENDING_PREMULT) req.flags |= MDP_BLEND_FG_PREMULT;
    }
    const nsecs_t start = systemTime();
    const int result = ioctl(c->dpyAttr[0].fd, MSMFB_BLIT, &batch);
    const int savedErrno = errno;
    const unsigned us = elapsedUs(start);
    sample(c, BLIT, us);
    c->mdp303LastUs = us;
    if (us > c->mdp303MaxUs) c->mdp303MaxUs = us;
    if (result != 0) return fail(c, result < 0 ? -savedErrno : -EIO);

    // Keep the original buffer-sync + pan protocol. The synchronous PPP
    // operation no longer needs source fences; close only after completion.
    // All producer fences were successfully waited above. Their ownership
    // belongs to HWC; the remaining BUFFER_SYNC call only requests output fences.
    qhwc::closeAcquireFds(l);
    const nsecs_t syncStart = systemTime();
    const int synced = qhwc::hwc_sync(c, l, HWC_DISPLAY_PRIMARY, -1);
    sample(c, SYNC, elapsedUs(syncStart));
    if (synced < 0) return fail(c, -EIO);
    const nsecs_t postStart = systemTime();
    const int posted = c->mFbDev->post(c->mFbDev, l->hwLayers[n].handle);
    sample(c, POST, elapsedUs(postStart));
    if (posted != 0) return fail(c, posted < 0 ? posted : -EIO);
    ++c->mdp303Presented;
    ++c->mdp303Stats[c->mdp303Mode].presented;
    return 0;
}

static void dump(hwc_context_t* c, android::String8& b) {
    b.appendFormat("  MDP303 V2.1: requested=%d mode=%d failed=%d presented=%u "
                   "errors=%u last_error=%d last_blit_us=%u max_blit_us=%u "
                   "last_wait_us=%u switches=%u ewma_us=%u streak=%u\n",
                   mode(), c->mdp303Mode, int(c->mdp303Failed),
                   c->mdp303Presented, c->mdp303Errors, c->mdp303LastError,
                   c->mdp303LastUs, c->mdp303MaxUs, c->mdp303LastWaitUs,
                   c->mdp303ModeChanges, c->mdp303EwmaUs, c->mdp303Streak);
    b.appendFormat("  MDP303 candidates: opaque=%u alpha_only=%u\n",
                   c->mdp303Opaque, c->mdp303AlphaOnly);
    for (int m = 0; m <= 4; ++m) {
        const hwc_context_t::Mdp303ModeStats& s = c->mdp303Stats[m];
        b.appendFormat("  MDP303 mode=%d original=%u original_errors=%u "
                       "selected=%u presented=%u errors=%u opaque=%u alpha=%u "
                       "rgb_gate=%u cost_gate=%u cooldown=%u warmup=%u slow=%u\n",
                       m, s.originalSets, s.originalErrors, s.selected,
                       s.presented, s.errors, s.opaque, s.alpha, s.rgbGate,
                       s.costGate, s.cooldownGate, s.warmupGate, s.slowFallbacks);
        b.appendFormat("  MDP303 decisions mode=%d:", m);
        for (int i = 0; i < REJECT_COUNT; ++i)
            b.appendFormat(" %s=%u", rejectNames[i], s.decisions[i]);
        b.append("\n");
        for (int i = 0; i < PHASE_COUNT; ++i) {
            const hwc_context_t::Mdp303Timing& t = s.timing[i];
            if (!t.count) continue;
            b.appendFormat("  MDP303 timing mode=%d phase=%s n=%llu "
                           "mean_us=%llu max_us=%u bins=%u,%u,%u,%u,%u,%u\n",
                           m, phaseNames[i], (unsigned long long)t.count,
                           (unsigned long long)(t.sumUs/t.count), t.maxUs,
                           t.bins[0], t.bins[1], t.bins[2], t.bins[3],
                           t.bins[4], t.bins[5]);
        }
    }
}
} // namespace vee3mdp
#endif
#endif
