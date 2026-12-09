/* Host gates: every rewritten svc / CNTPCT now enters here with the guest register file.
 *
 * The gate block's return address identifies the site (prepare_runtime.py's gate table); `arg`
 * is the svc number for svc sites and the destination register for counter reads. Unknown
 * system calls are printed with their arguments and the process stops, so the next missing
 * service is a log line rather than a silent crash.
 */
#include "runtime.h"
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <setjmp.h>
#include <time.h>
#include <unistd.h>

void runtime_thread_env_init(void);
const Module *runtime_modules(void);
unsigned runtime_module_count(void);
extern pthread_key_t runtime_keys[8];

static void describe_pc(uint64_t pc, char *out, size_t n) {
    const Module *mods = runtime_modules();
    for (unsigned i = 0; i < runtime_module_count(); i++) {
        uint64_t start = (uint64_t)(uintptr_t)mods[i].base;
        if (start && pc >= start && pc < start + mods[i].file_size) {
            snprintf(out, n, "%s+%#llx", mods[i].name, (unsigned long long)(pc - start));
            return;
        }
    }
    snprintf(out, n, "%#llx", (unsigned long long)pc);
}

static void *tlr_pointer(void) { return pthread_getspecific(runtime_keys[2]); }

/* Walk the guest frame-pointer chain (fp = x29) and describe each return address.
 * The guest runs in this process, so a plausible fp can be dereferenced directly. */
static void dump_guest_frames(uint64_t fp) {
    for (int n = 0; n < 20 && fp >= 0x100000000ull && fp < 0x8000000000ull && (fp & 7) == 0; n++) {
        uint64_t prev = *(uint64_t *)(uintptr_t)fp;
        uint64_t ra = *(uint64_t *)(uintptr_t)(fp + 8);
        char w[64];
        describe_pc(ra, w, sizeof w);
        fprintf(stderr, "[hades]   frame %d: %s\n", n, w);
        if (prev <= fp) break;
        fp = prev;
    }
}

/* Build a CMIF-over-HIPC response into the caller's TLS message buffer `b`, following the
 * public format: hipc header {type,counts} / {ndata|special}, an optional special section
 * carrying the moved handle, then the 16-byte CMIF header {='SFCO', 0, result, 0} at the
 * next 16-byte boundary, then the command's output data. `result` is always success here. */
static void hipc_reply(uint8_t *b, const void *data, unsigned data_bytes, uint32_t move_handle) {
    uint32_t out[0x100 / 4];
    memset(out, 0, sizeof out);
    unsigned special = move_handle != 0;
    uint32_t *p = out + 2;
    if (special) { *p++ = (0u << 1) | (1u << 5); *p++ = move_handle; }
    uint8_t *words = (uint8_t *)p;
    uint8_t *payload = (uint8_t *)out + ((((size_t)(words - (uint8_t *)out)) + 15) & ~(size_t)15);
    uint32_t h[4] = { 0x4f434653u, 0, 0, 0 };        /* 'SFCO', version, result=0, reserved */
    memcpy(payload, h, 16);
    if (data_bytes) memcpy(payload + 16, data, data_bytes);
    unsigned used = (unsigned)(payload - words) + 16 + data_bytes;
    unsigned nwords = (used + 16 + 3) / 4;            /* CMIF keeps alignment slack like libnx */
    out[0] = 0;
    out[1] = (nwords & 0x3ff) | (special ? (1u << 31) : 0);
    memcpy(b, out, 0x100);
}

/* Horizon 12+ "TIPC" messages (HIPC message type >= 16) carry the command in the type field
 * itself and have no CMIF header. Framing follows games/totk/runtime/ipc.c `respond()`: the
 * result word comes first in the payload, then the command's output data, and moved handles
 * ride in an optional special section. */
static void tipc_reply(uint8_t *b, const void *data, unsigned data_bytes, uint32_t move_handle) {
    uint32_t out[0x100 / 4];
    memset(out, 0, sizeof out);
    unsigned special = move_handle != 0;
    uint32_t *p = out + 2;
    if (special) { *p++ = (0u << 1) | (1u << 5); *p++ = move_handle; }
    uint8_t *words = (uint8_t *)p;
    uint8_t *payload = words;                      /* TIPC does not 16-byte align the payload */
    uint32_t result = 0;
    memcpy(payload, &result, 4);
    if (data_bytes) memcpy(payload + 4, data, data_bytes);
    unsigned used = (unsigned)(payload - words) + 4 + data_bytes;
    unsigned nwords = (used + 3) / 4;
    out[0] = 0;                                    /* response: type 0 */
    out[1] = (nwords & 0x3ff) | (special ? (1u << 31) : 0);
    memcpy(b, out, 0x100);
}

/* Where the command data starts in a TIPC request: skip the special section (flags, optional
 * pid, copied and moved handles) and any buffer descriptors. */
static uint8_t *tipc_data(uint8_t *b) {
    uint32_t *m = (uint32_t *)b;
    unsigned nx = (m[0] >> 16) & 0xf, na = (m[0] >> 20) & 0xf,
             nb = (m[0] >> 24) & 0xf, nw = (m[0] >> 28) & 0xf;
    uint32_t *p = m + 2;
    if (m[1] >> 31) {
        uint32_t h = *p++;
        unsigned ncopy = (h >> 1) & 0xf, nmove = (h >> 5) & 0xf;
        if (h & 1) p += 2;                         /* process id */
        p += ncopy + nmove;
    }
    p += nx * 2 + (na + nb + nw) * 3;
    return (uint8_t *)p;
}

static void ipc_dump_region(const char *label, uint8_t *b, unsigned size) {
    if (!b) { fprintf(stderr, "[ipc] %s: none\n", label); return; }
    fprintf(stderr, "[ipc] %s=%p strings:", label, (void *)b);
    for (unsigned off = 0; off + 2 < size; ) {
        if (b[off] >= 0x20 && b[off] < 0x7f) {
            unsigned start = off;
            while (off < size && b[off] >= 0x20 && b[off] < 0x7f) off++;
            if (off - start >= 2)
                fprintf(stderr, " [%03x]=\"%.*s\"", start, (int)(off - start), (const char *)(b + start));
        } else off++;
    }
    fprintf(stderr, "\n");
}

/* Sessions we hand out, by handle, so a service's commands can be recognised later.
 * Names come from sm:GetServiceHandle and are at most 8 characters. */
#define MAX_SERVICES 64
static struct { uint32_t handle; char name[9]; } service_names[MAX_SERVICES];
static unsigned service_name_count;

static void remember_service(uint32_t handle, const char *name) {
    if (service_name_count >= MAX_SERVICES) return;
    service_names[service_name_count].handle = handle;
    memcpy(service_names[service_name_count].name, name, 8);
    service_names[service_name_count].name[8] = 0;
    service_name_count++;
}

/* applet objects created by "get session" commands, by object id. Command ids and their
 * meaning come from libnx nx/source/services/applet.c (ISC): _appletCmdGetSession(&srv, &out, id)
 * is used for these ids and each returns one domain object. */
typedef struct { uint32_t id; const char *type; } AppletObject;
static AppletObject applet_objects[32];
static unsigned applet_object_count;
static uint32_t applet_proxy_id;        /* object returned by appletOE cmd 0 */

static void remember_applet_object(uint32_t id, const char *type) {
    if (applet_object_count < sizeof applet_objects / sizeof *applet_objects) {
        applet_objects[applet_object_count].id = id;
        applet_objects[applet_object_count].type = type;
        applet_object_count++;
    }
}

static const char *applet_object_type(uint32_t id) {
    for (unsigned i = 0; i < applet_object_count; i++)
        if (applet_objects[i].id == id) return applet_objects[i].type;
    return "?";
}

/* Ids passed to _appletCmdGetSession in libnx (all hand back one session object). */
static const char *applet_session_type(uint32_t cmd) {
    switch (cmd) {
    case 0:    return "ICommonStateGetter";
    case 1:    return "ISelfController";
    case 2:    return "IWindowController";
    case 3:    return "IAudioController";
    case 4:    return "IDisplayController";
    case 10:   return "IProcessWindingController";
    case 11:   return "ILibraryAppletCreator";
    case 20:   return "IFunctions";
    case 21:   return "IGlobalStateController";
    case 22:   return "IApplicationCreator";
    case 23:   return "IAppletCommonFunctions";
    case 1000: return "IDebugFunctions";
    default:   return NULL;
    }
}

static const char *service_name(uint32_t handle) {
    for (unsigned i = 0; i < service_name_count; i++)
        if (service_names[i].handle == handle) return service_names[i].name;
    return "?";
}

