/* Tessera on the Linux engine: d3d12.so for x86-64 Linux, the unix library of our PE d3d12.dll in the engine's
 * Linux Wine. SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Wine calls __wine_unix_call_funcs[code](params) for each call of the PE side. Every entry passes the call to the
 * host plugin (src/linux_engine/host.mm, arm64 macOS, in this same process) through a FEX thunk: the bytes 0F 3F and
 * the SHA-256 of the thunk's name, which FEX turns into a call of the plugin function registered under that hash,
 * with this function's first argument (RDI). The plugin translates the guest pointers in the call's struct.
 *
 * Swap chains are the exception: there is no Cocoa view in the game's process. The engine's window server, wsd,
 * shows frames from shared memory (wsd/PROTOCOL.md): each swap chain has a few memfd buffers attached to its window's
 * wsd window through wineobelisk.so's exported connection; a present has the host copy the back buffer into a free
 * one on the GPU (tessera_present_v1), then puts it in the window's overlay plane over the client area
 * (WSD_PRESENT_REGION). wsd gives a buffer back (EV_RELEASE) once a newer frame replaced it. The game's thread only
 * queues the copy: a present thread waits for the GPU and sends the frame, so the CPU records the next frame while
 * the GPU draws this one (Elden Ring's title: 60 fps, its cap, against 39 with the wait on the game's thread). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "d3d12mtl_abi.h"
#include "tessera_thunk_bytes.h" /* TESSERA_{CALL,PRESENT,RECLAIM}_THUNK_BYTES */
#include "wsd_protocol.h"

struct bridge_call {
    uint64_t code, params, ret;
    uint64_t map, map_len; /* BUFFER_CREATE of a shared buffer: the memory for it (map_len 0 back: unused) */
};
struct bridge_reclaim {
    uint64_t count;
    uint64_t maps[64][2];
};
struct bridge_present {
    uint64_t op; /* 0 copy and wait for the GPU, 1 copy (fence back), 2 wait for fence, 3 forget the frame at mem */
    uint64_t queue, texture, mem, size, stride, width, height, ret;
    uint64_t format; /* the frame's layout as a Metal pixel format: the host copies or converts into it */
    uint64_t fence;
};

void tessera_d3d12_thunk(struct bridge_call *call);
__asm__(".text\n.globl tessera_d3d12_thunk\n.hidden tessera_d3d12_thunk\n"
        "tessera_d3d12_thunk:\n.byte " TESSERA_CALL_THUNK_BYTES "\n");
void tessera_present_thunk(struct bridge_present *call);
__asm__(".text\n.globl tessera_present_thunk\n.hidden tessera_present_thunk\n"
        "tessera_present_thunk:\n.byte " TESSERA_PRESENT_THUNK_BYTES "\n");
void tessera_reclaim_thunk(struct bridge_reclaim *call);
__asm__(".text\n.globl tessera_reclaim_thunk\n.hidden tessera_reclaim_thunk\n"
        "tessera_reclaim_thunk:\n.byte " TESSERA_RECLAIM_THUNK_BYTES "\n");

typedef int32_t NTSTATUS;
typedef NTSTATUS (*unixlib_entry_t)(void *args);
typedef int BOOL;
typedef unsigned int UINT;
typedef uint64_t UINT64;

static uint32_t host_call(uint32_t code, void *params)
{
    struct bridge_call call = { code, (uint64_t)(uintptr_t)params, 0, 0, 0 };
    tessera_d3d12_thunk(&call);
    return (uint32_t)call.ret;
}

/* Shared buffers: the PE side reads and writes them, so they live in this process's (guest) memory. Map one host
 * page (16 KiB) more than the backend's rounded size; the host uses the aligned part. The host returns the mappings of
 * freed buffers (after the GPU is done with them) through tessera_reclaim_v1. */
#define HOST_PAGE 16384u
#define TYPED_VIEW_TAIL 256u /* backend.mm's kTypedViewTail */

static void reclaim(void)
{
    struct bridge_reclaim r;
    do {
        r.count = 0;
        tessera_reclaim_thunk(&r);
        for (uint64_t i = 0; i < r.count && i < 64; i++)
            munmap((void *)(uintptr_t)r.maps[i][0], (size_t)r.maps[i][1]);
    } while (r.count == 64);
}

