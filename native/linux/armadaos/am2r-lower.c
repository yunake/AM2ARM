/* libAM2RThor.so for ArmadaOS: draws AM2ARM Dual Screen's map on the bottom screen.
   The stock library needs one compositor with two outputs. ArmadaOS runs a separate one per
   screen, so this reads the game's lower surface back and shows it through a second Wayland
   connection, owned by a worker thread. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

#define PUBLIC __attribute__((visibility("default")))
#define MAX_SIDE 1024

struct frame {
    int w, h, hud_w, hud_h, hud_top, hud_bottom, title_scale, hints;
    float brightness, title_x, title_y;
    uint32_t *scene, *hud;
    size_t scene_cap, hud_cap;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct frame capture, pending, shown;
static int pending_fresh, started, alive, wake_fd = -1;
static int out_w = 1240, out_h = 1080, logical_w = 310, logical_h = 270;
static unsigned long presented, touch_events;
static char failure[160];

/* ---- touch, shared with the game thread under `lock` ---- */
static struct { int id, active; double x, y; } contacts[2];
static double drag_x, drag_y, zoom_delta, touch_x, touch_y, origin_x, origin_y, last_span;
static int tapped, moved;

static double span(void) { return hypot(contacts[1].x - contacts[0].x, contacts[1].y - contacts[0].y); }

static void touch_down(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, struct wl_surface *s,
                       int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)t; (void)serial; (void)time; (void)s;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 2; i++) if (!contacts[i].active) {
        contacts[i].id = id; contacts[i].active = 1;
        contacts[i].x = wl_fixed_to_double(x); contacts[i].y = wl_fixed_to_double(y);
        if (i == 0) { origin_x = touch_x = contacts[0].x; origin_y = touch_y = contacts[0].y; moved = contacts[1].active; }
        else moved = 1;
        if (contacts[0].active && contacts[1].active) last_span = span();
        touch_events++;
        break;
    }
    pthread_mutex_unlock(&lock);
}
static void touch_motion(void *d, struct wl_touch *t, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)t; (void)time;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 2; i++) if (contacts[i].active && contacts[i].id == id) {
        double nx = wl_fixed_to_double(x), ny = wl_fixed_to_double(y);
        double dx = nx - contacts[i].x, dy = ny - contacts[i].y;
        contacts[i].x = nx; contacts[i].y = ny;
        if (contacts[0].active && contacts[1].active) {
            double now = span();
            if (now > 1 && last_span > 1) zoom_delta += log2(now / last_span);
            last_span = now; moved = 1;
        } else if (i == 0) {
            touch_x = nx; touch_y = ny;
            if (hypot(nx - origin_x, ny - origin_y) > 16) moved = 1;
            if (moved) { drag_x += dx; drag_y += dy; }
        }
        touch_events++;
        break;
    }
    pthread_mutex_unlock(&lock);
}
static void touch_up(void *d, struct wl_touch *t, uint32_t serial, uint32_t time, int32_t id) {
    (void)d; (void)t; (void)serial; (void)time;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 2; i++) if (contacts[i].active && contacts[i].id == id) {
        if (i == 0 && !moved && !contacts[1].active) tapped = 1;
        contacts[i].active = 0;
        if (i == 0 && contacts[1].active) {
            contacts[0] = contacts[1]; contacts[1].active = 0;
            touch_x = contacts[0].x; touch_y = contacts[0].y; moved = 1;
        }
        touch_events++;
        break;
    }
    pthread_mutex_unlock(&lock);
}
static void touch_frame(void *d, struct wl_touch *t) { (void)d; (void)t; }
static void touch_cancel(void *d, struct wl_touch *t) {
    (void)d; (void)t;
    pthread_mutex_lock(&lock);
    contacts[0].active = contacts[1].active = 0;
    moved = 1; tapped = 0; drag_x = drag_y = zoom_delta = 0;
    pthread_mutex_unlock(&lock);
}
static void touch_shape(void *d, struct wl_touch *t, int32_t id, wl_fixed_t a, wl_fixed_t b) { (void)d; (void)t; (void)id; (void)a; (void)b; }
static void touch_orientation(void *d, struct wl_touch *t, int32_t id, wl_fixed_t a) { (void)d; (void)t; (void)id; (void)a; }
static const struct wl_touch_listener touch_listener = {
    .down = touch_down, .up = touch_up, .motion = touch_motion, .frame = touch_frame,
    .cancel = touch_cancel, .shape = touch_shape, .orientation = touch_orientation};