/* CMIF domain framing (libnx sf/cmif.h, ISC):
 *   request : CmifDomainInHeader {u8 type; u8 num_in_objects; u16 data_size;
 *                                 u32 object_id; u32 padding; u32 token;}
 *             then CmifInHeader {magic 'SFCI', version, command_id, token}
 *   response: CmifDomainOutHeader {u32 num_out_objects; u32 pad[3];}
 *             then CmifOutHeader {magic 'SFCO', version, result, token}
 * A domain call answered without the out-header is parsed as "num_out_objects = 'SFCO'",
 * which is exactly the 0x1A80A "InvalidCmifOutHeader" panic seen at the first appletOE calls. */
typedef struct { uint8_t type, num_in_objects; uint16_t data_size; uint32_t object_id, padding, token; } CmifDomainIn;
typedef struct { uint32_t num_out_objects, padding[3]; } CmifDomainOut;

/* Write a CMIF response in place: optional domain out-header, then SFCO, then data. */
static void cmif_write_objects_result(uint8_t *b, unsigned off, int domain, uint32_t result,
                                      const void *data, unsigned data_bytes,
                                      const uint32_t *objects, unsigned nobjects) {
    unsigned at = off;
    if (domain) {
        CmifDomainOut d = { nobjects, {0, 0, 0} };    /* num_out_objects */
        memcpy(b + at, &d, sizeof d);
        at += sizeof d;
    }
    uint32_t h[4] = { 0x4f434653u, 0, result, 0 };   /* SFCO, version 0, result, token 0 */
    memcpy(b + at, h, sizeof h);
    at += sizeof h;
    if (data_bytes) { memcpy(b + at, data, data_bytes); at += data_bytes; }
    for (unsigned i = 0; i < nobjects; i++) { memcpy(b + at, &objects[i], 4); at += 4; }
    unsigned room = 0x200 > at ? 0x200 - at : 0;
    if (room) memset(b + at, 0, room > 0x70 ? 0x70 : room);
}

static void cmif_write_objects(uint8_t *b, unsigned off, int domain, const void *data,
                               unsigned data_bytes, const uint32_t *objects, unsigned nobjects) {
    cmif_write_objects_result(b, off, domain, 0, data, data_bytes, objects, nobjects);
}

/* Domain reply that moves one handle (NVN/Horizon "get event" and "get session" answers): the
 * handle rides in the HIPC special section next to the echoed process id, and the payload keeps the
 * domain out-header the SDK's parser demands. Measured: answering a domain call with a plain
 * (non-domain) response returns 0x1A80A InvalidCmifOutHeader. */
static void cmif_reply_domain_handle(uint8_t *b, unsigned off, uint32_t handle) {
    uint32_t out[0x100 / 4];
    memset(out, 0, sizeof out);
    const uint32_t *m = (const uint32_t *)b;
    out[0] = m[0] & 0xffff;                       /* keep the request's type */
    uint32_t *p = out + 2;
    *p++ = 1u | (1u << 5);                        /* has_pid, no copies, one move */
    *p++ = m[3]; *p++ = m[4];                     /* process id, echoed */
    *p++ = handle;
    uint8_t *words = (uint8_t *)p;
    uint8_t *payload = (uint8_t *)out + off;      /* same boundary the request used */
    if (payload < words) payload = (uint8_t *)out + (((words - (uint8_t *)out) + 15) & ~(size_t)15);
    CmifDomainOut domain = { 0, {0, 0, 0} };
    memcpy(payload, &domain, sizeof domain);
    uint32_t h[4] = { 0x4f434653u, 0, 0, 0 };
    memcpy(payload + sizeof domain, h, sizeof h);
    unsigned used = (unsigned)(payload - words) + 16 + 16;
    unsigned nwords = (used + 16 + 3) / 4;
    out[1] = (nwords & 0x3ff) | (1u << 31);
    memcpy(b, out, 0x100);
}

static void cmif_write(uint8_t *b, unsigned off, int domain, uint32_t object_id,
                       const void *data, unsigned data_bytes) {
    (void)object_id;
    cmif_write_objects(b, off, domain, data, data_bytes, NULL, 0);
}

/* Offset of the CMIF message inside an HIPC request, computed from the header structure.
 * Scanning for the 'SFCI' magic is unreliable: the TLS buffer is reused, so a stale magic from
 * an earlier exchange can appear before the real message and its "command id" is then garbage. */
static unsigned cmif_start(const uint8_t *b) {
    /* First 16-byte boundary after the HIPC pointer/data block: where either a
     * CmifDomainInHeader (domain call) or a CmifInHeader (plain call) begins. */
    const uint32_t *m = (const uint32_t *)b;
    unsigned nx = (m[0] >> 16) & 0xf, na = (m[0] >> 20) & 0xf,
             nb = (m[0] >> 24) & 0xf, nw = (m[0] >> 28) & 0xf;
    const uint32_t *p = m + 2;
    if (m[1] >> 31) {
        uint32_t h = *p++;
        unsigned ncopy = (h >> 1) & 0xf, nmove = (h >> 5) & 0xf;
        if (h & 1) p += 2;                       /* process id */
        p += ncopy + nmove;
    }
    p += nx * 2 + (na + nb + nw) * 3;
    return (unsigned)(((const uint8_t *)p - b) + 15) & ~15u;
}

/* Decode a CMIF/HIPC request header the way libnx does, for debugging only. */
static void ipc_structure(const uint8_t *b) {
    const uint32_t *m = (const uint32_t *)b;
    unsigned nx = (m[0] >> 16) & 0xf, na = (m[0] >> 20) & 0xf,
             nb = (m[0] >> 24) & 0xf, nw = (m[0] >> 28) & 0xf;
    unsigned ndata = m[1] & 0x3ff, special = m[1] >> 31;
    const uint32_t *p = m + 2;
    unsigned has_pid = 0, ncopy = 0, nmove = 0;
    if (special) {
        uint32_t h = *p++;
        has_pid = h & 1; ncopy = (h >> 1) & 0xf; nmove = (h >> 5) & 0xf;
        if (has_pid) p += 2;
        p += ncopy + nmove;
    }
    const uint32_t *data = p;
    unsigned payload_off = (unsigned)(((const uint8_t *)data - b) + 15) & ~15u;
    fprintf(stderr, "[ipc] struct type=%u nx=%u na=%u nb=%u nw=%u ndata=%u special=%u pid=%u copy=%u move=%u data_off=%#x payload_off=%#x\n",
            m[0] & 0xffff, nx, na, nb, nw, ndata, special, has_pid, ncopy, nmove,
            (unsigned)((const uint8_t *)data - b), payload_off);
    fprintf(stderr, "[ipc] struct words:");
    for (unsigned i = 0; i < 12; i++) fprintf(stderr, " %08x", m[i]);
    fprintf(stderr, "\n");
}

static unsigned ipc_calls;

static void ipc_dump(uint64_t handle) {
    uint8_t *b = (uint8_t *)tlr_pointer();
    ipc_calls++;
    if (!b) { fprintf(stderr, "[ipc] no TLR\n"); return; }
    if (ipc_calls > 40) return;
    uint64_t *w = (uint64_t *)(b + 0x20);
    fprintf(stderr, "[ipc #%u] handle=%#llx hdr=%#llx %#llx %#llx %#llx\n", ipc_calls,
            (unsigned long long)handle, (unsigned long long)w[0], (unsigned long long)w[1],
            (unsigned long long)w[2], (unsigned long long)w[3]);
    for (unsigned k = 0; k < 8; k++)
        fprintf(stderr, "[ipc] key[%u]=%u void*=%p\n", k, (unsigned)runtime_keys[k],
                pthread_getspecific(runtime_keys[k]));
    ipc_dump_region("TLR", b, 0x200);
    if (getenv("HADES_IPCDUMP")) {
        for (unsigned off = 0; off < 0x80; off += 16) {
            fprintf(stderr, "[ipc] %03x:", off);
            for (unsigned i = 0; i < 16; i++) fprintf(stderr, " %02x", b[off + i]);
            fprintf(stderr, "  |");
            for (unsigned i = 0; i < 16; i++) { uint8_t c=b[off+i]; fputc(c>=0x20&&c<0x7f?c:'.',stderr);} 
            fprintf(stderr, "|\n");
        }
    }
}

typedef struct {
    uint64_t entry, arg, stack_top;
    int started;
    volatile int exited;
    pthread_t thread;
} GuestThread;