static uint32_t buffer_create(struct d3dmtl_buffer_create *a)
{
    struct bridge_call call = { D3DMTL_CALL_BUFFER_CREATE, (uint64_t)(uintptr_t)a, 0, 0, 0 };
    void *m = MAP_FAILED;
    size_t len = 0;
    reclaim();
    if (a->storage == D3DMTL_STORAGE_SHARED) {
        len = (((size_t)a->size + TYPED_VIEW_TAIL + HOST_PAGE - 1) & ~(size_t)(HOST_PAGE - 1)) + HOST_PAGE;
        m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return D3DMTL_E_OUTOFMEMORY;
        call.map = (uint64_t)(uintptr_t)m;
        call.map_len = len;
    }
    tessera_d3d12_thunk(&call);
    if (m != MAP_FAILED && !call.map_len) munmap(m, len); /* not used (failure, or memory of its own) */
    return (uint32_t)call.ret;
}

static void log_line(const char *fmt, const char *detail)
{
    struct d3dmtl_log l;
    snprintf(l.text, sizeof(l.text), fmt, detail);
    host_call(D3DMTL_CALL_LOG, &l);
}

/* ------------------------------------------------------------------ wsd */

static BOOL (*p_send)(UINT type, const void *payload, UINT len, int fd);
static void (*p_set_release_listener)(void (*)(UINT, UINT, UINT64));
static UINT64 (*p_next_serial)(void);
static BOOL (*p_client_rect)(UINT window_id, int *x, int *y, UINT *w, UINT *h);
static void (*p_set_presented_listener)(void (*)(UINT, UINT64, UINT64));
static BOOL (*p_get_display)(UINT *w, UINT *h, UINT *hz);

#define BUFFERS 3
#define MAX_CHAINS 64

struct frame {
    int fd;
    void *mem;    /* 16 KiB-aligned (the host wraps it without a copy) */
    void *reserve; size_t reserve_len;
    uint32_t id;
    int busy;
};

struct chain {
    uint32_t window, index;
    uint32_t width, height, stride, format;
    size_t size;
    struct frame frames[BUFFERS];
    unsigned next;
    uint64_t presents;
    uint64_t last_serial;    /* the serial of the frame last sent to wsd */
    uint64_t last_present_ns;
    unsigned queued;         /* presents waiting on the present thread */
    /* statistics (TESSERA_LE_FPS=1 or TESSERA_LE_PROBE): every 5 s */
    uint64_t st_t0, st_last, st_n, st_worst, st_call;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t released = PTHREAD_COND_INITIALIZER;
static struct chain *chains[MAX_CHAINS];
static uint64_t done_serial;    /* highest serial wsd showed (WSD_EV_PRESENTED) or dropped (WSD_EV_RELEASE) */
static unsigned refresh_hz = 60;

static void on_release(UINT id, UINT shown, UINT64 serial)
{
    unsigned c = (id >> 4) & 0xff, i = id & 0xf;
    (void)shown;
    if (!(id & 0x80000000u)) return;
    pthread_mutex_lock(&lock);
    if (c < MAX_CHAINS && chains[c] && i < BUFFERS) chains[c]->frames[i].busy = 0;
    if (serial > done_serial) done_serial = serial;
    pthread_cond_broadcast(&released);
    pthread_mutex_unlock(&lock);
}
static void on_presented(UINT id, UINT64 serial, UINT64 presented_ns)
{
    (void)id; (void)presented_ns;
    pthread_mutex_lock(&lock);
    if (serial > done_serial) done_serial = serial;
    pthread_cond_broadcast(&released);
    pthread_mutex_unlock(&lock);
}
static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
/* Present(sync_interval >= 1): wait until wsd showed the previous frame (FIFO depth 1), at most two refreshes per
 * interval; without presentation events, keep presents sync_interval refreshes apart. */
static void pace(struct chain *c, uint32_t sync_interval)
{
    const uint64_t period = 1000000000ull / (refresh_hz ? refresh_hz : 60);
    if (!sync_interval || (!c->last_serial && !c->queued)) return;
    if (p_set_presented_listener) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        uint64_t ns = (uint64_t)until.tv_nsec + 2 * period * sync_interval;
        until.tv_sec += (time_t)(ns / 1000000000ull);
        until.tv_nsec = (long)(ns % 1000000000ull);
        pthread_mutex_lock(&lock);
        while (c->queued || done_serial < c->last_serial)
            if (pthread_cond_timedwait(&released, &lock, &until)) break;
        pthread_mutex_unlock(&lock);
    }
    if (sync_interval > 1 || !p_set_presented_listener) {
        const uint64_t due = c->last_present_ns + period * sync_interval - period / 8, t = now_ns();
        if (t < due) {
            struct timespec d = { (time_t)((due - t) / 1000000000ull), (long)((due - t) % 1000000000ull) };
            nanosleep(&d, NULL);
        }
    }
}