/* ---- Wayland, worker thread only ---- */
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *shell;
static struct wl_seat *seat;
static struct wl_touch *touch;
static struct wl_output *output;
static struct wl_surface *surface;
static struct xdg_surface *xsurface;
static struct xdg_toplevel *toplevel;
static struct buffer { struct wl_buffer *wl; uint32_t *px; size_t size; int w, h, busy, dirty_top, dirty_bottom; } buffers[3];
static uint32_t *canvas;
static int canvas_w, canvas_h, clip_top, clip_bottom, configured, closed, mode_w, mode_h, sized;

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) {
        touch = wl_seat_get_touch(s);
        wl_touch_add_listener(touch, &touch_listener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && touch) {
        wl_touch_destroy(touch); touch = NULL; touch_cancel(NULL, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = {.capabilities = seat_caps, .name = seat_name};

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub,
                         const char *make, const char *model, int32_t transform) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)transform;
}
static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    (void)d; (void)o; (void)refresh;
    if (flags & WL_OUTPUT_MODE_CURRENT) { mode_w = w; mode_h = h; }
}
static const struct wl_output_listener out_listener = {.geometry = out_geometry, .mode = out_mode};

static void ping(void *d, struct xdg_wm_base *b, uint32_t serial) { (void)d; xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener shell_listener = {.ping = ping};

static void registry_add(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
    (void)d;
    if (!strcmp(iface, "wl_compositor")) compositor = wl_registry_bind(r, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (!strcmp(iface, "wl_shm")) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, "xdg_wm_base")) {
        shell = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(shell, &shell_listener, NULL);
    } else if (!strcmp(iface, "wl_seat") && !seat) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, version < 5 ? version : 5);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (!strcmp(iface, "wl_output") && !output) {
        output = wl_registry_bind(r, name, &wl_output_interface, 1);
        wl_output_add_listener(output, &out_listener, NULL);
    }
}
static void registry_remove(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener registry_listener = {.global = registry_add, .global_remove = registry_remove};

static void set_size(int w, int h) {
    pthread_mutex_lock(&lock);
    out_w = w; out_h = h;
    pthread_mutex_unlock(&lock);
}
static void xsurface_configure(void *d, struct xdg_surface *s, uint32_t serial) {
    (void)d; xdg_surface_ack_configure(s, serial); configured = 1;
}
static const struct xdg_surface_listener xsurface_listener = {.configure = xsurface_configure};
static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
    (void)d; (void)t; (void)states;
    if (w > 0 && h > 0) { sized = 1; set_size(w, h); }
}
static void top_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; closed = 1; }
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure, .close = top_close};

static void released(void *d, struct wl_buffer *b) { (void)b; ((struct buffer *)d)->busy = 0; }
static const struct wl_buffer_listener buffer_listener = {.release = released};

static int buffer_ready(struct buffer *b, int w, int h) {
    if (b->wl && b->w == w && b->h == h) return 1;
    if (b->wl) { wl_buffer_destroy(b->wl); munmap(b->px, b->size); b->wl = NULL; }
    size_t size = (size_t)w * h * 4;
    int fd = memfd_create("am2r-lower", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, size)) { close(fd); return 0; }
    void *px = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) { close(fd); return 0; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    b->wl = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool); close(fd);
    wl_buffer_add_listener(b->wl, &buffer_listener, b);
    b->px = px; b->size = size; b->w = w; b->h = h; b->busy = 0; b->dirty_top = 0; b->dirty_bottom = h;
    return 1;
}

