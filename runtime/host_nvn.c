/* Host NVN driver: stands where the Switch's graphics driver (NVN) would.
 *
 * The game asks the driver for its entry points by name: first nvnBootstrapLoader("nvnDeviceGetProcAddress"),
 * then DeviceGetProcAddress(device, "<nvnFoo>") for each function. This intercepts nvnBootstrapLoader (the sdk
 * exports it, main imports it) so the game's NVN calls go here instead of the SDK's real driver (which routes to
 * nvdrv and null-derefs on this host).
 *
 * Provenance: mirrors repo_backup/NSD3Recomp/src/gfx/null/nvn_null.cpp. Return types come from the project's NVN
 * header (repo_backup/d2r-metal/dm/gfx/nvn/include/nvn.h); the ~470 scalar entry points are generated stubs
 * (runtime/host_nvn_gen.c: NVNboolean->1, float->0.0f, else 0). This file implements the ~30 that need real
 * behaviour: memory pools/buffers remember their storage (the game's own host memory is the "GPU address"),
 * events carry a value, presenting paces frames. Nothing draws — that is the Metal milestone.
 *
 * HADES_NVN_TRACE=1 logs every requested entry point. */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

typedef void (*NvnFn)(void);
extern void *hades_nvn_generated_lookup(const char *name);

static int nvn_trace(void) { return getenv("HADES_NVN_TRACE") != NULL; }

/* ---- state written into the game's opaque NVN structs (they are `char reserved[N]`) ---- */
typedef struct { void *memory; size_t size; } PoolState;            /* fits NVNmemoryPool(0x100)/Builder(0x40) */
typedef struct { PoolState *pool; ptrdiff_t offset; size_t size; } BufferState;  /* fits NVNbuffer(0x30)/Builder(0x40) */
typedef struct { uint32_t value; } EventState;                      /* fits NVNevent(0x40) */
typedef struct { uint64_t counter; uint64_t timestamp; } CounterData;

static uint64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }

/* ---- memory pools ---- */
static void pb_defaults(void *b) { PoolState *s = b; memset(s, 0, sizeof *s); }
static void pb_storage(void *b, void *mem, size_t size) { PoolState *s = b; s->memory = mem; s->size = size; }
static void *pb_memory(const void *b) { return ((const PoolState *)b)->memory; }
static size_t pb_size(const void *b) { return ((const PoolState *)b)->size; }
static int  pool_init(void *pool, const void *b) { *(PoolState *)pool = *(const PoolState *)b; return 1; }
static void *pool_map(const void *pool) { return ((const PoolState *)pool)->memory; }
static size_t pool_size(const void *pool) { return ((const PoolState *)pool)->size; }
static uint64_t pool_addr(const void *pool) { return (uint64_t)(uintptr_t)((const PoolState *)pool)->memory; }

/* ---- buffers ---- */
static void bb_defaults(void *b) { BufferState *s = b; memset(s, 0, sizeof *s); }
static void bb_storage(void *b, void *pool, ptrdiff_t offset, size_t size) { BufferState *s = b; s->pool = pool; s->offset = offset; s->size = size; }
static int  buf_init(void *buf, const void *b) { *(BufferState *)buf = *(const BufferState *)b; return 1; }
static void *buf_map(const void *buf) { const BufferState *s = buf; return s->pool ? (void *)((uint8_t *)s->pool->memory + s->offset) : NULL; }
static uint64_t buf_addr(const void *buf) { return (uint64_t)(uintptr_t)buf_map(buf); }
static void *buf_pool(const void *buf) { return ((const BufferState *)buf)->pool; }
static ptrdiff_t buf_offset(const void *buf) { return ((const BufferState *)buf)->offset; }
static size_t buf_size(const void *buf) { return ((const BufferState *)buf)->size; }

/* ---- events ---- */
static void event_apply(EventState *e, int mode, uint32_t value) {
    uint32_t old = __atomic_load_n(&e->value, __ATOMIC_RELAXED);
    uint32_t nv = mode == 0 ? value : mode == 1 ? old + value : old;
    __atomic_store_n(&e->value, nv, __ATOMIC_RELEASE);
}
static int  event_init(void *e, const void *b) { (void)b; ((EventState *)e)->value = 0; return 1; }
static uint32_t event_value(const void *e) { return __atomic_load_n(&((const EventState *)e)->value, __ATOMIC_ACQUIRE); }
static void event_signal(void *e, int mode, uint32_t value) { event_apply(e, mode, value); }
static void cb_signal_event(void *cb, const void *e, int mode, int location, int flags, uint32_t value) {
    (void)cb; (void)location; (void)flags; event_apply((EventState *)e, mode, value);
}

/* ---- counters / timestamps ---- */
static void cb_report_counter(void *cb, int type, uint64_t address) {
    (void)cb; (void)type;
    if (address) { CounterData *d = (CounterData *)(uintptr_t)address; d->timestamp = now_ns(); d->counter = 0; }
}
static uint64_t dev_ts(const void *dev, const void *data) { (void)dev; return ((const CounterData *)data)->timestamp; }
static uint64_t dev_now_ts(const void *dev) { (void)dev; return now_ns(); }