static void drain(struct chain *c);

static int bind_wsd(void)
{
    static int bound = -1;
    void *h;
    if (bound >= 0) return bound;
    bound = 0;
    if (!(h = dlopen("wineobelisk.so", RTLD_NOW | RTLD_NOLOAD))) return 0;
    *(void **)&p_send = dlsym(h, "obelisk_wsd_send");
    *(void **)&p_set_release_listener = dlsym(h, "obelisk_wsd_set_release_listener");
    *(void **)&p_next_serial = dlsym(h, "obelisk_wsd_next_serial");
    *(void **)&p_client_rect = dlsym(h, "obelisk_wsd_client_rect");
    *(void **)&p_set_presented_listener = dlsym(h, "obelisk_wsd_set_presented_listener");
    *(void **)&p_get_display = dlsym(h, "obelisk_wsd_get_display");
    if (!p_send || !p_set_release_listener || !p_next_serial || !p_client_rect) return 0;
    p_set_release_listener(on_release);
    if (p_set_presented_listener && !getenv("TESSERA_LE_NO_PACING")) p_set_presented_listener(on_presented);
    else p_set_presented_listener = NULL;
    if (p_get_display) {
        UINT w, h2, hz;
        if (p_get_display(&w, &h2, &hz) && hz) refresh_hz = hz;
    }
    return bound = 1;
}

/* MTLPixelFormat of the back buffers -> wsd format (the copy keeps the bytes). */
static uint32_t wsd_format(uint32_t mtl)
{
    switch (mtl) {
    case 80: case 81: return WSD_FMT_BGRA8;   /* BGRA8Unorm(_sRGB) */
    case 70: case 71: return WSD_FMT_RGBA8;   /* RGBA8Unorm(_sRGB) */
    case 90: case 94: return WSD_FMT_RGB10A2; /* the back buffers of R10G10B10A2_UNORM are RGB10A2Unorm */
    default: return WSD_FMT_BGRA8;            /* others (FP16): the host draws them into BGRA8 */
    }
}

static void free_frames(struct chain *c)
{
    for (int i = 0; i < BUFFERS; i++) {
        struct frame *f = &c->frames[i];
        if (f->id) {
            struct wsd_buffer b = { f->id };
            p_send(WSD_BUFFER_DETACH, &b, sizeof(b), -1);
        }
        if (f->mem) {
            struct bridge_present forget = { 3, 0, 0, (uint64_t)(uintptr_t)f->mem, 0, 0, 0, 0, 0, 0, 0 };
            tessera_present_thunk(&forget); /* texture 0: the host drops its wrapper */
            munmap(f->reserve, f->reserve_len);
        }
        if (f->fd >= 0) close(f->fd);
        memset(f, 0, sizeof(*f));
        f->fd = -1;
    }
}