static int scene_scale(int w, int h, int pw, int ph) {
    if (w < 1 || h < 1) return 1;
    int s = (int)fmax(1, fmin(pw / w, ph / h));
    if (w * (s + 1) - pw <= 2 && h * (s + 1) - ph <= 2) s++;
    return s;
}

/* Premultiplied nearest-neighbour blend of a HUD region onto the canvas. */
static void blend(const struct frame *f, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh) {
    if (sw < 1 || sh < 1 || dw < 1 || dh < 1) return;
    unsigned light = (unsigned)lrintf(f->brightness * 256);
    for (int y = dy < 0 ? -dy : 0; y < dh && dy + y < canvas_h; y++) {
        int v = sy + y * sh / dh;
        if (dy + y < clip_top || dy + y >= clip_bottom || v < 0 || v >= f->hud_h) continue;
        const uint32_t *src = f->hud + (size_t)v * f->hud_w;
        uint32_t *dst = canvas + (size_t)(dy + y) * canvas_w;
        for (int x = dx < 0 ? -dx : 0; x < dw && dx + x < canvas_w; x++) {
            int u = sx + x * sw / dw;
            if (u < 0 || u >= f->hud_w) continue;
            uint32_t s = src[u], keep = 255 - (s >> 24), old = dst[dx + x], result = 0;
            if (!s) continue;
            for (int shift = 0; shift < 24; shift += 8) {
                unsigned c = (((s >> shift) & 255) * light >> 8) + (((old >> shift) & 255) * keep + 127) / 255;
                result |= (c > 255 ? 255 : c) << shift;
            }
            dst[dx + x] = result;
        }
    }
}

/* Redraws the canvas rows from clip_top up to clip_bottom. */
static void compose(const struct frame *f) {
    int s = scene_scale(f->w, f->h, canvas_w, canvas_h), ow = f->w * s, oh = f->h * s;
    int left = (canvas_w - ow) / 2, top = (canvas_h - oh) / 2;
    memset(canvas + (size_t)clip_top * canvas_w, 0, (size_t)canvas_w * (clip_bottom - clip_top) * 4);
    for (int y = 0; y < f->h; y++) {
        uint32_t *first = NULL;
        const uint32_t *src = f->scene + (size_t)y * f->w;
        for (int r = 0; r < s; r++) {
            int row = top + y * s + r;
            if (row < clip_top || row >= clip_bottom) continue;
            uint32_t *dst = canvas + (size_t)row * canvas_w;
            if (first) { memcpy(dst, first, (size_t)canvas_w * 4); continue; }
            for (int x = 0; x < f->w; x++) for (int k = 0; k < s; k++) {
                int col = left + x * s + k;
                if (col >= 0 && col < canvas_w) dst[col] = src[x] & 0xffffff;
            }
            first = dst;
        }
    }
    if (f->hud_w < 1 || f->hud_h < 1 || (f->hud_top <= 0 && f->hud_bottom <= 0)) return;
    int px = ow / 177 > 1 ? ow / 177 : 1, hleft = (canvas_w - f->hud_w * px) / 2, bottom = top + oh;
    blend(f, 0, 0, f->hud_w, f->hud_top, hleft, top, f->hud_w * px, f->hud_top * px);
    blend(f, 0, f->hud_h - f->hud_bottom, f->hud_w, f->hud_bottom, hleft, bottom - f->hud_bottom * px, f->hud_w * px, f->hud_bottom * px);
    if (f->hud_bottom > 0) {
        float hs = px / 2 > 0 ? px / 2 : .5f;
        int hw = (int)lrintf(32 * hs), hh = (int)lrintf(8 * hs);
        for (int i = 0; i < 3; i++) if (f->hints & (1 << i)) {
            int end = i == 2 ? f->hud_w : f->hud_w * (i + 1) / 3 - 1;
            blend(f, i * 32, 56, 32, 8, hleft + (end - 2) * px - hw, bottom - 14 * px, hw, hh);
        }
    }
    if (f->hud_top > 0 && f->title_scale > 0) {
        int ts = f->title_scale;
        int tx = hleft + (int)roundf(f->title_x * px - f->hud_w * ts / 2.f);
        int ty = top + (int)roundf(f->title_y * px + 16 * ts) - 32 * ts;
        blend(f, 0, 64, f->hud_w, 32, tx, ty, f->hud_w * ts, 32 * ts);
    }
}

