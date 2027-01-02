#define _POSIX_C_SOURCE 200809L
#include "ui/app.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <wui_tk/color.h>
#include <wui_tk/damage.h>
#include <wui_tk/font.h>
#include <wui_tk/gpu.h>
#include <wui_tk/grid.h>
#include <wui_tk/host_yasl.h>
#include <wui_tk/host_yasl_inspector.h>
#include <wui_tk/render.h>
#include <wui_tk/scene.h>
#include <yasl/yasl.h>

#include "ui/dispatch.h"
#include "ui/dnd.h"
#include "ui/modals.h"
#include "ui/panels.h"
#include "ui/recording/controls.h"
#include "ui/recovery.h"
#include "ui/workspace.h"

/* Loop watch for one descriptor of wsap_ide_poll_fds(). */
typedef struct wsap_io_watch {
    int fd;
    /* 0 after an error or a hangup. The poll timer then covers the descriptor. */
    int id;
} wsap_io_watch;

typedef struct wsap_app_ctx {
    wsap_ide ide;
    yasl_loop *loop;
    wui_tk_yasl_host host;
    wui_tk_yasl_config host_cfg;
    wui_tk_font_session *fonts;
    struct wsap_window_render *windows;
    uint64_t poll_timer;
    uint64_t poll_due_ns;
    uint64_t last_poll_ns;
    wsap_io_watch io_watches[WSAP_IDE_POLL_FD_MAX];
    size_t io_watch_count;
    const char *debug_socket;
    bool cpu_mode;
    bool quit_loop;
} wsap_app_ctx;

/* Each native window has independent render targets, damage history and
 * terminal grid slots. The host and font session are shared by all windows. */
typedef struct wsap_window_render {
    wsap_app_ctx *app;
    wui_tk_yasl_window *window;
    struct wsap_window_render *next;
    wui_tk_renderer *renderer;
    wui_tk_gpu_native_handles gpu_handles;
    uint32_t *cpu_shadow;
    size_t cpu_shadow_cap;
    wui_tk_vec2i cpu_shadow_size;
    uint32_t cpu_shadow_bg;
    bool cpu_shadow_valid;
    wui_tk_framebuffer_history cpu_history;
} wsap_window_render;

static void fill_u32_rect(uint32_t *pixels, int stride, wui_tk_rect2i r, uint32_t color)
{
    if (!pixels || r.width <= 0 || r.height <= 0) return;
    if (color == 0u) {
        for (int32_t y = 0; y < r.height; y++) {
            memset(pixels + (size_t)(r.y + y) * (size_t)stride + (size_t)r.x,
                   0, (size_t)r.width * sizeof(*pixels));
        }
        return;
    }
    for (int32_t y = 0; y < r.height; y++) {
        uint32_t *row = pixels + (size_t)(r.y + y) * (size_t)stride + (size_t)r.x;
        for (int32_t x = 0; x < r.width; x++) {
            row[x] = color;
        }
    }
}

static bool ensure_cpu_shadow(wsap_window_render *render, size_t total)
{
    if (render->cpu_shadow && total <= render->cpu_shadow_cap) return true;
    size_t half = render->cpu_shadow_cap / 2u;
    size_t cap = (render->cpu_shadow_cap <= SIZE_MAX - half)
        ? (render->cpu_shadow_cap + half) : total;
    if (cap < total) cap = total;
    if (cap > SIZE_MAX / sizeof(*render->cpu_shadow)) {
        free(render->cpu_shadow);
        render->cpu_shadow = NULL;
        render->cpu_shadow_cap = 0u;
        render->cpu_shadow_valid = false;
        return false;
    }
    free(render->cpu_shadow);
    render->cpu_shadow = malloc(cap * sizeof(*render->cpu_shadow));
    render->cpu_shadow_cap = render->cpu_shadow ? cap : 0u;
    render->cpu_shadow_valid = false;
    return render->cpu_shadow != NULL;
}

/* Copies the damaged pixels of src to dst. Both canvases have the given size. */
static void copy_damage(uint32_t *dst, const uint32_t *src, wui_tk_vec2i size,
                        const wui_tk_damage *damage)
{
    for (int32_t i = 0; i < damage->count; i++) {
        wui_tk_rect2i r = damage->rects[i];
        if (!wui_tk_rect2i_clip(&r, size)) continue;
        for (int32_t y = r.y; y < r.y + r.height; y++) {
            size_t at = (size_t)y * (size_t)size.x + (size_t)r.x;
            memcpy(dst + at, src + at, (size_t)r.width * sizeof(*dst));
        }
    }
}