static int make_frames(struct chain *c)
{
    c->stride = (c->width * 4 + 255) & ~255u;
    c->size = ((size_t)c->stride * c->height + HOST_PAGE - 1) & ~(size_t)(HOST_PAGE - 1);
    for (int i = 0; i < BUFFERS; i++) {
        struct frame *f = &c->frames[i];
        uintptr_t aligned;
        f->fd = memfd_create("tessera-frame", MFD_CLOEXEC);
        if (f->fd < 0 || ftruncate(f->fd, (off_t)c->size) != 0) return 0;
        /* reserve, then map the file at a 16 KiB boundary inside the reservation */
        f->reserve_len = c->size + HOST_PAGE;
        f->reserve = mmap(NULL, f->reserve_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (f->reserve == MAP_FAILED) { f->reserve = NULL; return 0; }
        aligned = ((uintptr_t)f->reserve + HOST_PAGE - 1) & ~(uintptr_t)(HOST_PAGE - 1);
        f->mem = mmap((void *)aligned, c->size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, f->fd, 0);
        if (f->mem == MAP_FAILED) { f->mem = NULL; return 0; }
        f->id = 0x80000000u | (c->index << 4) | (uint32_t)i;
        struct wsd_buffer_attach a = { f->id, c->width, c->height, c->stride, c->format, 0, 0,
                                       (uint64_t)c->stride * c->height };
        if (!p_send(WSD_BUFFER_ATTACH, &a, sizeof(a), f->fd)) return 0;
    }
    return 1;
}

static uint32_t chain_create(struct d3dmtl_swapchain_create *a)
{
    struct chain *c;
    int slot = -1;
    if (!bind_wsd()) { snprintf(a->error, sizeof(a->error), "wineobelisk.so's wsd connection not found"); return D3DMTL_E_FAIL; }
    if (!(c = calloc(1, sizeof(*c)))) return D3DMTL_E_OUTOFMEMORY;
    c->window = a->wsd_window;
    c->width = a->width;
    c->height = a->height;
    c->format = wsd_format(a->layer_format);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_CHAINS; i++) if (!chains[i]) { slot = i; chains[i] = c; break; }
    pthread_mutex_unlock(&lock);
    if (slot < 0) { free(c); return D3DMTL_E_OUTOFMEMORY; }
    c->index = (uint32_t)slot;
    for (int i = 0; i < BUFFERS; i++) c->frames[i].fd = -1;
    if (!make_frames(c)) {
        snprintf(a->error, sizeof(a->error), "Linux engine: wsd frame buffers failed");
        free_frames(c);
        pthread_mutex_lock(&lock); chains[slot] = NULL; pthread_mutex_unlock(&lock);
        free(c);
        return D3DMTL_E_FAIL;
    }
    a->swapchain = (uint64_t)(uintptr_t)c;
    log_line("Linux engine: swap chain on wsd window %s", "(memfd frames, WSD_PRESENT_REGION)");
    return D3DMTL_OK;
}

static uint32_t chain_resize(struct d3dmtl_swapchain_resize *a)
{
    struct chain *c = (struct chain *)(uintptr_t)a->swapchain;
    const uint32_t w = a->width ? a->width : c->width, h = a->height ? a->height : c->height; /* 0: keep */
    const uint32_t fmt = a->layer_format ? wsd_format(a->layer_format) : c->format;
    if (w == c->width && h == c->height && fmt == c->format) return D3DMTL_OK;
    drain(c);
    c->format = fmt;
    free_frames(c);
    c->width = w;
    c->height = h;
    return make_frames(c) ? D3DMTL_OK : D3DMTL_E_FAIL;
}

static uint32_t chain_destroy(struct d3dmtl_handle_arg *a)
{
    struct chain *c = (struct chain *)(uintptr_t)a->handle;
    struct wsd_present_region none;
    drain(c);
    memset(&none, 0, sizeof(none));
    none.present.window_id = c->window;
    p_send(WSD_PRESENT_REGION, &none, sizeof(none), -1);
    free_frames(c);
    pthread_mutex_lock(&lock);
    chains[c->index] = NULL;
    pthread_mutex_unlock(&lock);
    free(c);
    return D3DMTL_OK;
}

/* The present thread: waits for each queued frame's copy on the GPU, then hands the frame to wsd, in order. */
struct present_job {
    struct chain *c;
    struct frame *f;
    uint64_t queue, fence;
    int x, y;
    UINT w, h;
};
#define JOBS 8
static struct present_job jobs[JOBS];
static unsigned job_head, job_count;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;

static void send_frame(struct chain *c, struct frame *f, int x, int y, UINT w, UINT h);

static void *present_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        while (!job_count) pthread_cond_wait(&job_ready, &lock);
        struct present_job j = jobs[job_head];
        pthread_mutex_unlock(&lock);
        struct bridge_present w;
        memset(&w, 0, sizeof(w));
        w.op = 2;
        w.queue = j.queue;
        w.fence = j.fence;
        tessera_present_thunk(&w);
        send_frame(j.c, j.f, j.x, j.y, j.w, j.h);
        pthread_mutex_lock(&lock);
        job_head = (job_head + 1) % JOBS;
        job_count--;
        j.c->queued--;
        pthread_cond_broadcast(&released);
    }
    return NULL;
}

static int async_present(void)
{
    static int on = -1;
    if (on < 0) {
        pthread_t t;
        on = !getenv("TESSERA_LE_SYNC_PRESENT") && pthread_create(&t, NULL, present_thread, NULL) == 0;
        if (on) pthread_detach(t);
    }
    return on;
}