static int copy_frame(struct frame *to, const struct frame *from) {
    uint32_t *scene = to->scene, *hud = to->hud;
    size_t sc = to->scene_cap, hc = to->hud_cap, sn = (size_t)from->w * from->h, hn = (size_t)from->hud_w * from->hud_h;
    if (sn > sc) { uint32_t *p = realloc(scene, sn * 4); if (!p) return 0; to->scene = scene = p; to->scene_cap = sc = sn; }
    if (hn > hc) { uint32_t *p = realloc(hud, hn * 4); if (!p) return 0; to->hud = hud = p; to->hud_cap = hc = hn; }
    *to = *from;
    to->scene = scene; to->hud = hud; to->scene_cap = sc; to->hud_cap = hc;
    if (sn) memcpy(scene, from->scene, sn * 4);
    if (hn) memcpy(hud, from->hud, hn * 4);
    return 1;
}

/* Which canvas rows `next` changes compared with the frame on screen; the whole canvas when unsure. */
static void find_changes(const struct frame *next) {
    clip_top = 0; clip_bottom = canvas_h;
    const struct frame *a = &shown;
    size_t hud = (size_t)a->hud_w * a->hud_h * 4;
    if (!a->w || a->w != next->w || a->h != next->h || a->hud_w != next->hud_w || a->hud_h != next->hud_h
        || a->hud_top != next->hud_top || a->hud_bottom != next->hud_bottom || a->title_scale != next->title_scale
        || a->hints != next->hints || a->brightness != next->brightness || a->title_x != next->title_x
        || a->title_y != next->title_y || (hud && memcmp(a->hud, next->hud, hud))) return;
    int first = 0, end = a->h;
    size_t w = a->w;
    while (first < end && !memcmp(a->scene + first * w, next->scene + first * w, w * 4)) first++;
    while (end > first && !memcmp(a->scene + (end - 1) * w, next->scene + (end - 1) * w, w * 4)) end--;
    int s = scene_scale(a->w, a->h, canvas_w, canvas_h), top = (canvas_h - a->h * s) / 2;
    clip_top = (int)fmax(0, top + first * s); clip_bottom = (int)fmin(canvas_h, top + end * s);
}

static void show(void) {
    pthread_mutex_lock(&lock);
    int w = out_w, h = out_h, fresh = pending_fresh;
    pthread_mutex_unlock(&lock);
    int resized = !canvas || canvas_w != w || canvas_h != h;
    if (!fresh && !(resized && shown.w)) return;
    struct buffer *b = NULL;
    for (int i = 0; i < 3 && !b; i++) if (!buffers[i].busy) b = &buffers[i];
    if (!b || !buffer_ready(b, w, h)) return;
    if (resized) {
        free(canvas);
        canvas = calloc((size_t)w * h, 4);
        if (!canvas) return;
        canvas_w = w; canvas_h = h;
    }
    if (fresh) {
        pthread_mutex_lock(&lock);
        find_changes(&pending);
        int ok = copy_frame(&shown, &pending);
        pending_fresh = 0;
        pthread_mutex_unlock(&lock);
        if (!ok) return;
    }
    if (resized) { clip_top = 0; clip_bottom = h; }
    if (clip_top >= clip_bottom) return;
    compose(&shown);
    int top = clip_top, bottom = clip_bottom;
    size_t row = (size_t)w * 4;
    for (int i = 0; i < 3; i++) if (buffers[i].wl) {
        struct buffer *o = &buffers[i];
        if (o->dirty_top >= o->dirty_bottom) { o->dirty_top = top; o->dirty_bottom = bottom; }
        else { if (top < o->dirty_top) o->dirty_top = top; if (bottom > o->dirty_bottom) o->dirty_bottom = bottom; }
    }
    memcpy(b->px + (size_t)b->dirty_top * w, canvas + (size_t)b->dirty_top * w, row * (b->dirty_bottom - b->dirty_top));
    b->dirty_top = b->dirty_bottom = 0;
    b->busy = 1;
    wl_surface_attach(surface, b->wl, 0, 0);
    wl_surface_damage_buffer(surface, 0, top, w, bottom - top);
    wl_surface_commit(surface);
    pthread_mutex_lock(&lock);
    presented++;
    pthread_mutex_unlock(&lock);
}