/* ---- presenting: nothing to show, pace frames at ~60/interval ---- */
static int g_interval = 1;
static void set_present_interval(void *w, int interval) { (void)w; g_interval = interval < 1 ? 1 : interval; }
static int acquire_window(void *w, void *sync, int *index) { (void)w; (void)sync; *index = 0; return 0; }
static int acquire_queue(void *q, void *w, int *index) { (void)q; (void)w; *index = 0; return 0; }
static unsigned long g_presents;
static void present_texture(void *q, void *w, int index) {
    (void)q; (void)w; (void)index;
    if (nvn_trace()) { if ((g_presents++ % 60) == 0) fprintf(stderr, "[nvn] present #%lu\n", g_presents); }
    long ns = 1000000000L / 60 * g_interval;
    struct timespec wait = { ns / 1000000000L, ns % 1000000000L };
    nanosleep(&wait, NULL);
}
static int program_set_shaders(void *program, int count, const void *shaders) { (void)program; (void)count; (void)shaders; return 1; }

/* ---- dispatch ---- */
static NvnFn nvn_device_get_proc_address(void *device, const char *name);
static NvnFn hades_nvn_bootstrap(const char *name);

typedef struct { const char *name; NvnFn fn; } NvnEntry;
static NvnFn nvn_lookup(const char *name) {
    static const NvnEntry overrides[] = {
        { "nvnDeviceGetProcAddress",                 (NvnFn)nvn_device_get_proc_address },
        { "nvnProgramSetShaders",                    (NvnFn)program_set_shaders },
        { "nvnMemoryPoolBuilderSetDefaults",         (NvnFn)pb_defaults },
        { "nvnMemoryPoolBuilderSetStorage",          (NvnFn)pb_storage },
        { "nvnMemoryPoolBuilderGetMemory",           (NvnFn)pb_memory },
        { "nvnMemoryPoolBuilderGetSize",             (NvnFn)pb_size },
        { "nvnMemoryPoolInitialize",                 (NvnFn)pool_init },
        { "nvnMemoryPoolMap",                        (NvnFn)pool_map },
        { "nvnMemoryPoolGetSize",                    (NvnFn)pool_size },
        { "nvnMemoryPoolGetBufferAddress",           (NvnFn)pool_addr },
        { "nvnBufferBuilderSetDefaults",             (NvnFn)bb_defaults },
        { "nvnBufferBuilderSetStorage",              (NvnFn)bb_storage },
        { "nvnBufferInitialize",                     (NvnFn)buf_init },
        { "nvnBufferMap",                            (NvnFn)buf_map },
        { "nvnBufferGetAddress",                     (NvnFn)buf_addr },
        { "nvnBufferGetMemoryPool",                  (NvnFn)buf_pool },
        { "nvnBufferGetMemoryOffset",                (NvnFn)buf_offset },
        { "nvnBufferGetSize",                        (NvnFn)buf_size },
        { "nvnEventInitialize",                      (NvnFn)event_init },
        { "nvnEventGetValue",                        (NvnFn)event_value },
        { "nvnEventSignal",                          (NvnFn)event_signal },
        { "nvnCommandBufferSignalEvent",             (NvnFn)cb_signal_event },
        { "nvnCommandBufferReportCounter",           (NvnFn)cb_report_counter },
        { "nvnDeviceGetTimestampInNanoseconds",      (NvnFn)dev_ts },
        { "nvnDeviceGetCurrentTimestampInNanoseconds", (NvnFn)dev_now_ts },
        { "nvnWindowSetPresentInterval",             (NvnFn)set_present_interval },
        { "nvnWindowAcquireTexture",                 (NvnFn)acquire_window },
        { "nvnQueueAcquireTexture",                  (NvnFn)acquire_queue },
        { "nvnQueuePresentTexture",                  (NvnFn)present_texture },
        { NULL, NULL },
    };
    for (const NvnEntry *e = overrides; e->name; e++) if (!strcmp(e->name, name)) return e->fn;
    void *g = hades_nvn_generated_lookup(name);
    if (g) return (NvnFn)g;
    return (NvnFn)event_value;   /* unknown: harmless 0-returning leaf */
}

static NvnFn nvn_device_get_proc_address(void *device, const char *name) {
    (void)device;
    if (nvn_trace()) fprintf(stderr, "[nvn] proc %s\n", name);
    return nvn_lookup(name);
}

static NvnFn hades_nvn_bootstrap(const char *name) {
    if (nvn_trace()) fprintf(stderr, "[nvn] boot %s\n", name);
    if (!strcmp(name, "nvnDeviceGetProcAddress")) return (NvnFn)nvn_device_get_proc_address;
    if (!strcmp(name, "nvnBootstrapLoader")) return (NvnFn)hades_nvn_bootstrap;
    return nvn_lookup(name);
}

void *nnvn_bootstrap_symbol(const char *name) {
    if (!strcmp(name, "nvnBootstrapLoader")) return (void *)hades_nvn_bootstrap;
    return NULL;
}