/* until the present thread sent this chain's frames (before its buffers change) */
static void drain(struct chain *c)
{
    pthread_mutex_lock(&lock);
    while (c->queued) pthread_cond_wait(&released, &lock);
    pthread_mutex_unlock(&lock);
}

static void stats(struct chain *c, uint64_t call_ns)
{
    static int on = -1;
    if (on < 0) on = getenv("TESSERA_LE_FPS") || getenv("TESSERA_LE_PROBE");
    if (!on) return;
    const uint64_t t = now_ns();
    if (!c->st_t0) { c->st_t0 = c->st_last = t; return; }
    if (t - c->st_last > c->st_worst) c->st_worst = t - c->st_last;
    c->st_last = t;
    c->st_n++;
    c->st_call += call_ns;
    if (t - c->st_t0 >= 5000000000ull) {
        char b[160];
        snprintf(b, sizeof(b), "%.1f (avg %.1f ms, worst %.1f ms; %.1f ms a frame in Present)",
                 c->st_n * 1e9 / (double)(t - c->st_t0), (t - c->st_t0) / 1e6 / (double)c->st_n, c->st_worst / 1e6,
                 c->st_call / 1e6 / (double)c->st_n);
        log_line("Linux engine: fps %s", b);
        c->st_t0 = t;
        c->st_n = c->st_worst = c->st_call = 0;
    }
}

static uint32_t chain_present(struct d3dmtl_swapchain_present *a)
{
    struct chain *c = (struct chain *)(uintptr_t)a->swapchain;
    struct frame *f = NULL;
    struct timespec until;
    int x, y;
    UINT w, h;
    const uint64_t t_in = now_ns();
    const int async = async_present();
    pace(c, a->sync_interval);
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 100 * 1000000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&lock);
    for (;;) {
        for (unsigned k = 0; k < BUFFERS && !f; k++) {
            struct frame *cand = &c->frames[(c->next + k) % BUFFERS];
            if (!cand->busy) { f = cand; c->next = (c->next + k + 1) % BUFFERS; }
        }
        if (f || pthread_cond_timedwait(&released, &lock, &until)) break;
    }
    if (!f) { /* wsd kept all three: reuse the oldest (after the present thread let go of it) */
        while (c->queued >= BUFFERS - 1) pthread_cond_wait(&released, &lock);
        f = &c->frames[c->next];
        c->next = (c->next + 1) % BUFFERS;
    }
    f->busy = 1;
    pthread_mutex_unlock(&lock);

    const uint64_t mtl_format = c->format == WSD_FMT_RGBA8 ? 70 : c->format == WSD_FMT_RGB10A2 ? 90 : 80;
    struct bridge_present p = { async ? 1 : 0, a->queue, a->texture, (uint64_t)(uintptr_t)f->mem, c->size, c->stride,
                                c->width, c->height, 0, mtl_format, 0 };
    tessera_present_thunk(&p);
    if (p.ret) return (uint32_t)p.ret;
    if (!p_client_rect(c->window, &x, &y, &w, &h)) { x = y = 0; w = c->width; h = c->height; }
    if (async) {
        pthread_mutex_lock(&lock);
        while (job_count == JOBS) pthread_cond_wait(&released, &lock);
        jobs[(job_head + job_count) % JOBS] = (struct present_job){ c, f, a->queue, p.fence, x, y, w, h };
        job_count++;
        c->queued++;
        pthread_cond_signal(&job_ready);
        pthread_mutex_unlock(&lock);
    } else
        send_frame(c, f, x, y, w, h);
    stats(c, now_ns() - t_in);
    return D3DMTL_OK;
}