static void give_up(const char *why) {
    pthread_mutex_lock(&lock);
    alive = 0;
    snprintf(failure, sizeof failure, "%s", why);
    pthread_mutex_unlock(&lock);
    fprintf(stderr, "AM2R_LOWER stopped: %s\n", why);
}

static void *worker(void *arg) {
    (void)arg;
    while (!closed) {
        while (wl_display_prepare_read(display)) if (wl_display_dispatch_pending(display) < 0) goto lost;
        if (wl_display_flush(display) < 0 && errno != EAGAIN) { wl_display_cancel_read(display); goto lost; }
        struct pollfd fds[2] = {{wl_display_get_fd(display), POLLIN, 0}, {wake_fd, POLLIN, 0}};
        int n = poll(fds, 2, -1);
        if (n > 0 && fds[0].revents) { if (wl_display_read_events(display) < 0) goto lost; }
        else wl_display_cancel_read(display);
        if (n > 0 && (fds[1].revents & POLLIN)) { uint64_t v; if (read(wake_fd, &v, 8) < 0) {} }
        if (wl_display_dispatch_pending(display) < 0) goto lost;
        if (configured && !closed) show();
    }
    give_up("the bottom window was closed");
    wl_display_disconnect(display);
    return NULL;
lost:
    give_up("the bottom screen's compositor went away");
    wl_display_disconnect(display);
    return NULL;
}

static struct wl_display *connect_lower(char *name, size_t size) {
    const char *choice = getenv("AM2R_LOWER_DISPLAY"), *dir = getenv("XDG_RUNTIME_DIR");
    const char *names[] = {choice, "armada-plasma-bottom", "gamescope-secondary"};
    for (int i = 0; i < 3; i++) {
        if (!names[i] || !*names[i]) continue;
        char path[512]; struct stat st;
        if (names[i][0] == '/') snprintf(path, sizeof path, "%s", names[i]);
        else snprintf(path, sizeof path, "%s/%s", dir ? dir : "", names[i]);
        if (stat(path, &st) || !S_ISSOCK(st.st_mode)) continue;
        struct wl_display *d = wl_display_connect(path);
        if (d) { snprintf(name, size, "%s", names[i]); return d; }
    }
    return NULL;
}