static GuestThread threads[64];
static int thread_next;
/* Join support: svcWaitSynchronization on a thread handle blocks here until the thread exits. */
static pthread_mutex_t exit_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t exit_cv = PTHREAD_COND_INITIALIZER;
/* One global mutex+cond pair backs the Horizon futex (svc 0x1a-0x1d) used by LightEvent. */
/* Per-address futex slots: unrelated mutex/key addresses must not serialize on one lock (that
 * caused cross-object deadlocks). Slot chosen by address bits. */
/* Horizon waits block on a condition variable and the signal paths (svc 0x35 / 0x1b / 0x1d)
 * broadcast it, so the timed wait below is only a safety net for a state change that lands with
 * no signal.  Polling it every 100-200 us made the ~10 asynchronous-loader waiters re-enter the
 * kernel (gettimeofday + psynch) continuously -- ~250% system CPU -- and serialised them on the
 * per-slot futex mutex.  A 1 ms safety net keeps them asleep while staying responsive. */
#define WAIT_SAFETY_NS 1000000L
#define FUTEX_SLOTS 256
static struct { pthread_mutex_t m; pthread_cond_t c; } futex_slot[FUTEX_SLOTS];
static pthread_once_t futex_once = PTHREAD_ONCE_INIT;
static void futex_slot_init(void) {
    for (int i = 0; i < FUTEX_SLOTS; i++) { pthread_mutex_init(&futex_slot[i].m, NULL); pthread_cond_init(&futex_slot[i].c, NULL); }
}
static __typeof__(futex_slot[0]) *futex_of(uintptr_t addr) {
    pthread_once(&futex_once, futex_slot_init);
    return &futex_slot[((addr >> 4) ^ (addr >> 13)) & (FUTEX_SLOTS - 1)];
}
/* macOS pthread_cond_timedwait takes an *absolute* CLOCK_REALTIME deadline.  Passing a bare
 * { 0, delay } is 1970 -- already past -- so it returns ETIMEDOUT at once and the caller's
 * re-check loop spins, hammering the kernel (gettimeofday + psynch) instead of sleeping.  Always
 * add the delay to the current real time. */
static void cond_wait_ns(pthread_cond_t *c, pthread_mutex_t *m, long ns) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += ns;
    while (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
    pthread_cond_timedwait(c, m, &ts);
}
static unsigned futex_trace_n;
static void futex_trace(const char *op, const void *addr, uint32_t value, uint32_t self) {
    if (!getenv("HADES_FUTEX_TRACE")) return;
    if (futex_trace_n >= 24) return;
    futex_trace_n++;
    fprintf(stderr, "[futex] %-7s addr=%p value=%#010x self=%#x\n", op, addr, value, self);
}

/* Process-wide-key condition variables (svc 0x1c/0x1d).  Mirrors NSD3Recomp's os_sync.cpp:
 * SignalProcessWideKey only *wakes* -- it does not touch the key word -- so a waiter cannot use
 * "key value changed" to detect a signal (that loses every wakeup; see PORT_STATUS 1.43).  Keep a
 * per-key *generation* keyed by the exact address instead: Signal bumps it and broadcasts; Wait
 * snapshots it *before* releasing the mutex (the signaller must hold that mutex to signal, so no
 * signal can slip in) and sleeps until it changes.  Exact-address keying (not a shared slot) avoids
 * conflating unrelated keys.  One global mutex serialises the table; each key has its own cond so a
 * signal on one key does not disturb waiters on another. */
#define KEY_TAB 512
struct KeyEntry { uintptr_t addr; uint64_t gen; pthread_cond_t cond; };
static struct KeyEntry key_tab[KEY_TAB];
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;
/* caller holds key_lock */
static struct KeyEntry *key_entry(uintptr_t addr) {
    unsigned i = (unsigned)((addr >> 4) * 2654435761u) & (KEY_TAB - 1);
    for (unsigned probe = 0; probe < 32; probe++) {
        struct KeyEntry *e = &key_tab[(i + probe) & (KEY_TAB - 1)];
        if (e->addr == addr) return e;
        if (e->addr == 0) {
            e->addr = addr; e->gen = 0;
            pthread_cond_init(&e->cond, NULL);
            return e;
        }
    }
    return &key_tab[i & (KEY_TAB - 1)];   /* table full: best effort */
}
/* Per-key wait/signal tally (HADES_SYNCLOG): answers "does this key have a producer?"  A key with
 * far more 0x1c waits than 0x1d signals means the signaller never runs (missing producer); a key
 * with balanced counts but a waiter that never resumes means the wakeup itself is broken. */
#define SYNC_TAB 4096
static struct { uintptr_t addr; unsigned waits, sigs; } sync_tab[SYNC_TAB];
static unsigned sync_total;
static void sync_tally(uintptr_t addr, int is_signal) {
    unsigned i = (unsigned)((addr >> 4) * 2654435761u) & (SYNC_TAB - 1);
    for (unsigned probe = 0; probe < 8; probe++) {
        unsigned j = (i + probe) & (SYNC_TAB - 1);
        if (sync_tab[j].addr == addr || sync_tab[j].addr == 0) {
            if (sync_tab[j].addr == 0) sync_tab[j].addr = addr;
            if (is_signal) sync_tab[j].sigs++; else sync_tab[j].waits++;
            if (is_signal && (++sync_total % 300) == 0) {
                fprintf(stderr, "[sync] tally after %u signals (waits!=signals):\n", sync_total);
                for (unsigned q = 0; q < SYNC_TAB; q++)
                    if (sync_tab[q].addr && sync_tab[q].waits != sync_tab[q].sigs)
                        fprintf(stderr, "   key=%#lx waits=%u sigs=%u\n",
                                (unsigned long)sync_tab[q].addr, sync_tab[q].waits, sync_tab[q].sigs);
            }
            return;
        }
    }
}
static __thread GuestThread *cur_thread;
/* ExitThread (svc 0x0a) leaves the guest/gate stacks by longjmp back to thread_main (on the pthread
 * stack), so the pthread exits normally and env_destroy can safely munmap the guest stack. */
static __thread jmp_buf thread_exit_jmp;
static __thread int thread_exit_armed;
static int port_next;
/* Horizon starts the process with a heap already set by the loader; the SDK asks GetInfo
 * (HeapRegionAddress/Size) for it and carves its unit heaps out of it. Without one it computes
 * addresses from 0 and CreateUnitHeap() gets a bogus pointer. */
#define HADES_HEAP_SIZE 0x80000000ull
static uint64_t heap_base, heap_size = HADES_HEAP_SIZE;
static uint64_t g_gate_ret;
/* The SDK carves heaps out of the "alias region" (GetInfo 0x02/0x03) via MapMemory; the region
 * must be real, usable memory here, because MapMemory is a no-op on this host. */
#define HADES_ALIAS_SIZE 0x100000000ull
static uint64_t alias_base, alias_size = HADES_ALIAS_SIZE;
/* Aliased thread stacks are allocated from the "stack region" (GetInfo 0x0E/0x0F); a thread stack
 * plus two 16 KiB guards must fit, so give it real host memory the SDK can hand out. */
#define HADES_STACK_SIZE 0x40000000ull
static uint64_t stack_base, stack_size = HADES_STACK_SIZE;