/* hands a finished frame to wsd */
static void send_frame(struct chain *c, struct frame *f, int x, int y, UINT w, UINT h)
{
    struct timespec until;
    struct wsd_present_region r;
    memset(&r, 0, sizeof(r));
    r.present.window_id = c->window;
    r.present.buffer_id = f->id;
    r.present.serial = p_next_serial();
    pthread_mutex_lock(&lock);
    c->last_serial = r.present.serial;
    c->last_present_ns = now_ns();
    pthread_mutex_unlock(&lock);
    clock_gettime(CLOCK_MONOTONIC, &until);
    r.present.client_time_ns = (uint64_t)until.tv_sec * 1000000000ull + (uint64_t)until.tv_nsec;
    r.x = x; r.y = y; r.width = w; r.height = h;
    p_send(WSD_PRESENT_REGION, &r, sizeof(r), -1);
    if (++c->presents == 1) log_line("Linux engine: first frame presented %s", "through wsd");
    if (getenv("TESSERA_LE_PROBE") && access("/home/user/shot", F_OK) == 0) {
        /* touch <home>/shot: this frame, a quarter of its size, goes to <home>/frame-<n>.ppm */
        char name[64];
        snprintf(name, sizeof(name), "/home/user/frame-%llu.ppm", (unsigned long long)c->presents);
        unlink("/home/user/shot");
        FILE *o = fopen(name, "wb");
        if (o) {
            const int bgr = c->format == WSD_FMT_BGRA8;
            fprintf(o, "P6\n%u %u\n255\n", c->width / 4, c->height / 4);
            for (uint32_t y = 0; y < c->height / 4; y++)
                for (uint32_t x = 0; x < c->width / 4; x++) {
                    const uint8_t *q = (const uint8_t *)f->mem + (size_t)(y * 4) * c->stride + (size_t)(x * 4) * 4;
                    uint8_t rgb[3] = { bgr ? q[2] : q[0], q[1], bgr ? q[0] : q[2] };
                    fwrite(rgb, 1, 3, o);
                }
            fclose(o);
        }
    }
    if (getenv("TESSERA_LE_PROBE") && (c->presents <= 2 || c->presents % 120 == 0)) {
        /* what wsd got: the centre pixel (memory order) and the mean of a 16x16 grid, every 120th frame */
        char px[96];
        const uint8_t *m = f->mem, *mid = m + (size_t)(c->height / 2) * c->stride + (size_t)(c->width / 2) * 4;
        unsigned sum[3] = {0, 0, 0};
        for (unsigned gy = 0; gy < 16; gy++)
            for (unsigned gx = 0; gx < 16; gx++) {
                const uint8_t *q = m + (size_t)((2 * gy + 1) * c->height / 32) * c->stride + (size_t)((2 * gx + 1) * c->width / 32) * 4;
                sum[0] += q[0]; sum[1] += q[1]; sum[2] += q[2];
            }
        snprintf(px, sizeof(px), "%llu: centre %u %u %u, mean %u %u %u", (unsigned long long)c->presents, mid[0], mid[1],
                 mid[2], sum[0] / 256, sum[1] / 256, sum[2] / 256);
        log_line("Linux engine: frame %s", px);
    }
}


/* ------------------------------------------------------------- entries */

static NTSTATUS forward(uint32_t code, void *params)
{
    switch (code) {
    case D3DMTL_CALL_SWAPCHAIN_CREATE:
        if (((struct d3dmtl_swapchain_create *)params)->wsd_window) return (NTSTATUS)chain_create(params);
        break;
    case D3DMTL_CALL_SWAPCHAIN_RESIZE: return (NTSTATUS)chain_resize(params);
    case D3DMTL_CALL_SWAPCHAIN_PRESENT: return (NTSTATUS)chain_present(params);
    case D3DMTL_CALL_SWAPCHAIN_DESTROY: return (NTSTATUS)chain_destroy(params);
    case D3DMTL_CALL_BUFFER_CREATE: return (NTSTATUS)buffer_create(params);
    }
    return (NTSTATUS)host_call(code, params);
}

#define E(n) static NTSTATUS e##n(void *p) { return forward(n, p); }
E(0) E(1) E(2) E(3) E(4) E(5) E(6) E(7) E(8) E(9) E(10) E(11) E(12) E(13) E(14) E(15)
E(16) E(17) E(18) E(19) E(20) E(21) E(22) E(23) E(24) E(25) E(26) E(27) E(28) E(29) E(30) E(31)
E(32) E(33) E(34) E(35) E(36)
#undef E

__attribute__((visibility("default"))) const unixlib_entry_t __wine_unix_call_funcs[D3DMTL_CALL_COUNT] = {
    e0, e1, e2, e3, e4, e5, e6, e7, e8, e9, e10, e11, e12, e13, e14, e15,
    e16, e17, e18, e19, e20, e21, e22, e23, e24, e25, e26, e27, e28, e29, e30, e31,
    e32, e33, e34, e35, e36,
};
_Static_assert(D3DMTL_CALL_COUNT == 37, "update the entries when call codes change");