static int start(void) {
    if (started) { pthread_mutex_lock(&lock); int a = alive; pthread_mutex_unlock(&lock); return a; }
    started = 1;
    char name[128] = "";
    display = connect_lower(name, sizeof name);
    if (!display) { give_up("no bottom screen session"); return 0; }
    struct wl_registry *r = wl_display_get_registry(display);
    wl_registry_add_listener(r, &registry_listener, NULL);
    if (wl_display_roundtrip(display) < 0 || wl_display_roundtrip(display) < 0 || !compositor || !shm || !shell
        || wl_compositor_get_version(compositor) < 4) {
        give_up("the bottom screen lacks a needed Wayland interface");
        return 0;
    }
    surface = wl_compositor_create_surface(compositor);
    xsurface = xdg_wm_base_get_xdg_surface(shell, surface);
    xdg_surface_add_listener(xsurface, &xsurface_listener, NULL);
    toplevel = xdg_surface_get_toplevel(xsurface);
    xdg_toplevel_add_listener(toplevel, &top_listener, NULL);
    xdg_toplevel_set_title(toplevel, "AM2R map");
    xdg_toplevel_set_app_id(toplevel, "am2r.lower");
    xdg_toplevel_set_fullscreen(toplevel, NULL);
    wl_surface_commit(surface);
    for (int i = 0; !configured && i < 10; i++) if (wl_display_roundtrip(display) < 0) { give_up("bottom window setup failed"); return 0; }
    if (!sized && mode_w > 0 && mode_h > 0) set_size(mode_w, mode_h);
    fprintf(stderr, "AM2R_LOWER on %s, window %dx%d (configured %d), output %dx%d, touch %d\n",
            name, out_w, out_h, sized, mode_w, mode_h, touch != NULL);
    wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    alive = 1;
    pthread_t thread;
    if (wake_fd < 0 || pthread_create(&thread, NULL, worker, NULL)) { give_up("no worker thread"); return 0; }
    pthread_detach(thread);
    return 1;
}

/* ---- game thread: read the surface GameMaker is drawing to ---- */
typedef unsigned GLenum;
#define GL_BGRA 0x80E1
#define GL_UNSIGNED_BYTE 0x1401
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING 0x88ED
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
static void (*gl_get)(GLenum, int *), (*gl_store)(GLenum, int), (*gl_bind_buffer)(GLenum, unsigned), (*gl_bind_fb)(GLenum, unsigned);
static void (*gl_read)(int, int, int, int, GLenum, GLenum, void *);

