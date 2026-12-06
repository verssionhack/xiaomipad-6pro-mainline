// SPDX-License-Identifier: MIT
// LD_PRELOAD debounce & jerk-rejection shim for iio-sensor-proxy (Qualcomm SSC).
//
// Why this exists:
//   On Xiaomi Pad 6 Pro (liuqin), libssc streams raw accelerometer packets from
//   SLPI over QRTR at ~50 Hz. Upstream iio-sensor-proxy's drv-ssc-accel passes
//   every 20 ms sample directly to orientation_calc() and immediately emits
//   D-Bus PropertiesChanged(AccelerometerOrientation) with zero time debounce.
//   Mutter's MetaOrientationManager has no debounce either, so a fast physical
//   flip fires a burst of back-to-back synchronous monitor reconfigurations
//   that stall/freeze GNOME Shell and Wayland clients.
//
//   Because /usr/libexec/iio-sensor-proxy is pinned in the root contract, this
//   shim is loaded via a systemd drop-in on iio-sensor-proxy.service and
//   intercepts only the "measurement" signal connected to SSCSensorAccelerometer:
//     1. Passes the very first sample through immediately (0 ms boot/wake latency).
//     2. Rejects fast-swing linear/centrifugal acceleration spikes (|a| outside
//        [6.0, 14.5] m/s^2) and resets the settle timer.
//     3. Smooths gravity with a low-pass EMA filter (alpha=0.25 at 50 Hz) and
//        evaluates at 10 Hz (every 100 ms), reducing CPU/wakeups.
//     4. Requires a candidate orientation change to remain steady for >= 350 ms
//        AND enforces >= 800 ms cooldown between emitted orientation switches.

#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef unsigned long gulong;
typedef unsigned long GType;
typedef void (*GCallback)(void);
typedef void (*GClosureNotify)(void *data, void *closure);
typedef int GConnectFlags;

typedef struct {
    GType g_type;
} GTypeClass;

typedef struct {
    GTypeClass *g_class;
} GTypeInstance;

typedef void (*accel_cb_t)(void *sensor, float x, float y, float z, void *user_data);
typedef gulong (*g_signal_connect_data_fn)(
    void *instance,
    const char *detailed_signal,
    GCallback c_handler,
    void *data,
    GClosureNotify destroy_data,
    GConnectFlags connect_flags);
typedef const char *(*g_type_name_fn)(GType type);

#define EVAL_INTERVAL_NS     100000000LL   /* 100 ms (10 Hz) */
#define SETTLE_DURATION_NS   350000000LL   /* 350 ms steady hold before rotating */
#define ROTATE_COOLDOWN_NS   800000000LL   /* 800 ms minimum gap between rotations */
#define MIN_GRAVITY_MAG      6.0f          /* m/s^2 */
#define MAX_GRAVITY_MAG      14.5f         /* m/s^2 */
#define EMA_ALPHA            0.25f

struct accel_debounce_ctx {
    accel_cb_t orig_cb;
    void *orig_data;
    GClosureNotify orig_destroy;
    int initialized;
    float ema_x;
    float ema_y;
    float ema_z;
    int committed_orient;
    int pending_orient;
    int64_t last_eval_ns;
    int64_t pending_since_ns;
    int64_t last_commit_ns;
};

static int64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* Matches iio-sensor-proxy orientation.c (35 deg threshold). */
static int classify_orient(int prev, float x, float y, float z)
{
    double x_ang = atan2((double)x, sqrt((double)y * y + (double)z * z)) * (180.0 / M_PI);
    double y_ang = atan2((double)y, sqrt((double)x * x + (double)z * z)) * (180.0 / M_PI);
    int xi = (int)llround(x_ang);
    int yi = (int)llround(y_ang);
    int ax = xi < 0 ? -xi : xi;
    int ay = yi < 0 ? -yi : yi;

    if (ax > 35 && ay <= 35)
        return xi <= 0 ? 4 : 3;
    if (ay > 35 && ax <= 35)
        return yi > 0 ? 2 : 1;
    return prev;
}