/* The window host takes whole points. Widget styles use logical pixels. */
static int ui_font_points(float size_px)
{
    int points = (int)(wsap_font_from_px(size_px, WSAP_FONT_PT) + 0.5);
    return points < 7 ? 7 : points;
}

static bool app_wants_cpu(void)
{
    const char *env_cpu = getenv("WSAP_EDITOR_CPU");
    if (env_cpu && (strcmp(env_cpu, "1") == 0 ||
                    strcasecmp(env_cpu, "true") == 0 ||
                    strcasecmp(env_cpu, "on") == 0)) {
        return true;
    }
    const char *env_gpu = getenv("WSAP_RENDER_GPU");
    if (env_gpu && (strcmp(env_gpu, "0") == 0 || strcasecmp(env_gpu, "off") == 0)) {
        return true;
    }
    const char *env_rend = getenv("WSAP_RENDERER");
    if (env_rend && (strcasecmp(env_rend, "cpu") == 0 || strcasecmp(env_rend, "shm") == 0)) {
        return true;
    }
    return false;
}

static bool parse_bool_env(const char *val, bool *out)
{
    if (!val || !val[0]) return false;
    if (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0 ||
        strcasecmp(val, "on") == 0 || strcasecmp(val, "yes") == 0) {
        *out = true;
        return true;
    }
    if (strcmp(val, "0") == 0 || strcasecmp(val, "false") == 0 ||
        strcasecmp(val, "off") == 0 || strcasecmp(val, "no") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool app_resolve_vsync(bool setting_vsync, int cli_vsync)
{
    bool vsync = setting_vsync;
    const char *present = getenv("WUI_TK_PRESENT");
    if (present && present[0]) {
        if (strcasecmp(present, "sync") == 0) {
            vsync = true;
        } else if (strcasecmp(present, "immediate") == 0) {
            vsync = false;
        }
    }
    bool env_vsync = vsync;
    if (parse_bool_env(getenv("WSAP_VSYNC"), &env_vsync)) {
        vsync = env_vsync;
    }
    if (cli_vsync >= 0) {
        vsync = (cli_vsync != 0);
    }
    return vsync;
}

static void *app_acquire_device(void *ud)
{
    wsap_window_render *render = ud;
    if (!render || !render->renderer) {
        return NULL;
    }
    if (!wui_tk_renderer_native_gpu_device(render->renderer, &render->gpu_handles)) {
        return NULL;
    }
    return &render->gpu_handles;
}

/* The next app_acquire_device() call creates a new GPU context. */
static void app_release_device(void *ud)
{
    wsap_window_render *render = ud;
    wui_tk_renderer_drop_gpu(render->renderer);
}

static bool parse_u32_decimal(const char *s, char **out_end, uint32_t *out)
{
    errno = 0;
    unsigned long v = strtoul(s, out_end, 10);
    if (errno == ERANGE || *out_end == s || v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

static bool parse_file_arg(const char *arg, char **out_path, uint32_t *out_line, uint32_t *out_col)
{
    *out_path = NULL;
    *out_line = 0u;
    *out_col = 0u;
    if (!arg || !arg[0]) return false;

    const char *colon1 = strrchr(arg, ':');
    if (colon1 && colon1[1] >= '0' && colon1[1] <= '9') {
        char *end = NULL;
        uint32_t v1 = 0u;
        if (parse_u32_decimal(colon1 + 1, &end, &v1) && end && *end == '\0') {
            const char *prefix = arg;
            size_t plen = (size_t)(colon1 - arg);
            const char *colon2 = NULL;
            for (size_t i = plen; i > 0u; i--) {
                if (prefix[i - 1u] == ':') {
                    colon2 = prefix + i - 1u;
                    break;
                }
            }
            if (colon2 && colon2[1] >= '0' && colon2[1] <= '9') {
                char *end2 = NULL;
                uint32_t v0 = 0u;
                if (parse_u32_decimal(colon2 + 1, &end2, &v0) && end2 == colon1) {
                    *out_path = strndup(arg, (size_t)(colon2 - arg));
                    *out_line = v0;
                    *out_col = v1;
                    return *out_path != NULL;
                }
            }
            *out_path = strndup(arg, plen);
            *out_line = v1;
            return *out_path != NULL;
        }
    }
    *out_path = strdup(arg);
    return *out_path != NULL;
}

static void compose_frame(wui_tk_yasl_window *w, wui_tk_yasl_frame *frame, void *ud)
{
    wsap_window_render *render = ud;
    wsap_app_ctx *ctx = render->app;
    bool workspace = w == ctx->ide.window;
    yasl_surface *main_surface = wui_tk_yasl_window_surface(w);
    bool main_surf = frame->surface == main_surface;
    bool track_fps = workspace && main_surf && ctx->ide.show_fps;
    uint64_t now_ms = wui_tk_yasl_window_frame_time_ms(w);
    if (workspace) wsap_ide_tick_dock_anims(&ctx->ide, now_ms);
    struct yasl_surface_info info = { 0 };
    if (workspace && main_surf) {
        info = yasl_surface_get_info(main_surface);
        wsap_ide_sync_chrome(&ctx->ide, info.state, info.width,
                             yasl_get_backend() == YASL_BACKEND_WAYLAND);
    }
    if (workspace && ctx->ide.settings.vim_mode) {
        wsap_ide_sync_vim_statusbar(&ctx->ide);
    }
    wui_tk_yasl_ui_prepare_frame(w, now_ms);
    wui_tk_surface_prepare(wui_tk_yasl_ui_surface(w));
    if (workspace && main_surf) wsap_ide_sync_tab_bars(&ctx->ide);
    else if (main_surf) wsap_panels_sync_dock_tab_bars(&ctx->ide);
    wsap_term_grid_batch grids;
    grids.count = 0;
    uint64_t term_layout_sig = main_surf ? wsap_ide_term_layout_sig(&ctx->ide) : 0u;
    if (term_layout_sig) {
        wsap_terminal_view_collect_grids(wui_tk_yasl_ui_root(w), &grids);
    }
    if (workspace && main_surf) {
        wui_tk_rect2i areas[2];
        int count = 0;
        if (((info.state & YASL_STATE_CSD) || info.titlebar_height) &&
            !(info.state & YASL_STATE_FULLSCREEN) && !ctx->ide.modal_kind &&
            ctx->ide.titlebar) {
            for (int i = 0; i < 2; i++) {
                if (!ctx->ide.title_drag[i]) continue;
                wui_tk_rect2i gap = wui_tk_widget_bounds(ctx->ide.title_drag[i]);
                if (gap.width <= 0) continue;
                gap.y = ctx->ide.titlebar->bounds.y;
                gap.height = ctx->ide.titlebar->bounds.height;
                areas[count++] = gap;
            }
        }
        wui_tk_yasl_window_set_titlebar_areas(w, areas, count);
    }

    wui_tk_yasl_ui_frame ui = { 0 };
    if (!wui_tk_yasl_ui_build_frame(w, frame->surface, now_ms, &ui)) {
        ui.repaint = true;
    }

    wui_tk_vec2i sz = frame->target.size;
    if (ui.suspended || sz.x <= 0 || sz.y <= 0) {
        wui_tk_yasl_ui_frame_done(w, frame, now_ms);
        return;
    }
    if (main_surf && wsap_ide_term_layout_sig(&ctx->ide) != term_layout_sig) {
        wsap_terminal_view_collect_grids(wui_tk_yasl_ui_root(w), &grids);
    }

    bool use_gpu = main_surf && !ui.gpu_off && wui_tk_yasl_window_has_gpu(w) &&
                   (frame->target.drawable != NULL || frame->target.acquire != NULL);
    if (track_fps) {
        ctx->ide.fps_scene_ops = ui.scene ? ui.scene->op_count : 0u;
        ctx->ide.fps_damage_rects = ui.damage.count > 0 ? (uint32_t)ui.damage.count : 0u;
        ctx->ide.fps_viewport_w = sz.x;
        ctx->ide.fps_viewport_h = sz.y;
    }
    wui_tk_damage dmg = { 0 };
    bool presented;
    if (main_surf && render->renderer) {
        wui_tk_grid_frame gf = {
            .ui = ui.scene,
            .ui_font = ui.font,
            .ui_damage = &ui.damage,
            .base = ui.background,
            .repaint = ui.repaint,
            .cpu_only = !use_gpu,
            .grid_slots = grids.count ? grids.views : NULL,
            .grid_slot_count = grids.count,
        };
        wui_tk_framebuffer *target = &frame->target;
        /* Wayland can restore only the pixels the renderer will reuse.
         * Keep the same history when a fresh target requires a full redraw. */
        if (use_gpu || (target->pixels && yasl_get_backend() == YASL_BACKEND_WAYLAND)) {
            wui_tk_grid_result res = wui_tk_renderer_draw_grid(render->renderer, target, &gf);
            dmg = res.damage;
            presented = !use_gpu || res.presented;
            render->cpu_shadow_valid = false;
        } else {
            /* Other CPU backends can supply a fresh target on every frame.
             * Retain a canvas there to preserve incremental grid scrolling. */
            uint32_t *pixels = target->pixels;
            if (!pixels && target->acquire_pixels)
                pixels = target->acquire_pixels(target->acquire_pixels_ud, sz);
            size_t sx = (size_t)sz.x;
            size_t sy = (size_t)sz.y;
            bool size_ok = sy <= SIZE_MAX / sizeof(*pixels) / sx;
            size_t total = size_ok ? sx * sy : 0u;
            presented = pixels != NULL && size_ok;
            if (presented && ensure_cpu_shadow(render, total)) {
                gf.repaint |= !render->cpu_shadow_valid ||
                              !wui_tk_vec2i_eq(render->cpu_shadow_size, sz) ||
                              render->cpu_shadow_bg != ui.background;
                wui_tk_framebuffer fb = {
                    .pixels = render->cpu_shadow,
                    .size = sz,
                    .fresh = gf.repaint,
                    .history = &render->cpu_history,
                };
                dmg = wui_tk_renderer_draw_grid(render->renderer, &fb, &gf).damage;
                render->cpu_shadow_size = sz;
                render->cpu_shadow_bg = ui.background;
                render->cpu_shadow_valid = true;
                if (target->fresh || gf.repaint || wui_tk_damage_is_all(&dmg))
                    memcpy(pixels, render->cpu_shadow, total * sizeof(*pixels));
                else
                    copy_damage(pixels, render->cpu_shadow, sz, &dmg);
            } else {
                render->cpu_shadow_valid = false;
                if (pixels) {
                    wui_tk_framebuffer fb = { .pixels = pixels, .size = sz, .fresh = true };
                    dmg = wui_tk_renderer_draw_grid(render->renderer, &fb, &gf).damage;
                }
            }
        }
        if (track_fps && dmg.count > 0) ctx->ide.fps_damage_rects = (uint32_t)dmg.count;
    } else {
        uint32_t *pixels = frame->target.pixels;
        if (!pixels && frame->target.acquire_pixels) {
            pixels = frame->target.acquire_pixels(frame->target.acquire_pixels_ud, sz);
        }
        presented = pixels != NULL;
        if (pixels) {
            wui_tk_rect2i full = { 0, 0, sz.x, sz.y };
            fill_u32_rect(pixels, sz.x, full, ui.background);
            if (ui.scene) {
                if (render->renderer) wui_tk_renderer_sync_font_atlas(render->renderer);
                wui_tk_render_scene_cpu_clipped(
                    ui.scene, ctx->fonts, &ui.font,
                    pixels, sz.x, sz.y, sz.x, full);
            }
            wui_tk_damage_add_all(&dmg);
        }
    }
    bool submitted = wui_tk_yasl_window_present(w, frame, &dmg, presented);
    if (track_fps && submitted) {
        uint64_t gpu_ns = 0;
        if (use_gpu && render->renderer && (ctx->ide.settings.fps_overlay_flags & WSAP_FPS_METRIC_GPU_TIME)) {
            gpu_ns = wui_tk_gpu_last_gpu_duration_ns(wui_tk_renderer_gpu(render->renderer));
        }
        wsap_ide_record_frame_time(&ctx->ide, wui_tk_time_now_ns(), use_gpu, gpu_ns);
    }
    wui_tk_yasl_ui_frame_done(w, frame, now_ms);
}

static void release_window(wsap_ide *ide, wui_tk_yasl_window *window)
{
    wsap_app_ctx *ctx = ide->app_ctx;
    wsap_window_render **link = &ctx->windows;
    while (*link && (*link)->window != window) link = &(*link)->next;
    wsap_window_render *render = *link;
    if (!render) return;
    *link = render->next;
    wui_tk_framebuffer_history_release(&render->cpu_history);
    wui_tk_renderer_destroy(render->renderer);
    free(render->cpu_shadow);
    free(render);
}

static wui_tk_yasl_window *open_window(wsap_ide *ide, wui_tk_yasl_open_spec *spec)
{
    wsap_app_ctx *ctx = ide->app_ctx;
    wsap_window_render *render = calloc(1, sizeof(*render));
    if (!render) return NULL;
    render->app = ctx;
    const char *requested = getenv("WSAP_RENDERER");
    render->renderer = wui_tk_renderer_create(&(wui_tk_renderer_desc){
        .gpu.allow_software_vulkan = requested && !strcasecmp(requested, "vulkan"),
#ifdef YASL_HAS_FIFO_PACING
        /* Older Wayland hosts can block inside a FIFO present while hidden. */
        .gpu.flags = WUI_TK_GPU_FLAG_PREFER_FEWER_IMAGES,
#endif
        .fonts = ctx->fonts,
        .disable_gpu = ctx->cpu_mode,
    });
    spec->acquire_device = ctx->cpu_mode ? NULL : app_acquire_device;
    spec->release_device = ctx->cpu_mode ? NULL : app_release_device;
    spec->device_ud = render;
    spec->compose = compose_frame;
    spec->compose_ud = render;
    spec->defer_cpu_restore = render->renderer != NULL;
    render->window = wui_tk_yasl_window_open(ide->host, spec);
    if (!render->window) {
        wui_tk_renderer_destroy(render->renderer);
        free(render);
        return NULL;
    }
    if (!wui_tk_yasl_window_has_gpu(render->window))
        wui_tk_renderer_drop_gpu(render->renderer);
    render->next = ctx->windows;
    ctx->windows = render;
    return render->window;
}

static uint64_t on_poll_timer(void *ud, uint64_t id, uint64_t delay_ns);

/* Makes the poll timer run at due_ns unless it runs earlier. */
static void arm_poll(wsap_app_ctx *ctx, uint64_t due_ns)
{
    if (ctx->poll_timer && ctx->poll_due_ns <= due_ns) return;
    uint64_t now = yasl_time_ns();
    if (ctx->poll_timer && ctx->poll_due_ns <= now) return;
    /* A new request after an idle interval is due now. Do not count the
     * time before the request as a missed timer deadline. */
    if (due_ns < now) due_ns = now;
    uint64_t timer = yasl_loop_add_timer(ctx->loop, due_ns - now, on_poll_timer, ctx);
    if (!timer) return;
    if (ctx->poll_timer) yasl_loop_del_timer(ctx->loop, ctx->poll_timer);
    ctx->poll_timer = timer;
    ctx->poll_due_ns = due_ns;
}

/* Polls once per interval at most. The watch pauses until that poll reads fd,
 * because the loop reports unread input in every step. */
static void on_io_ready(void *ud, int fd, short revents)
{
    wsap_app_ctx *ctx = ud;
    for (size_t i = 0u; i < ctx->io_watch_count; i++) {
        wsap_io_watch *watch = &ctx->io_watches[i];
        if (watch->fd != fd || !watch->id) continue;
        if (revents & ~POLLIN) {
            yasl_loop_del_fd(ctx->loop, watch->id);
            watch->id = 0;
        } else {
            yasl_loop_set_fd_events(ctx->loop, watch->id, 0);
        }
    }
    arm_poll(ctx, ctx->last_poll_ns + WSAP_IDE_POLL_MS * UINT64_C(1000000));
}

/* Watches the current descriptors of the IDE. Returns false when the timer must
 * cover one of them. */
static bool sync_io_watches(wsap_app_ctx *ctx)
{
    int fds[WSAP_IDE_POLL_FD_MAX];
    size_t count = wsap_ide_poll_fds(&ctx->ide, fds);
    wsap_io_watch next[WSAP_IDE_POLL_FD_MAX];
    bool all = true;
    for (size_t i = 0u; i < count; i++) {
        next[i] = (wsap_io_watch){ .fd = fds[i] };
        bool known = false;
        for (size_t j = 0u; j < ctx->io_watch_count && !known; j++) {
            if (ctx->io_watches[j].fd != fds[i]) continue;
            known = true;
            next[i].id = ctx->io_watches[j].id;
            ctx->io_watches[j].id = 0;
            if (next[i].id) yasl_loop_set_fd_events(ctx->loop, next[i].id, POLLIN);
        }
        if (!known) {
            int id = yasl_loop_add_fd(ctx->loop, fds[i], POLLIN, on_io_ready, ctx);
            next[i].id = id > 0 ? id : 0;
        }
        all = all && next[i].id;
    }
    for (size_t j = 0u; j < ctx->io_watch_count; j++) {
        if (ctx->io_watches[j].id) yasl_loop_del_fd(ctx->loop, ctx->io_watches[j].id);
    }
    memcpy(ctx->io_watches, next, count * sizeof(next[0]));
    ctx->io_watch_count = count;
    return all;
}

static uint64_t on_poll_timer(void *ud, uint64_t id, uint64_t delay_ns)
{
    (void)id;
    (void)delay_ns;
    wsap_app_ctx *ctx = ud;
    if (ctx->quit_loop || ctx->ide.quit_requested) {
        yasl_loop_quit(ctx->loop);
        return 0u;
    }
    ctx->last_poll_ns = yasl_time_ns();
    wui_tk_session_task task;
    bool timed = wui_tk_session_task_begin(ctx->ide.timing_session, &task);
    bool dirty = wsap_ide_poll_io(&ctx->ide);
    uint64_t now_ms = ctx->ide.window ? wui_tk_yasl_window_frame_time_ms(ctx->ide.window) : 0u;
    if (ctx->ide.window) {
        if (ctx->ide.toast_until_ms > 0u && now_ms >= ctx->ide.toast_until_ms) {
            ctx->ide.toast_until_ms = 0u;
            ctx->ide.toast_text[0] = '\0';
            wsap_modals_refresh_toast(&ctx->ide);
            dirty = true;
        }
        bool dev_vis = ctx->ide.show_fps || ctx->ide.show_inspector;
        if (dev_vis != ctx->ide.dev_overlay_prev_visible) {
            ctx->ide.dev_overlay_prev_visible = dev_vis;
            if (ctx->ide.dev_overlay_host) {
                wui_tk_widget_invalidate_flags(ctx->ide.dev_overlay_host,
                                               WUI_TK_WIDGET_INVALIDATE_PAINT);
            }
            dirty = true;
        }
        if (dirty) {
            wui_tk_yasl_window_redraw(ctx->ide.window);
        }
    }
    uint32_t wait_ms = sync_io_watches(ctx) ? wsap_ide_poll_delay_ms(&ctx->ide, now_ms)
                                            : WSAP_IDE_POLL_MS;
    uint64_t wait_ns = wait_ms * UINT64_C(1000000);
    if (timed) {
        wui_tk_session_task_end(ctx->ide.timing_session, &task,
                                WUI_TK_SESSION_IO_POLL, ctx->poll_due_ns);
    }
    ctx->poll_due_ns = wsap_app_next_poll_ns(ctx->poll_due_ns, ctx->last_poll_ns, wait_ns);
    return wait_ns;
}

static bool host_quit_req_cb(void *ud)
{
    wsap_app_ctx *ctx = ud;
    if (!ctx->ide.quit_requested &&
        (wsap_ide_has_dirty_tabs(&ctx->ide) || wsap_recording_pending(&ctx->ide))) {
        wsap_ide_request_quit(&ctx->ide);
        return false;
    }
    ctx->quit_loop = true;
    yasl_loop_quit(ctx->loop);
    return true;
}

static bool host_close_cb(void *ud, wui_tk_yasl_window *w)
{
    wsap_app_ctx *ctx = ud;
    if (w == ctx->ide.window) return host_quit_req_cb(ud);
    /* Reparent the panel outside the close callback before destroying its surface. */
    wsap_ide_close_float(&ctx->ide, w);
    return false;
}

static void host_quit_cb(void *ud)
{
    wsap_app_ctx *ctx = ud;
    ctx->quit_loop = true;
    yasl_loop_quit(ctx->loop);
}

static void host_service_cb(void *ud, uint64_t now_ms, bool modal)
{
    (void)now_ms;
    wsap_app_ctx *ctx = ud;
    if (!modal && !ctx->quit_loop) wsap_ide_service_floats(&ctx->ide);
    if (ctx->ide.quit_requested) {
        ctx->quit_loop = true;
        yasl_loop_quit(ctx->loop);
    }
    /* The event of this pass can have changed state that only the poll checks. */
    arm_poll(ctx, ctx->last_poll_ns + WSAP_IDE_POLL_MS * UINT64_C(1000000));
}

static void ui_destroy_cb(wui_tk_yasl_window *w)
{
    wsap_ide *ide = wui_tk_yasl_ui_content(w);
    if (ide) {
        release_window(ide, w);
        ide->window = NULL;
    }
}

static int parse_window_dim(const char *s, int min_val, int fallback)
{
    if (!s || !s[0]) return fallback;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno == ERANGE || end == s || !end || *end != '\0' || v < min_val) {
        return fallback;
    }
    return v > 16384 ? 16384 : (int)v;
}

int wsap_app_run(int argc, char **argv)
{
    int width = 1280;
    int height = 800;
    const char *debug_socket = NULL;
    const char *open_dir = NULL;
    const char *files[64];
    int file_count = 0;
    const char *decoration = NULL;
    int cli_vsync = -1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ssd") || !strcmp(argv[i], "--csd")) {
            decoration = argv[i];
        } else if (strcmp(argv[i], "--vsync") == 0) {
            cli_vsync = 1;
        } else if (strcmp(argv[i], "--no-vsync") == 0) {
            cli_vsync = 0;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = parse_window_dim(argv[++i], 320, 1280);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = parse_window_dim(argv[++i], 240, 800);
        } else if (strcmp(argv[i], "--debug-socket") == 0 && i + 1 < argc) {
            debug_socket = argv[++i];
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            open_dir = argv[++i];
        } else if (argv[i][0] != '-' && file_count < 64) {
            files[file_count++] = argv[i];
        }
    }

    wsap_app_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.debug_socket = debug_socket;

    ctx.loop = yasl_loop_create();
    if (!ctx.loop) {
        fprintf(stderr, "wsap_editor: failed to create event loop\n");
        return 1;
    }

    if (wui_tk_font_new_session(&ctx.fonts) != WUI_TK_OK) {
        ctx.fonts = NULL;
    }
    ctx.cpu_mode = app_wants_cpu();

    ctx.host_cfg.size = (wui_tk_vec2i){ width, height };
    ctx.host_cfg.font_size = ui_font_points(WSAP_DEFAULT_UI_FONT_SIZE);
    wui_tk_yasl_host_hooks hooks = {
        .close = host_close_cb,
        .quit_request = host_quit_req_cb,
        .quit = host_quit_cb,
        .service = host_service_cb,
        .ud = &ctx,
    };
    wui_tk_yasl_host_init(&ctx.host, ctx.loop, &ctx.host_cfg, &hooks);
    /* Keep the host keymap empty so wsap_editor's Zed-compatible keymap owns all shortcuts. */
    wui_tk_keymap_init(&ctx.host.keymap);
    ctx.host.keymap_loaded = true;
    if (ctx.fonts) {
        wui_tk_yasl_host_set_fonts(&ctx.host, ctx.fonts);
    }

    int rc = 1;
    wui_tk_session *timing = NULL;
    bool initialized = wsap_ide_init(&ctx.ide, false);
    if (!initialized) {
        fprintf(stderr, "wsap_editor: failed to initialize IDE state\n");
        goto cleanup;
    }
    timing = wui_tk_session_create();
    wui_tk_yasl_host_set_observer(&ctx.host, wui_tk_session_observer(timing));
    if (ctx.host.observer) {
        ctx.ide.timing_session = timing;
        wsap_ide_apply_fps_overlay_settings(&ctx.ide);
    }
    ctx.ide.loop = ctx.loop;
    ctx.ide.host = &ctx.host;
    ctx.ide.fonts = ctx.fonts;
    ctx.ide.app_ctx = &ctx;
    ctx.ide.open_window = open_window;
    ctx.ide.release_window = release_window;
    (void)wsap_ide_attach_term_wake(&ctx.ide, ctx.loop);

    wsap_ide_build_ui(&ctx.ide);

    bool vsync = app_resolve_vsync(ctx.ide.settings.vsync, cli_vsync);
    ctx.host_cfg.tearing = !vsync;

    bool client = decoration ? !strcmp(decoration, "--csd") : !ctx.ide.settings.server_side_decorations;
    wui_tk_yasl_window *w = open_window(&ctx.ide, &(wui_tk_yasl_open_spec){
        .title = "wsap_editor",
        .size = (wui_tk_vec2i){ width, height },
        .windowed = true,
#ifdef __APPLE__
        .titlebar_overlay = client,
#else
        .client_decorations = client,
#endif
    });
    if (!w) {
        fprintf(stderr, "wsap_editor: failed to open window\n");
        goto cleanup;
    }
    ctx.ide.dev_renderer_gpu = wui_tk_yasl_window_has_gpu(w);
    if (getenv("WSAP_DEBUG_GPU")) {
        fprintf(stderr, "wsap_editor: renderer=%s present=%s\n",
                wui_tk_yasl_window_has_gpu(w) ? "gpu" : "cpu",
                ctx.host_cfg.tearing ? "immediate" : "sync");
    }
    ctx.ide.window = w;
    ctx.ide.window_inactive =
        !(yasl_surface_get_info(wui_tk_yasl_window_surface(w)).state & YASL_STATE_ACTIVATED);

    ctx.host_cfg.font_size = ui_font_points(ctx.ide.settings.ui_font_size);
    wui_tk_yasl_ui_spec ui_spec = {
        .name = "wsap_editor",
        .root = ctx.ide.ui_root,
        .content = &ctx.ide,
        .destroy = ui_destroy_cb,
        .ui_font_size = ctx.host_cfg.font_size,
    };
    if (!wui_tk_yasl_ui_mount(w, &ui_spec)) {
        fprintf(stderr, "wsap_editor: failed to mount UI tree\n");
        goto cleanup;
    }
    wui_tk_surface *surf = wui_tk_yasl_ui_surface(w);
    if (surf) {
        /* Keep workspace shortcuts reachable after a click on empty chrome. */
        wui_tk_surface_set_default_focus(surf, ctx.ide.ui_root);
        if (ctx.ide.dock_anim_host) wui_tk_surface_add_overlay(surf, ctx.ide.dock_anim_host);
        if (ctx.ide.modal_backdrop) wui_tk_surface_add_overlay(surf, ctx.ide.modal_backdrop);
        if (ctx.ide.which_key_host) wui_tk_surface_add_overlay(surf, ctx.ide.which_key_host);
        if (ctx.ide.toast_host) wui_tk_surface_add_overlay(surf, ctx.ide.toast_host);
        if (ctx.ide.dev_overlay_host) wui_tk_surface_add_overlay(surf, ctx.ide.dev_overlay_host);
        if (ctx.ide.dnd) wsap_dnd_attach_surface(ctx.ide.dnd, surf);
    }

#ifdef __APPLE__
    wsap_macos_menu_install(&ctx.ide);
#endif
    wsap_ide_apply_theme(&ctx.ide, ctx.ide.settings.theme_name);

    bool no_session = ctx.ide.session_disabled;
    bool has_cli_args = (open_dir != NULL || file_count > 0);
    ctx.ide.session_save_disabled = no_session || (has_cli_args && wsap_ide_has_saved_session());

    if (has_cli_args) {
        if (open_dir) {
            wsap_ide_open_folder(&ctx.ide, open_dir);
        }
        for (int i = 0; i < file_count; i++) {
            char *p = NULL;
            uint32_t ln = 0u, cl = 0u;
            if (parse_file_arg(files[i], &p, &ln, &cl)) {
                wsap_ide_open_file(&ctx.ide, p, ln, cl);
                free(p);
            }
        }
        (void)wsap_recovery_restore(&ctx.ide, true);
    } else if (!no_session) {
        (void)wsap_ide_restore_session(&ctx.ide);
    }

    if (ctx.debug_socket && ctx.debug_socket[0]) {
        if (!wui_tk_yasl_debug_server_start(ctx.loop, &ctx.host, ctx.debug_socket)) {
            fprintf(stderr, "wsap_editor: failed to start debug socket at %s\n",
                    ctx.debug_socket);
        }
    }

    arm_poll(&ctx, 0u);
    wui_tk_yasl_window_redraw(w);

    rc = yasl_loop_run(ctx.loop);

    if (ctx.debug_socket && ctx.debug_socket[0]) {
        wui_tk_yasl_debug_server_stop();
    }
    if (ctx.poll_timer) {
        yasl_loop_del_timer(ctx.loop, ctx.poll_timer);
    }
    for (size_t i = 0u; i < ctx.io_watch_count; i++) {
        if (ctx.io_watches[i].id) yasl_loop_del_fd(ctx.loop, ctx.io_watches[i].id);
    }
    wui_tk_yasl_host_set_observer(&ctx.host, NULL);
    if (!ctx.ide.headless && !ctx.ide.session_disabled && !ctx.ide.session_save_disabled) {
        (void)wsap_ide_save_session(&ctx.ide);
    }
cleanup:
#ifdef __APPLE__
    if (initialized) wsap_macos_menu_remove(&ctx.ide);
#endif
    /* The host borrows the root and stylesheet until it detaches the UI. */
    wui_tk_yasl_host_destroy(&ctx.host);
    /* A failed mount never installs its destroy callback. */
    while (ctx.windows) release_window(&ctx.ide, ctx.windows->window);
    if (initialized) {
        ctx.ide.window = NULL;
        wsap_ide_destroy(&ctx.ide);
    }
    wui_tk_session_destroy(timing);
    wui_tk_font_done_session(ctx.fonts);
    yasl_loop_destroy(ctx.loop);
    return rc;
}