void runtime_memory_init(void) {
    if (heap_base) return;
    void *p = mmap(NULL, HADES_HEAP_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED) heap_base = (uint64_t)(uintptr_t)p;
    void *a = mmap(NULL, HADES_ALIAS_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (a != MAP_FAILED) alias_base = (uint64_t)(uintptr_t)a;
    void *s = mmap(NULL, HADES_STACK_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (s != MAP_FAILED) stack_base = (uint64_t)(uintptr_t)s;
    fprintf(stderr, "[hades] app heap %#llx (%llu MiB), alias %#llx (%llu MiB), stack %#llx (%llu MiB)\n",
            (unsigned long long)heap_base, (unsigned long long)(HADES_HEAP_SIZE >> 20),
            (unsigned long long)alias_base, (unsigned long long)(HADES_ALIAS_SIZE >> 20),
            (unsigned long long)stack_base, (unsigned long long)(HADES_STACK_SIZE >> 20));
}

static void fail(const char *what, uint64_t value) {
    fprintf(stderr, "[hades] FAIL: %s (%#llx)\n", what, (unsigned long long)value);
    exit(3);
}

static uint64_t ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 19200000ull + (uint64_t)ts.tv_nsec * 192 / 10;
}

static void *thread_main(void *p) {
    GuestThread *t = p;
    cur_thread = t;
    extern void hades_run_on_stack(void *sp, void (*fn)(void *), void *arg);
    if (getenv("HADES_THREADS")) fprintf(stderr, "[hades] thread start entry=%#llx arg=%#llx stack=%#llx\n",
                                         (unsigned long long)t->entry, (unsigned long long)t->arg, (unsigned long long)t->stack_top);
    runtime_thread_env_init();
    /* Run the guest on a large stack: the SDK's MapMemory thread stack (32-256 KiB) overflows for
     * Hades's loader threads. The SDK's region still holds the thread's fn pointer (read by the
     * trampoline at stack_top-0x20); only sp changes. */
    extern void *runtime_thread_guest_stack(void);
    void *gsp = runtime_thread_guest_stack();
    if (!gsp) gsp = (void *)(uintptr_t)t->stack_top;
    if (setjmp(thread_exit_jmp) == 0) {
        thread_exit_armed = 1;
        if (gsp) hades_run_on_stack(gsp, (void (*)(void *))(uintptr_t)t->entry, (void *)(uintptr_t)t->arg);
        else ((void (*)(uint64_t))(uintptr_t)t->entry)(t->arg);
    }
    /* exit via svcExitThread longjmp: back on the pthread stack */
    thread_exit_armed = 0;
    pthread_mutex_lock(&exit_lock);
    t->exited = 1;
    pthread_cond_broadcast(&exit_cv);
    pthread_mutex_unlock(&exit_lock);
    return NULL;
}

static void svc_trace(uint64_t number, const uint64_t *r) {
    if (!getenv("HADES_QUIET"))
        fprintf(stderr, "[svc] %#llx x0=%#llx x1=%#llx x2=%#llx x3=%#llx\n", (unsigned long long)number,
                (unsigned long long)r[0], (unsigned long long)r[1], (unsigned long long)r[2], (unsigned long long)r[3]);
}

/* ---- HADES_PROBE: host-side inspection of the game's own loader state ----------------
 * Guest modules are mapped at their guest addresses inside this process, so the game's
 * data structures can be read from a host thread.  This watches the CPK reader queue that
 * nnMain blocks on (main+0x1818370, built by the async loader in main+0x425e..-0x4295..):
 *   +0x20 -> queue manager A, A+0x10 LightLock, A+0x30 LightEvent, A+0x40 list head
 *   reader +0x20 = next, reader +0x08 = LightEvent nnMain waits on, +0x28 = sub reader
 * It also reports how many guest threads were started/exited.  Debug aid only. */
static void probe_dump(void) {
    uint8_t *main_base = runtime_module_base("main");
    uint64_t t = ticks() / 19200;   /* ms */
    if (!main_base) return;
    uint64_t g = (uint64_t)(uintptr_t)(main_base + 0x1818370);
    uint64_t a = *(uint64_t *)(uintptr_t)(g + 0x20);
    fprintf(stderr, "[probe %6llums] queue_mgr=%#llx ", (unsigned long long)t, (unsigned long long)a);
    if (a) {
        uint64_t head = *(uint64_t *)(uintptr_t)(a + 0x40);
        uint32_t ev = *(uint32_t *)(uintptr_t)(a + 0x30);
        unsigned n = 0, dangling = 0;
        for (uint64_t p = head; p && n < 64; n++) {
            uint64_t next = 0;
            if (p >= 0x100000000ull && p < 0x8000000000ull && (p & 7) == 0)
                next = *(uint64_t *)(uintptr_t)(p + 0x20);
            else { dangling++; break; }
            p = next;
        }
        fprintf(stderr, "head=%#llx entries=%u%s ev+0x30=%u ", (unsigned long long)head, n,
                dangling ? "(bad next)" : "", ev);
    }
    unsigned started = 0, exited = 0;
    for (int i = 0; i < thread_next; i++) { started += threads[i].started; exited += threads[i].exited; }
    fprintf(stderr, "threads=%d/%d exited=%u\n", started, thread_next, exited);
}

static void *probe_main(void *p) {
    (void)p;
    for (;;) {
        struct timespec ts = { 0, 500000000 };
        nanosleep(&ts, NULL);
        probe_dump();
    }
    return NULL;
}

void runtime_probe_start(void) {
    if (!getenv("HADES_PROBE")) return;
    pthread_t t;
    pthread_create(&t, NULL, probe_main, NULL);
    pthread_detach(t);
}

static uint64_t svc_call(uint64_t number, uint64_t *r) {
    svc_trace(number, r);
    switch (number) {
    case 0x01: {                                  /* SetHeapSize(size, &addr) */
        if (!heap_base || r[0] > heap_size) {
            void *p = mmap(NULL, r[0], PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            if (p == MAP_FAILED) return 0xfffffffffffff001ull;
            heap_base = (uint64_t)(uintptr_t)p;
        }
        heap_size = r[0];
        *(uint64_t *)(uintptr_t)r[1] = heap_base;
        return 0;
    }
    case 0x04: {                                  /* MapMemory(dst, src, size): back the alias stack */
        uint64_t dst = r[0], src = r[1], size = r[2];
        if (!size) return 0;
        void *m = mmap((void *)(uintptr_t)dst, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (m == MAP_FAILED) return 0xfffffffffffff001ull;
        /* "src" is the backing the SDK wrote the thread's initial stack into; copy it so the thread
         * starts with the right data. Only when src is in our own alias mapping (never fault). */
        if (src && alias_base && src >= alias_base && src + size <= alias_base + alias_size)
            memcpy(m, (const void *)(uintptr_t)src, size);
        return 0;
    }
    case 0x05:                                    /* UnmapMemory(dst, size) */
        if (r[1]) munmap((void *)(uintptr_t)r[0], r[1]);
        return 0;
    /* LightEvent (this SDK implements it with svc 0x34 wait / 0x35 signal, keyed by the event
     * struct in guest memory: u32 state at [+0]: 0 idle, 1 waiting, 2 signalled). */
    case 0x34: {                                  /* WaitLightEventImpl(event, 2, 1, timeout) */
        volatile uint32_t *st = (volatile uint32_t *)(uintptr_t)r[0];
        if (getenv("HADES_LIGHTLOG") && st) {
            char w0[64] = "", w1[64] = "", w2[64] = "";
            uint64_t fp = r[29];
            if (fp >= 0x100000000ull && fp < 0x8000000000ull) {
                describe_pc(*(uint64_t *)fp ? *(uint64_t *)(fp + 8) : 0, w0, sizeof w0);
                uint64_t fp1 = *(uint64_t *)fp;
                if (fp1 >= 0x100000000ull && fp1 < 0x8000000000ull) {
                    describe_pc(*(uint64_t *)(fp1 + 8), w1, sizeof w1);
                    uint64_t fp2 = *(uint64_t *)fp1;
                    if (fp2 >= 0x100000000ull && fp2 < 0x8000000000ull) describe_pc(*(uint64_t *)(fp2 + 8), w2, sizeof w2);
                }
            }
            fprintf(stderr, "[light] wait %p state=%u tid=%p caller=%s <- %s <- %s\n",
                    (void *)st, *st, (void *)pthread_self(), w0, w1, w2);
        }
        __typeof__(futex_slot[0]) *f = futex_of((uintptr_t)st);
        pthread_mutex_lock(&f->m);
        for (int i = 0; st && *st != 2 && i < 40000; i++) {   /* block until signalled, cap ~40 s */
            cond_wait_ns(&f->c, &f->m, WAIT_SAFETY_NS);
        }
        pthread_mutex_unlock(&f->m);
        return 0xfa01;   /* "re-check": the SDK re-reads state (2 -> consumes) or loops */
    }
    case 0x35: {                                  /* SignalLightEventImpl(event)'s kernel part */
        volatile uint32_t *st = (volatile uint32_t *)(uintptr_t)r[0];
        /* The kernel half does two things: mark the event signalled and wake the waiter.
         * nn::os::detail::SignalLightEventImpl (sdk+0xaa5e0) loops until *event reads as 2, and
         * the waiter (WaitLightEventImpl, sdk+0xaa780) consumes 2 -> 0.  Only waking the thread
         * left *event == 1 ("a waiter is sleeping") for ever: the signaller returned as if the
         * signal had been delivered and the waiter never resumed.  That was the deadlock that
         * froze the game's asynchronous loader (nnMain waiting on a CPK reader while the I/O
         * thread slept on its own event). */
        uint32_t prior = st ? *st : 0;
        if (st) *st = 2;                          /* signalled */
        __typeof__(futex_slot[0]) *f = futex_of((uintptr_t)r[0]);
        pthread_mutex_lock(&f->m);
        pthread_cond_broadcast(&f->c);
        pthread_mutex_unlock(&f->m);
        if (getenv("HADES_LIGHTLOG"))
            fprintf(stderr, "[light] signal %p prior=%u now=%u want=%#llx\n", (void *)st, prior,
                    st ? *st : 0, (unsigned long long)r[1]);
        return 0;
    }
    case 0x11: case 0x12: case 0x13: case 0x14: {  /* CreateEvent / shared memory etc. (HADES_SYNCLOG counters) */
        if (getenv("HADES_SYNCLOG")) {
            static unsigned ev[4];
            unsigned idx = (unsigned)(number - 0x11);
            if ((ev[idx]++ % 20) == 0)
                fprintf(stderr, "[sync] svc %#llx (event/shared) #%u\n", (unsigned long long)number, ev[idx]);
        }
        return 0;
    }
    case 0x02: case 0x03:                          /* SetMemoryPermission / SetMemoryAttribute */
    case 0x15: case 0x16: case 0x17:             /* transfer memory, close handle, reset signal */
    case 0x19: case 0x20: case 0x22: case 0x23:  /* cancel, light request, user-buffer requests */
    case 0x28:                                    /* legacy thread/process query */
        return 0;
    /* Horizon futex (LightEvent/condvar): one global mutex+cond is enough and cannot deadlock. */
        case 0x1a: {                                  /* ArbitrateLock(handle, u32* mutex, self) */
        uint32_t *m = (uint32_t *)(uintptr_t)r[1];
        uint32_t self = (uint32_t)r[2];
        __typeof__(futex_slot[0]) *f = futex_of((uintptr_t)m);
        static unsigned lock_calls;
        unsigned call = lock_calls++;
        pthread_mutex_lock(&f->m);
        unsigned seen = m ? *m : 0;
        futex_trace("lock", m, seen, self);
        if (call == 0 && getenv("HADES_FUTEX_TRACE")) {
            char cw[64];
            describe_pc(r[30], cw, sizeof cw);
            fprintf(stderr, "[hades] ArbitrateLock caller=%s handle=%#x near=%#x %#x %#x %#x\n",
                    cw, (unsigned)r[0], m ? m[-2] : 0, m ? m[-1] : 0, m ? m[0] : 0, m ? m[1] : 0);
            dump_guest_frames(r[29]);
        }
        if (call < 8 && seen) {
            fprintf(stderr, "[hades] ArbitrateLock #%u: mutex %p already %#x (self %#x, handle %#x)\n",
                    call, (void *)m, seen, self, (unsigned)r[0]);
        }
        unsigned waited_ms = 0;
        const char *limit_env = getenv("HADES_LOCK_TIMEOUT_MS");
        unsigned limit_ms = limit_env ? (unsigned)strtoul(limit_env, NULL, 0) : 2000u;
        while (m && *m != 0) {
            cond_wait_ns(&f->c, &f->m, WAIT_SAFETY_NS);
            if (++waited_ms >= limit_ms) {
                /* A mutex this guest never released (or released without svc 0x1b) would hang the
                 * whole process. Report it once and take the lock so the run continues. */
                fprintf(stderr, "[hades] ArbitrateLock: mutex %p stayed %#x for %u ms "
                        "(self %#x, handle %#x); taking it\n",
                        (void *)m, *m, waited_ms, self, (unsigned)r[0]);
                break;
            }
        }
        if (m) *m = self;
        pthread_mutex_unlock(&f->m);
        return 0;
    }
    case 0x1b: {                                  /* ArbitrateUnlock(u32* mutex) */
        uint32_t *m = (uint32_t *)(uintptr_t)r[0];
        __typeof__(futex_slot[0]) *f = futex_of((uintptr_t)m);
        futex_trace("unlock", m, m ? *m : 0, 0);
        pthread_mutex_lock(&f->m);
        if (m) *m = 0;
        pthread_cond_broadcast(&f->c);
        pthread_mutex_unlock(&f->m);
        return 0;
    }
    case 0x1c: {                                  /* WaitProcessWideKeyAtomic(mutex, key, self, timeout) */
        uint32_t *m = (uint32_t *)(uintptr_t)r[0];
        uint32_t self = (uint32_t)r[2];
        __typeof__(futex_slot[0]) *fm = futex_of((uintptr_t)m);
        futex_trace("wait", m, m ? *m : 0, self);
        if (getenv("HADES_SYNCLOG")) sync_tally((uintptr_t)r[1], 0);
        pthread_mutex_lock(&key_lock);
        struct KeyEntry *e = key_entry((uintptr_t)r[1]);
        uint64_t snap = e->gen;
        pthread_mutex_unlock(&key_lock);
        /* release the mutex and wake any ArbitrateLock waiter on it */
        pthread_mutex_lock(&fm->m);
        if (m) *m = 0;
        pthread_cond_broadcast(&fm->c);
        pthread_mutex_unlock(&fm->m);
        /* block until signalled on this key (gen bump) or the safety cap elapses */
        pthread_mutex_lock(&key_lock);
        for (int i = 0; i < 40000 && e->gen == snap; i++) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += WAIT_SAFETY_NS; while (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
            pthread_cond_timedwait(&e->cond, &key_lock, &ts);
        }
        pthread_mutex_unlock(&key_lock);
        /* re-acquire the mutex (same contention logic as ArbitrateLock) */
        pthread_mutex_lock(&fm->m);
        while (m && *m != 0) cond_wait_ns(&fm->c, &fm->m, WAIT_SAFETY_NS);
        if (m) *m = self;
        pthread_mutex_unlock(&fm->m);
        return 0;
    }
    case 0x1d: {                                  /* SignalProcessWideKey(u32* key, count) */
        futex_trace("signal", (void *)(uintptr_t)r[0], 0, (uint32_t)r[1]);
        (void)r[1];
        if (getenv("HADES_SYNCLOG")) sync_tally((uintptr_t)r[0], 1);
        pthread_mutex_lock(&key_lock);
        struct KeyEntry *e = key_entry((uintptr_t)r[0]);
        e->gen++;
        pthread_cond_broadcast(&e->cond);
        pthread_mutex_unlock(&key_lock);
        return 0;
    }
    case 0x06: {                                  /* QueryMemory(MemoryInfo *out, addr) */
        uint64_t *out = (uint64_t *)(uintptr_t)r[0];
        /* This SDK's QueryMemory wrapper passes the address in x2 (x0 = out struct, x1 = scratch). */
        uint64_t addr = r[2];
        memset(out, 0, 0x28);
        out[0] = addr & ~0xfffull;                /* base */
        /* The alias-stack / ASLR allocators use QueryMemory to find FREE (unmapped) pages inside
         * their region and check that a whole span fits: the reported size must be the free run from
         * addr to the region end, not just one page. */
        int freespace = stack_base && addr >= stack_base && addr < stack_base + stack_size;
        out[1] = freespace ? (stack_base + stack_size - out[0]) : 0x1000;  /* size */
        *(uint32_t *)((uint8_t *)out + 0x10) = freespace ? 0 : 3; /* state: 0=unmapped, 3=mapped */
        *(uint32_t *)((uint8_t *)out + 0x20) = 3; /* permission: read/write */
        return 0;
    }
    case 0x07:
        fprintf(stderr, "[hades] guest requested process exit\n");
        exit(0);
    case 0x08: {                                  /* CreateThread(&handle, entry, arg, stack, prio) */
        if (thread_next >= (int)(sizeof threads / sizeof *threads)) fail("thread table full", 0);
        GuestThread *t = &threads[thread_next++];
        t->entry = r[1]; t->arg = r[2]; t->stack_top = r[3];
        uint32_t h = 0x201u + (uint32_t)(thread_next - 1);
        *(uint32_t *)(uintptr_t)r[0] = h;
        r[1] = h;   /* this SDK's wrapper stores x1 to the out pointer (same as GetInfo) */
        return 0;
    }
    case 0x09: {                                  /* StartThread(handle) */
        uint32_t handle = (uint32_t)r[0];
        if (handle < 0x201 || handle > 0x200u + (uint32_t)thread_next) return 0;
        GuestThread *t = &threads[handle - 0x201];
        if (!t->started) {
            t->started = 1;
            if (pthread_create(&t->thread, NULL, thread_main, t) != 0) fail("pthread_create", handle);
        }
        return 0;
    }
    case 0x0a:
        if (cur_thread) {
            pthread_mutex_lock(&exit_lock);
            cur_thread->exited = 1;
            pthread_cond_broadcast(&exit_cv);
            pthread_mutex_unlock(&exit_lock);
        }
        if (thread_exit_armed) longjmp(thread_exit_jmp, 1);   /* back to thread_main, off the guest stack */
        pthread_exit(NULL);
    case 0x0b: {                                  /* SleepThread(ns) */
        int64_t ns = (int64_t)r[0];
        if (ns < 0) { sched_yield(); return 0; }
        struct timespec ts = { .tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000 };
        nanosleep(&ts, NULL);
        return 0;
    }
    case 0x0c:
        *(int32_t *)(uintptr_t)r[0] = 44;
        return 0;
    case 0x0d: case 0x0f:
        return 0;
    case 0x0e:                                    /* GetThreadCoreMask(&mask, &core, handle) */
        *(uint64_t *)(uintptr_t)r[0] = 7;
        *(int32_t *)(uintptr_t)r[1] = 0;
        return 0;
    case 0x10:
        return 0;
    case 0x18: {                                  /* WaitSynchronization on a thread/handle */
        /* This SDK's wrapper passes x0 = &result, x1 = &handle (num=1, timeout=-1) and stores the
         * svc's x1 back to [x0]. Read the handle from the pointer when x1 is an address. */
        uint64_t hv = r[1];
        uint32_t handle = 0;
        if (hv >= 0x10000 && hv < 0x8000000000ull) handle = *(uint32_t *)(uintptr_t)hv;
        else handle = (uint32_t)hv;
        if (handle >= 0x201u && handle <= 0x200u + (uint32_t)thread_next) {
            GuestThread *t = &threads[handle - 0x201];
            pthread_mutex_lock(&exit_lock);
            for (int i = 0; i < 30000 && !t->exited; i++) {   /* <=30 s, never hang forever */
                cond_wait_ns(&exit_cv, &exit_lock, WAIT_SAFETY_NS);
            }
            pthread_mutex_unlock(&exit_lock);
        } else {
            /* Light event / unknown handle: give the worker thread a chance to make progress. */
            if (getenv("HADES_SYNCLOG")) {
                static unsigned other;
                if ((other++ % 20) == 0) {
                    char w0[64] = "", w1[64] = "", w2[64] = "";
                    uint64_t fp = r[29];
                    if (fp >= 0x100000000ull && fp < 0x8000000000ull) {
                        describe_pc(*(uint64_t *)fp ? *(uint64_t *)(fp + 8) : 0, w0, sizeof w0);
                        uint64_t fp1 = *(uint64_t *)fp;
                        if (fp1 >= 0x100000000ull && fp1 < 0x8000000000ull) {
                            describe_pc(*(uint64_t *)(fp1 + 8), w1, sizeof w1);
                            uint64_t fp2 = *(uint64_t *)fp1;
                            if (fp2 >= 0x100000000ull && fp2 < 0x8000000000ull) describe_pc(*(uint64_t *)(fp2 + 8), w2, sizeof w2);
                        }
                    }
                    fprintf(stderr, "[sync] wait18 other handle=%#x cnt=%#llx to=%#llx caller=%s <- %s <- %s #%u\n",
                            handle, (unsigned long long)r[2], (unsigned long long)r[3], w0, w1, w2, other);
                }
            }
            struct timespec ts = { 0, 20000 };
            nanosleep(&ts, NULL);
        }
        r[1] = 0;   /* result 0 (success) -> stored to [x0] by the wrapper */
        return 0;
    }
    case 0x1e:
        return ticks();
    case 0x1f: {                                  /* ConnectToNamedPort(&handle, name) */
        const char *name = (const char *)(uintptr_t)r[1];
        fprintf(stderr, "[hades] connect %s\n", name ? name : "?");
        /* This SDK's wrapper stores w1 to the out pointer itself, so the handle travels in x1. */
        r[1] = 0x300u + (uint64_t)port_next++;
        return 0;
    }
    case 0x21: {                                  /* SendSyncRequest(handle) */
        ipc_dump(r[0]);
        {   /* First calls on a real service: show who issues them (SDK client function). */
            static unsigned traced;
            if (getenv("HADES_IPCVERBOSE") && r[0] != 0x300 && traced < 3) {
                traced++;
                fprintf(stderr, "[hades] first IPC on handle %#llx from:\n", (unsigned long long)r[0]);
                dump_guest_frames(r[29]);
            }
        }
        uint8_t *b = (uint8_t *)tlr_pointer();
        if (b) {
            if (getenv("HADES_IPCVERBOSE") && r[0] != 0x300) ipc_structure(b);
            static uint32_t next_service = 0x400;
            static uint32_t next_object_id = 1;
            uint32_t type = *(uint32_t *)b & 0xffff;
            if (type >= 16) {                            /* TIPC: command in the type field */
                uint32_t cmd = type - 16;
                uint8_t *data = tipc_data(b);
                if (r[0] == 0x300) {                     /* sm: */
                    if (cmd == 1) {                      /* GetServiceHandle(name) */
                        char name[9] = {0};
                        memcpy(name, data, 8);
                        uint32_t h = next_service++;
                        remember_service(h, name);
                        fprintf(stderr, "[hades] tipc GetService \"%.8s\" -> handle %#x\n", name, h);
                        tipc_reply(b, NULL, 0, h);
                    } else {                             /* Initialize / RegisterClient */
                        fprintf(stderr, "[hades] tipc sm cmd %u -> success\n", cmd);
                        tipc_reply(b, NULL, 0, 0);
                    }
                } else {                                 /* service session */
                    fprintf(stderr, "[hades] tipc handle=%#llx cmd=%u d0=%08x d1=%08x\n",
                            (unsigned long long)r[0], cmd,
                            *(uint32_t *)data, *(uint32_t *)(data + 4));
                    tipc_reply(b, NULL, 0, 0);
                }
                return 0;
            }
            unsigned off = cmif_start(b);
            if (off + 0x20 <= 0x200 &&
                (*(uint32_t *)(b + off) == 0x49434653u || *(uint32_t *)(b + off + 0x10) == 0x49434653u)) {
                uint32_t cmd = *(uint32_t *)(b + off + 8);
                if (r[0] == 0x300) {                        /* sm: service manager */
                    if (cmd == 1) {                         /* GetService(name) -> move a new session handle */
                        char name[13] = {0};
                        for (unsigned k = 0; k < 8; k++) name[k] = (char)b[off + 0x10 + k];
                        uint32_t h = next_service++;
                        remember_service(h, name);
                        fprintf(stderr, "[hades] GetService \"%.8s\" -> handle %#x\n", name, h);
                        hipc_reply(b, NULL, 0, h);          /* real HIPC framing, one moved handle */
                    } else {                                /* RegisterClient etc. */
                        hipc_reply(b, NULL, 0, 0);
                    }
                } else {
                    const char *svc = service_name((uint32_t)r[0]);
                    unsigned hipc_type = *(uint32_t *)b & 0xffff;
                    /* Domain request: CmifDomainInHeader at `off`, CMIF in-header 16 bytes later. */
                    int domain = 0;
                    uint32_t object_id = 0;
                    unsigned hdr_off = off;
                    if (off + 0x20 <= 0x200) {
                        CmifDomainIn d;
                        memcpy(&d, b + off, sizeof d);
                        if (d.type == 1 && d.data_size >= 0x10 &&
                            *(uint32_t *)(b + off + 0x10) == 0x49434653u) {
                            domain = 1;
                            object_id = d.object_id;
                            hdr_off = off + 0x10;
                        }
                    }
                    uint32_t cmd = *(uint32_t *)(b + hdr_off + 8);
                    uint32_t token = *(uint32_t *)(b + hdr_off + 12);
                    if (getenv("HADES_IPCVERBOSE"))
                        fprintf(stderr, "[hades] cmif %s cmd=%u obj=%u tok=%u type=%u payload=%#x%s\n",
                                svc, cmd, object_id, token, hipc_type, off, domain ? " domain" : "");
                    if (hipc_type == 5 || hipc_type == 7) {
                        /* CMIF control commands (libnx sf/cmif.h). */
                        switch (cmd) {
                        case 0: {                                   /* ConvertCurrentObjectToDomain */
                            uint32_t id = 1;
                            cmif_write(b, off, 0, 0, &id, 4);
                            if (getenv("HADES_IPCVERBOSE"))
                                fprintf(stderr, "[hades] %s control: convert to domain -> object 1\n", svc);
                            break;
                        }
                        case 4: {                                   /* QueryPointerBufferSize */
                            uint32_t size = 0x1000;
                            cmif_write(b, off, 0, 0, &size, 4);
                            break;
                        }
                        case 2: case 3: {                           /* CloneCurrentObject(Ex) */
                            uint32_t h = next_service++;
                            remember_service(h, svc);
                            if (getenv("HADES_IPCVERBOSE"))
                                fprintf(stderr, "[hades] %s control: clone -> handle %#x\n", svc, h);
                            hipc_reply(b, NULL, 0, h);
                            break;
                        }
                        default:
                            cmif_write(b, off, 0, 0, NULL, 0);
                            break;
                        }
                    } else if (domain) {
                        /* Some commands hand back a sub-session as a *domain object*: libnx's
                         * _appletGetSessionProxy asks with .out_num_objects = 1, so the object id
                         * must sit after the CMIF out-header. */
                        /* Only the application proxy hands out the interface sessions (libnx:
                         * _appletCmdGetSession(&g_appletProxySession, ...)). On the interfaces
                         * themselves the same ids mean different commands. */
                        /* The root object (id 1, created by ConvertCurrentObjectToDomain) is the
                         * proxy until the first session object has been handed out. */
                        int on_proxy = (object_id == applet_proxy_id) ||
                                       (applet_proxy_id == 0 && object_id == 1);
                        const char *type = on_proxy ? applet_session_type(cmd) : NULL;
                        const char *obj_type = applet_object_type(object_id);
                        if (type != NULL) {
                            uint32_t id = next_object_id++;
                            if (object_id == 1 && !applet_proxy_id && !strcmp(svc, "appletOE")) {
                                applet_proxy_id = id;
                                remember_applet_object(id, "IApplicationProxy");
                                cmif_write_objects(b, off, 1, NULL, 0, &id, 1);
                                if (getenv("HADES_IPCVERBOSE"))
                                    fprintf(stderr, "[hades] appletOE cmd %u -> IApplicationProxy (object %u)\n", cmd, id);
                                goto cmif_done;
                            }
                            remember_applet_object(id, !strcmp(obj_type, "IApplicationProxy") ? type : type);
                            cmif_write_objects(b, off, 1, NULL, 0, &id, 1);
                            if (getenv("HADES_IPCVERBOSE"))
                                fprintf(stderr, "[hades] %s cmd %u -> %s (object %u)\n", svc, cmd, type, id);
                        } else if (cmd == 130 || (!strcmp(obj_type, "ICommonStateGetter") && cmd == 0)) {
                            /* _appletCmdGetEvent: libnx asks for the message event (cmd 0) and the
                             * focus-state-changed event (cmd 130). Measured with the PC hook: the
                             * failing call is cmd 130 on the ILibraryAppletCreator object, so the
                             * event reply must not be gated on ICommonStateGetter.
                             * Replying "success, no data" made the caller return non-zero, which is
                             * exactly what panicked in nn::oe::SetupGpuErrorHandler (M1d). */
                            uint32_t h = next_service++;
                            remember_service(h, "applet.event");
                            cmif_reply_domain_handle(b, off, h);
                            if (getenv("HADES_IPCVERBOSE"))
                                fprintf(stderr, "[hades] %s cmd %u -> event handle %#x\n", svc, cmd, h);
                        } else if (!strcmp(obj_type, "ICommonStateGetter") && cmd == 110) {
                            /* appletOpenMyGpuErrorHandler: _appletCmdGetSession(..., 110) */
                            uint32_t id = next_object_id++;
                            remember_applet_object(id, "IGpuErrorHandler");
                            cmif_write_objects(b, off, 1, NULL, 0, &id, 1);
                            if (getenv("HADES_IPCVERBOSE"))
                                fprintf(stderr, "[hades] %s ICommonStateGetter cmd 110 -> IGpuErrorHandler (object %u)\n", svc, id);
                        } else if (!strcmp(obj_type, "IGpuErrorHandler") && cmd == 100) {
                            /* GetManualGpuErrorInfoSize: one u64 out. */
                            uint64_t size = 0;
                            cmif_write(b, off, 1, object_id, &size, sizeof size);
                        } else if (!strcmp(obj_type, "ICommonStateGetter") &&
                                   (cmd == 1 || cmd == 5 || cmd == 6 || cmd == 91)) {
                            /* 1 ReceiveMessage(u32), 5 GetOperationMode(u8), 6 GetPerformanceMode(u32),
                             * 91 GetCurrentPerformanceConfiguration(u32) — libnx applet.c. */
                            if (cmd == 1) {
                                /* No pending message: libnx's caller continues only when the
                                 * result equals 0x680, so report that instead of success+0. */
                                cmif_write_objects_result(b, off, 1, 0x680u, NULL, 0, NULL, 0);
                            }
                            else if (cmd == 5) { uint8_t v = 1; cmif_write(b, off, 1, object_id, &v, 1); }
                            else if (cmd == 91) { uint32_t v = 0x00010000u; cmif_write(b, off, 1, object_id, &v, 4); }
                            else { uint32_t v = 0; cmif_write(b, off, 1, object_id, &v, 4); }
                            if (getenv("HADES_IPCVERBOSE"))
                                fprintf(stderr, "[hades] %s %s cmd %u -> scalar\n", svc, obj_type, cmd);
                        } else {
                            /* Answer with the domain out-header the SDK's parser expects. */
                            cmif_write(b, off, 1, object_id, NULL, 0);
                        }
                        cmif_done:;
                    } else {
                        cmif_write(b, off, 0, 0, NULL, 0);
                    }
                }
                if (getenv("HADES_IPCVERBOSE")) {
                    char where[64];
                    describe_pc(g_gate_ret, where, sizeof where);
                    uint32_t t0 = *(uint32_t *)(b + 0), t1 = *(uint32_t *)(b + 4);
                    fprintf(stderr, "[ipc] resp handle=%#llx cmd=%u off=%#x t0=%#x t1=%#x gate=%s\n",
                            (unsigned long long)r[0], cmd, off, t0, t1, where);
                }
            }
        }
        return 0;
    }
    case 0x24:                                    /* GetProcessId(&id, handle) */
        /* This SDK's wrapper stores the svc's x1 to the out pointer (same shape as 0x18/0x1f). */
        r[1] = 1;
        *(uint64_t *)(uintptr_t)r[0] = 1;
        return 0;
    case 0x25: {                                  /* GetThreadId(&id, handle) */
        /* Return a stable, per-thread id through x1: the guest uses it as the mutex owner tag.
         * Leaving x1 as the handle made every SDK lock look already owned. */
        uint32_t handle = (uint32_t)r[1];
        uint64_t id = 0x1000u + (handle & 0xffu);
        r[1] = id;
        *(uint64_t *)(uintptr_t)r[0] = id;
        return 0;
    }
    case 0x26: {                                  /* Break(reason, info, size) */
        const char *text = (const char *)(uintptr_t)r[1];
        size_t size = (size_t)r[2];
        char where[64];
        describe_pc(g_gate_ret, where, sizeof where);
        char caller[64];
        describe_pc(r[30], caller, sizeof caller);
        fprintf(stderr, "[hades] guest svcBreak reason=%#llx at %s caller=%s",
                (unsigned long long)r[0], where, caller);
        if (text && size && size < 512) {
            int printable = size != 0;
            for (size_t i = 0; i < size && printable; i++) {
                unsigned char c = (unsigned char)text[i];
                if (c < 0x20 || c >= 0x7f) printable = 0;
            }
            if (printable) fprintf(stderr, " text=\"%.*s\"", (int)size, text);
            else {
                /* Horizon's Panic carries a small info block; its first word is usually a
                 * result code, which names the failing check. */
                fprintf(stderr, " info=");
                for (size_t i = 0; i < size && i < 16; i++) fprintf(stderr, "%02x", (unsigned char)text[i]);
                if (size >= 4) fprintf(stderr, " (u32 %#x)", *(const uint32_t *)(const void *)text);
            }
        }
        fprintf(stderr, "\n");
        describe_pc(r[29], caller, sizeof caller);
        fprintf(stderr, "[hades]   fp=%#llx (%s)\n", (unsigned long long)r[29], caller);
        dump_guest_frames(r[29]);
        /* A swallowed panic leaves the panicking thread inside SDK abort machinery while it may
         * still hold an internal critical section, which later shows up as another thread
         * spinning forever on that lock (PORT_STATUS §4.4). Stop here when asked, so the first
         * real failure is the one reported. */
        /* HADES_PANIC_PROBE=1: resolve the object whose method failed. The panic site is
         * nn::oe::SetupGpuErrorHandler, which loads an interface from a GOT slot at
         * sdk+0xb7c90 and calls its vtable entry 0x190. Printing that chain turns "a vtable call
         * returned non-zero" into "this exact method in this exact module". */
        if (getenv("HADES_PANIC_PROBE")) {
            /* Resolve the object whose method failed: nn::oe::SetupGpuErrorHandler loads an
             * interface from a GOT slot at sdk+0xb7c90 and calls vtable entry 0x190. Printing that
             * chain names the exact method, which is what M1d is blocked on. Every dereference is
             * range-checked against the mapped module so the probe cannot fault.
             * The slot is sdk+0xb7cb90 (adrp page 0xb7c000 + ldr offset 0x172*8), verified against
             * the file: it holds 0x62ef40, the getter for the interface object. */
            const Module *sdk = NULL;
            for (unsigned i = 0; i < runtime_module_count(); i++)
                if (!strcmp(runtime_modules()[i].name, "sdk")) sdk = &runtime_modules()[i];
            if (sdk) {
                uint8_t *base = sdk->base;
                uint64_t got = *(uint64_t *)(base + 0xb7cb90);
                /* arm64e stores branch pointers PAC-signed; the payload is the low 48 bits. */
                got &= 0x0000FFFFFFFFFFFFull;
                fprintf(stderr, "[probe] sdk+0xb7cb90 = %#llx (getter, a thunk)\n", (unsigned long long)got);
                /* the oe dispatch path: state==2 -> slot 0xb7aa00, state==1 -> 0xb78968 */
                const char *slot_names[] = { "b7a9f8", "b7aa00", "b78968" };
                unsigned slot_offs[] = { 0xb7a9f8, 0xb7aa00, 0xb78968 };
                for (int k = 0; k < 3; k++) {
                    uint64_t v = *(uint64_t *)(base + slot_offs[k]);
                    char w[64];
                    describe_pc(v, w, sizeof w);
                    fprintf(stderr, "[probe]   slot %s -> %#llx (%s)\n", slot_names[k],
                            (unsigned long long)v, w);
                }
                /* the thunk at 0x62ef40 jumps through GOT 0xb76ff8, which the loader binds */
                uint64_t impl = *(uint64_t *)(base + 0xb76ff8);
                char implwhere[64];
                describe_pc(impl, implwhere, sizeof implwhere);
                fprintf(stderr, "[probe] sdk+0xb76ff8 = %#llx (%s)\n", (unsigned long long)impl, implwhere);
                uintptr_t lo = (uintptr_t)base, hi = lo + sdk->file_size;
                if (got >= lo && got + 8 <= hi) {
                    uint64_t obj = *(uint64_t *)(uintptr_t)got;
                    fprintf(stderr, "[probe] object = %#llx\n", (unsigned long long)obj);
                    if (obj >= lo && obj + 8 <= hi) {
                        uint64_t vtable = *(uint64_t *)(uintptr_t)obj;
                        fprintf(stderr, "[probe] vtable = %#llx\n", (unsigned long long)vtable);
                        if (vtable >= lo && vtable + 0x198 <= hi) {
                            uint64_t fn = *(uint64_t *)(uintptr_t)(vtable + 0x190);
                            char where[64];
                            describe_pc(fn, where, sizeof where);
                            fprintf(stderr, "[probe] slot190 = %#llx (%s)\n", (unsigned long long)fn, where);
                        } else fprintf(stderr, "[probe] vtable not in sdk (obj may live elsewhere)\n");
                    }
                } else fprintf(stderr, "[probe] GOT slot not in sdk range\n");
            }
        }
        /* Default: stop at the first guest panic. Continuing leaves the panicking thread inside
         * SDK abort machinery while it may still hold an internal critical section, and code paths
         * such as a "no message" reply can then spin indefinitely (a 740k-line log was measured).
         * HADES_IGNORE_PANIC=1 restores the old continue-for-observation behaviour. */
        if (!getenv("HADES_IGNORE_PANIC")) {
            fprintf(stderr, "[hades] stopping at the first guest panic (HADES_IGNORE_PANIC=1 continues)\n");
            fflush(stderr);
            _exit(7);
        }
        return 0;
    }
    case 0x27: {                                  /* OutputDebugString(text, size) */
        const char *text = (const char *)(uintptr_t)r[0];
        size_t size = (size_t)r[1];
        if (text && size && size < 4096) fprintf(stderr, "[guest] %.*s", (int)size, text);
        return 0;
    }
    case 0x29: {                                  /* GetInfo(value, id, handle, subinfo) */
        uint64_t value = 0;
        switch (r[1]) {
        case 0x00: value = 7; break;                  /* core mask */
        case 0x01: value = 0xffffffffffffffffull; break; /* priority mask */
        case 0x02: value = alias_base; break;         /* alias region address */
        case 0x03: value = alias_size; break;         /* alias region size */
        case 0x04: value = heap_base; break;          /* heap region address */
        case 0x05: value = heap_size; break;          /* heap region size */
        case 0x06: value = 0x100000000ull; break;     /* total memory */
        case 0x07: value = 0; break;                  /* used memory */
        case 0x0b: value = 0; break;                  /* random entropy */
        case 0x0c: value = alias_base; break;         /* ASLR space base (this SDK: 0xC=base, 0xD=size) */
        case 0x0d: value = alias_size; break;         /* ASLR space size */
        case 0x0e: value = stack_base; break;         /* stack-guard region base (0xE=base, 0xF=size) */
        case 0x0f: value = stack_size; break;         /* stack-guard region size (alias stacks come from here) */
        case 0x10: value = 1; break;                  /* virtual address memory enabled (VAMM) */
        default: value = 0; break;
        }
        {
            uint64_t *out = (uint64_t *)(uintptr_t)r[0];
            *out = value;
            r[1] = value;   /* this SDK wrapper stores x1 into the out pointer */
            char where[64];
            describe_pc(g_gate_ret, where, sizeof where);
            fprintf(stderr, "[getinfo] gate=%s id=%#llx out=%p wrote=%#llx readback=%#llx\n",
                    where, (unsigned long long)r[1], (void *)out, (unsigned long long)value,
                    (unsigned long long)*out);
            fprintf(stderr, "[getinfo]   x1 now %#llx\n", (unsigned long long)r[1]);
        }
        return 0;
    }
    case 0x2a: case 0x2b:                         /* cache maintenance */
        return 0;
    case 0x2c: case 0x2d:                         /* Map/UnmapPhysicalMemory(addr, size) */
        return 0;
    case 0x32:                                    /* GetThreadContext3 */
        memset((void *)(uintptr_t)r[0], 0, r[1]);
        return 0;
    default: {
        static uint64_t seen[64];
        static unsigned seen_count;
        unsigned i;
        for (i = 0; i < seen_count; i++) if (seen[i] == number) break;
        if (i == seen_count) {
            if (seen_count < 64) seen[seen_count++] = number;
            fprintf(stderr, "[hades] svc %#llx not implemented (x0=%#llx x1=%#llx x2=%#llx x3=%#llx)\n",
                    (unsigned long long)number, (unsigned long long)r[0], (unsigned long long)r[1],
                    (unsigned long long)r[2], (unsigned long long)r[3]);
        }
        return 0;
    }
    }
}

void runtime_dispatch(uint64_t ret, uint64_t *r) {
    const Module *mods = runtime_modules();
    unsigned count = runtime_module_count();
    for (unsigned i = 0; i < count; i++) {
        const Module *m = &mods[i];
        for (uint32_t g = 0; g < m->ngate; g++) {
            if ((uint64_t)(uintptr_t)m->base + m->gates[g].ret != ret) continue;
            if (m->gates[g].timer == 0) {
                g_gate_ret = ret;
                r[0] = svc_call(m->gates[g].arg, r);
            } else if (m->gates[g].timer == 1) {
                r[m->gates[g].arg & 31] = ticks();
            }
            return;
        }
    }
    fprintf(stderr, "[hades] unknown gate return %#llx\n", (unsigned long long)ret);
    for (unsigned i = 0; i < count; i++) {
        const Module *m = &mods[i];
        if (m->ngate)
            fprintf(stderr, "[hades]   %s base=%#llx gates=%u first=%#llx last=%#llx\n", m->name,
                    (unsigned long long)(uintptr_t)m->base, m->ngate,
                    (unsigned long long)m->gates[0].ret, (unsigned long long)m->gates[m->ngate - 1].ret);
    }
    exit(4);
}