static void accel_measurement_wrapper(void *sensor, float x, float y, float z, void *ctx_ptr)
{
    struct accel_debounce_ctx *ctx = (struct accel_debounce_ctx *)ctx_ptr;
    if (!ctx || !ctx->orig_cb)
        return;

    int64_t now = monotonic_ns();

    if (!ctx->initialized) {
        int orient = classify_orient(0, x, y, z);
        ctx->ema_x = x;
        ctx->ema_y = y;
        ctx->ema_z = z;
        ctx->committed_orient = orient;
        ctx->pending_orient = orient;
        ctx->last_eval_ns = now;
        ctx->pending_since_ns = now;
        ctx->last_commit_ns = (orient != 0) ? now : 0;
        ctx->initialized = 1;
        ctx->orig_cb(sensor, x, y, z, ctx->orig_data);
        return;
    }

    float mag = sqrtf(x * x + y * y + z * z);
    if (mag < MIN_GRAVITY_MAG || mag > MAX_GRAVITY_MAG) {
        /* Reject fast swing / shake spikes; require fresh steady hold afterwards. */
        ctx->pending_orient = ctx->committed_orient;
        ctx->pending_since_ns = now;
        return;
    }

    ctx->ema_x = (1.0f - EMA_ALPHA) * ctx->ema_x + EMA_ALPHA * x;
    ctx->ema_y = (1.0f - EMA_ALPHA) * ctx->ema_y + EMA_ALPHA * y;
    ctx->ema_z = (1.0f - EMA_ALPHA) * ctx->ema_z + EMA_ALPHA * z;

    if (now - ctx->last_eval_ns < EVAL_INTERVAL_NS)
        return;
    ctx->last_eval_ns = now;

    int orient = classify_orient(ctx->committed_orient, ctx->ema_x, ctx->ema_y, ctx->ema_z);
    if (orient == ctx->committed_orient) {
        ctx->pending_orient = orient;
        ctx->pending_since_ns = now;
        ctx->orig_cb(sensor, ctx->ema_x, ctx->ema_y, ctx->ema_z, ctx->orig_data);
        return;
    }

    if (orient != ctx->pending_orient) {
        ctx->pending_orient = orient;
        ctx->pending_since_ns = now;
        return;
    }

    if ((now - ctx->pending_since_ns) >= SETTLE_DURATION_NS &&
        (now - ctx->last_commit_ns) >= ROTATE_COOLDOWN_NS) {
        ctx->committed_orient = orient;
        ctx->last_commit_ns = now;
        ctx->orig_cb(sensor, ctx->ema_x, ctx->ema_y, ctx->ema_z, ctx->orig_data);
    }
}

static void accel_ctx_destroy(void *data, void *closure)
{
    struct accel_debounce_ctx *ctx = (struct accel_debounce_ctx *)data;
    if (!ctx)
        return;
    if (ctx->orig_destroy)
        ctx->orig_destroy(ctx->orig_data, closure);
    free(ctx);
}

gulong g_signal_connect_data(
    void *instance,
    const char *detailed_signal,
    GCallback c_handler,
    void *data,
    GClosureNotify destroy_data,
    GConnectFlags connect_flags)
{
    static g_signal_connect_data_fn real_connect = NULL;
    static g_type_name_fn real_type_name = NULL;

    if (!real_connect)
        real_connect = (g_signal_connect_data_fn)dlsym(RTLD_NEXT, "g_signal_connect_data");
    if (!real_type_name)
        real_type_name = (g_type_name_fn)dlsym(RTLD_NEXT, "g_type_name");
    if (!real_connect)
        return 0;

    if (instance && detailed_signal && c_handler && connect_flags == 0 &&
        strcmp(detailed_signal, "measurement") == 0 && real_type_name) {
        GTypeInstance *ginst = (GTypeInstance *)instance;
        if (ginst->g_class) {
            const char *tname = real_type_name(ginst->g_class->g_type);
            if (tname && strcmp(tname, "SSCSensorAccelerometer") == 0) {
                struct accel_debounce_ctx *ctx = calloc(1, sizeof(*ctx));
                if (ctx) {
                    ctx->orig_cb = (accel_cb_t)c_handler;
                    ctx->orig_data = data;
                    ctx->orig_destroy = destroy_data;
                    fprintf(stderr, "liuqin-accel-debounce: hooked SSCSensorAccelerometer measurement (settle=350ms, cooldown=800ms)\n");
                    return real_connect(
                        instance,
                        detailed_signal,
                        (GCallback)accel_measurement_wrapper,
                        ctx,
                        accel_ctx_destroy,
                        connect_flags);
                }
            }
        }
    }

    return real_connect(instance, detailed_signal, c_handler, data, destroy_data, connect_flags);
}