static int load_gl(void) {
    static int state;
    if (state) return state > 0;
    void *(*get)(const char *) = dlsym(RTLD_DEFAULT, "glXGetProcAddressARB");
    if (get) {
        gl_get = get("glGetIntegerv"); gl_store = get("glPixelStorei"); gl_read = get("glReadPixels");
        gl_bind_buffer = get("glBindBuffer"); gl_bind_fb = get("glBindFramebuffer");
    }
    state = gl_get && gl_store && gl_read && gl_bind_buffer && gl_bind_fb ? 1 : -1;
    if (state < 0) give_up("OpenGL functions unavailable");
    return state > 0;
}
static int read_target(uint32_t **px, size_t *cap, int w, int h) {
    if (w < 1 || h < 1 || w > MAX_SIDE || h > MAX_SIDE || !load_gl()) return 0;
    size_t n = (size_t)w * h;
    if (n > *cap) { uint32_t *p = realloc(*px, n * 4); if (!p) return 0; *px = p; *cap = n; }
    static const GLenum names[] = {0x0D05, 0x0D02, 0x0D03, 0x0D04, 0x0D00}; /* alignment, row length, skip rows, skip pixels, swap */
    static const int wanted[] = {4, 0, 0, 0, 0};
    int saved[5], pack = 0, draw = 0, readfb = 0;
    gl_get(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    if (!draw) return 0;
    gl_get(GL_READ_FRAMEBUFFER_BINDING, &readfb);
    gl_get(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
    for (int i = 0; i < 5; i++) { gl_get(names[i], &saved[i]); gl_store(names[i], wanted[i]); }
    if (pack) gl_bind_buffer(GL_PIXEL_PACK_BUFFER, 0);
    if (readfb != draw) gl_bind_fb(GL_READ_FRAMEBUFFER, draw);
    gl_read(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, *px);
    if (readfb != draw) gl_bind_fb(GL_READ_FRAMEBUFFER, readfb);
    if (pack) gl_bind_buffer(GL_PIXEL_PACK_BUFFER, pack);
    for (int i = 0; i < 5; i++) gl_store(names[i], saved[i]);
    return 1;
}

PUBLIC double Thor_Start(void) { return start(); }
PUBLIC double Thor_Ready(void) { return start(); }
PUBLIC double Thor_SetSize(double w, double h) {
    if (w >= 1 && h >= 1) { pthread_mutex_lock(&lock); logical_w = w; logical_h = h; pthread_mutex_unlock(&lock); }
    return 1;
}
PUBLIC double Thor_GPU(double phase, double dw, double dh) {
    int w = dw, h = dh;
    pthread_mutex_lock(&lock);
    int s = scene_scale(w, h, out_w, out_h);
    pthread_mutex_unlock(&lock);
    double px = fmax(1, w * s / 177);
    switch ((int)phase) {
    case 0:
        capture.w = capture.h = 0;
        if (read_target(&capture.scene, &capture.scene_cap, w, h)) { capture.w = w; capture.h = h; }
        return capture.w > 0;
    case 1:
        /* 0 here makes the game quit with an error, so a skipped frame still counts as sent. */
        if (capture.w) {
            pthread_mutex_lock(&lock);
            if (copy_frame(&pending, &capture)) pending_fresh = 1;
            pthread_mutex_unlock(&lock);
            uint64_t one = 1;
            if (wake_fd >= 0 && write(wake_fd, &one, 8) < 0) {}
        }
        return 1;
    case 2: capture.w = capture.h = capture.hud_w = capture.hud_h = 0; return 1;
    case 3: return px / s;
    case 7: return px;
    case 10: return px * 65536 + s;
    }
    return 0;
}
PUBLIC double Thor_Hud(double w, double h, double top, double bottom, double fade, double tx, double ty, double ts, double hints) {
    capture.hud_w = capture.hud_h = 0;
    if (w > 0 && h > 0 && (top > 0 || bottom > 0) && read_target(&capture.hud, &capture.hud_cap, w, h)) { capture.hud_w = w; capture.hud_h = h; }
    capture.hud_top = fmin(top, h); capture.hud_bottom = fmin(bottom, h);
    capture.brightness = fmax(0, fmin(1, fade));
    capture.title_x = tx; capture.title_y = ty; capture.title_scale = ts; capture.hints = (int)hints & 7;
    return 1;
}
PUBLIC double Thor_Frame(double buffer) { (void)buffer; return 0; }
PUBLIC const char *Thor_Input(void) {
    static char text[512];
    text[0] = 0;
    pthread_mutex_lock(&lock);
    if (tapped || drag_x != 0 || drag_y != 0 || zoom_delta != 0) {
        double s = scene_scale(logical_w, logical_h, out_w, out_h);
        double left = (out_w - logical_w * s) / 2, top = (out_h - logical_h * s) / 2;
        snprintf(text, sizeof text,
                 "{\"dx\":%.5f,\"dy\":%.5f,\"zoom\":%.5f,\"tap\":%s,\"x\":%.5f,\"y\":%.5f,\"originX\":%.5f,\"originY\":%.5f}",
                 drag_x / s, drag_y / s, zoom_delta, tapped ? "true" : "false", (touch_x - left) / s, (touch_y - top) / s,
                 (origin_x - left) / s, (origin_y - top) / s);
        drag_x = drag_y = zoom_delta = 0; tapped = 0;
    }
    pthread_mutex_unlock(&lock);
    return text;
}
PUBLIC double Thor_Swap(double profile, double reverse) { (void)profile; (void)reverse; return 1; }
PUBLIC double Thor_SwapFrame(double x, double y, double w, double h) { (void)x; (void)y; (void)w; (void)h; return 0; }
PUBLIC const char *Thor_DisplayInfo(void) {
    static char text[384];
    pthread_mutex_lock(&lock);
    snprintf(text, sizeof text, "{\"backend\":\"armada-shm\",\"presents\":%lu,\"touch_events\":%lu,\"error\":\"%s\"}", presented, touch_events, failure);
    pthread_mutex_unlock(&lock);
    return text;
}
