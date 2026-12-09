/* Load the three rewritten Hades II 0.0.126424 modules the way the host will: map each image at a
 * fixed guest address, apply every relative and symbolic relocation, and resolve imports against
 * the other modules, the loader's boundary symbols and the host C library.
 *
 * This step deliberately does not execute guest code yet. It proves the loader core on the real
 * images (54,850 + 32,392 + 34 relocations) and reports the libc names the host still has to
 * provide as real functions, instead of discovering them one crash at a time later.
 *
 *     build/hades-loader [rewritten-dir]        (default: rewritten/v0)
 */
#include "runtime.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/thread_act.h>
#include <mach/arm/thread_status.h>

#include "runtime_tables.h"

extern pthread_key_t runtime_keys[8];
extern void runtime_keys_init(void);
extern void runtime_thread_init(void);
extern void runtime_memory_init(void);
extern uint32_t svc_thread_main_init(void);
static void module_inits(void);
static void loader_ready(void);
const Module *runtime_modules(void);
unsigned runtime_module_count(void);

static volatile uint64_t last_guest_pc;
static mach_port_t main_thread_port;

static void *pc_watchdog(void *unused) {
    (void)unused;
    arm_thread_state64_t state;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    for (;;) {
        if (thread_get_state(main_thread_port, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS)
            last_guest_pc = (uint64_t)arm_thread_state64_get_pc(state);
        usleep(100);
        count = ARM_THREAD_STATE64_COUNT;
    }
    return NULL;
}

/* Single-point hook: patch one guest instruction with BRK, report the registers at that exact PC,
 * then put the instruction back and let it run. Used to see the callee at a call site instead of
 * guessing from a later panic.
 *
 *   HADES_HOOK_PC=sdk:0x3f84a0      (the `ldr x8,[x8,#0x190]` in nn::oe::SetupGpuErrorHandler:
 *                                    x0 is the object, x8 its vtable — so *(x8+0x190) is the callee)
 */
static uint32_t *hook_site;
static uint32_t hook_original;
static uintptr_t hook_page;
static int hook_armed;

static void describe_addr(uint64_t addr, char *out, size_t n);

static void trap_report(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si;
    ucontext_t *uc = ctx;
    uint64_t pc = (uint64_t)uc->uc_mcontext->__ss.__pc;
    if (hook_armed && (uintptr_t)pc == (uintptr_t)hook_site) {
        uint64_t x0 = (uint64_t)uc->uc_mcontext->__ss.__x[0];
        uint64_t x8 = (uint64_t)uc->uc_mcontext->__ss.__x[8];
        char where[64], what[64];
        fprintf(stderr, "[hook] hit at %p\n", (void *)pc);
        describe_addr(x0, where, sizeof where);
        fprintf(stderr, "[hook]   object x0   = %#llx (%s)\n", (unsigned long long)x0, where);
        describe_addr(x8, where, sizeof where);
        fprintf(stderr, "[hook]   vtable x8   = %#llx (%s)\n", (unsigned long long)x8, where);
        /* the callee the site is about to load: [x8 + 0x190] when the PC is the ldr, otherwise the
         * register already holds it (the blr variant) */
        uint64_t callee = 0;
        /* the word here is our BRK, so classify from the instruction we saved */
        if ((hook_original & 0xFC000000) == 0x94000000) {          /* BL imm26 */
            int64_t imm = (int64_t)(hook_original & 0x03FFFFFF);
            if (imm & (1 << 25)) imm -= 1 << 26;
            callee = (uint64_t)((intptr_t)hook_site + imm * 4);
            /* resolve one level of PLT-style thunk: adrp x16,page; ldr x17,[x16,#off]; ...; br x17 */
            uint32_t *t = (uint32_t *)(uintptr_t)callee;
            if ((t[0] & 0x9F000000) == 0x90000000 && ((t[0] & 0x1F) == 16) &&
                (t[1] & 0xFFC00000) == 0xF9400000 && ((t[1] & 0x1F) == 17)) {
                uint32_t immlo = (t[0] >> 29) & 3, immhi = (t[0] >> 5) & 0x7FFFF;
                int64_t page_imm = (int64_t)((immhi << 2) | immlo);
                if (page_imm & (1 << 20)) page_imm -= 1 << 21;
                uint64_t page = ((uintptr_t)t & ~(uintptr_t)0xFFF) + (uint64_t)(page_imm << 12);
                uint64_t slot_addr = page + ((t[1] >> 10) & 0xFFF) * 8;
                char via[64];
                describe_addr(slot_addr, via, sizeof via);
                fprintf(stderr, "[hook]   thunk slot = %#llx (%s) -> %#llx\n",
                        (unsigned long long)slot_addr, via,
                        (unsigned long long)*(uint64_t *)(uintptr_t)slot_addr);
                callee = *(uint64_t *)(uintptr_t)slot_addr;
            }
        } else if (x8) {
            int is_ldr = (hook_original & 0xFFC00000) == 0xF9400000;
            uint32_t imm12 = (hook_original >> 10) & 0xFFF;
            unsigned off = is_ldr ? imm12 * 8 : 0x190;
            callee = is_ldr ? *(uint64_t *)(uintptr_t)(x8 + off) : x8;
        }
        describe_addr(callee, what, sizeof what);
        fprintf(stderr, "[hook]   callee     = %#llx (%s)\n", (unsigned long long)callee, what);
        for (unsigned i = 1; i <= 3; i++)
            fprintf(stderr, "[hook]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);

        mprotect((void *)hook_page, 0x4000, PROT_READ | PROT_WRITE);
        *hook_site = hook_original;
        __builtin___clear_cache((char *)hook_site, (char *)hook_site + 4);
        mprotect((void *)hook_page, 0x4000, PROT_READ | PROT_EXEC);
        uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)hook_site;   /* re-run the real instruction */
        hook_armed = 0;
        return;
    }
    uint64_t lr = (uint64_t)uc->uc_mcontext->__ss.__lr;
    fprintf(stderr, "[hades] BREAK at pc=%#llx lr=%#llx\n", (unsigned long long)pc, (unsigned long long)lr);
    for (unsigned i = 0; i < 8; i++)
        fprintf(stderr, "[hades]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
    for (unsigned i = 8; i <= 10; i++)
        fprintf(stderr, "[hades]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
    for (unsigned i = 19; i <= 21; i++)
        fprintf(stderr, "[hades]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
    uint64_t spv = (uint64_t)uc->uc_mcontext->__ss.__sp;
    for (unsigned off = 0x8; off <= 0x20; off += 8) {
        uint64_t v = 0; mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), spv + off, 8, (uintptr_t)&v, &got) == KERN_SUCCESS && got == 8)
            fprintf(stderr, "[hades]   [sp+%#x]=%#llx\n", off, (unsigned long long)v);
    }
    {   /* Grep the C-string each argument register may point at (safe: no fault on bad ptr). */
        for (unsigned r = 0; r < 3; r++) {
            uint64_t p = (uint64_t)uc->uc_mcontext->__ss.__x[r];
            if (p < 0x1000) continue;
            char text[64]; mach_vm_size_t got = 0;
            if (mach_vm_read_overwrite(mach_task_self(), p, sizeof text - 1, (uintptr_t)text, &got) == KERN_SUCCESS && got > 0) {
                text[got] = 0;
                char *nl = strchr(text, '\n'); if (nl) *nl = 0;
                int printable = 1;
                for (char *c = text; *c; c++) if (*c < 0x20 || *c >= 0x7f) { printable = 0; break; }
                if (printable && strlen(text) >= 2) fprintf(stderr, "[hades]   [x%u as string]=\"%s\"\n", r, text);
            }
        }
    }
    _exit(6);
}

/* Software write watchpoint (diagnostic): page-protect one 4 KiB page and report the first
 * store to it. A guest store elsewhere in the same page is reported too, which is fine for
 * finding "who writes this word". Enabled with HADES_WATCH_WRITE=<module>:<offset>. */
static uint8_t *watch_page;
static int watch_armed;
static uint64_t watch_target;      /* the exact word we care about */
static unsigned watch_hits;
#define WATCH_MAX_HITS 80u

static void describe_addr(uint64_t addr, char *out, size_t n) {
    for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
        const Module *m = &runtime_modules()[i];
        uint64_t start = (uint64_t)(uintptr_t)m->base;
        if (addr >= start && addr < start + m->file_size) {
            snprintf(out, n, "%s+%#llx", m->name, (unsigned long long)(addr - start));
            return;
        }
    }
    snprintf(out, n, "%#llx", (unsigned long long)addr);
}

/* No-op marker: with lldb, break here to set a hardware watchpoint on a guest address that
 * only exists after the modules are mapped. */
__attribute__((noinline)) void hades_debug_marker(void) { __asm__ volatile(""); }

static void arm_hook(void) {
    const char *spec = getenv("HADES_HOOK_PC");
    if (!spec) return;
    char module[16] = {0};
    unsigned long off = 0;
    if (sscanf(spec, "%15[^:]:%lx", module, &off) != 2) {
        fprintf(stderr, "[hook] expected <module>:<offset>, got %s\n", spec);
        return;
    }
    for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
        const Module *m = &runtime_modules()[i];
        if (strcmp(m->name, module)) continue;
        uintptr_t addr = (uintptr_t)m->base + off;
        uintptr_t page = addr & ~(uintptr_t)0x3fff;
        /* macOS refuses PROT_WRITE|PROT_EXEC together; flip to RW, patch, flip back to RX. */
        if (mprotect((void *)page, 0x4000, PROT_READ | PROT_WRITE) != 0) {
            fprintf(stderr, "[hook] mprotect RW %p: %s\n", (void *)page, strerror(errno));
            return;
        }
        hook_site = (uint32_t *)addr;
        hook_original = *hook_site;
        *hook_site = 0xD4200000u;                    /* brk #0 */
        __builtin___clear_cache((char *)addr, (char *)addr + 4);
        mprotect((void *)page, 0x4000, PROT_READ | PROT_EXEC);
        hook_page = page;
        hook_armed = 1;
        fprintf(stderr, "[hook] %s+%#lx armed (was %#x)\n", module, off, hook_original);
        return;
    }
    fprintf(stderr, "[hook] no module named %s\n", module);
}

static void arm_watch(void) {
    const char *spec = getenv("HADES_WATCH_WRITE");
    if (!spec) return;
    char module[16] = {0};
    unsigned long off = 0;
    if (sscanf(spec, "%15[^:]:%lx", module, &off) != 2) {
        fprintf(stderr, "[watch] expected <module>:<offset>, got %s\n", spec);
        return;
    }
    for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
        const Module *m = &runtime_modules()[i];
        if (strcmp(m->name, module)) continue;
        uintptr_t addr = (uintptr_t)m->base + off;
        /* Apple silicon uses 16 KiB pages, so both the address and the length must be 16 KiB
         * aligned for mprotect. Protecting the whole 16 KiB page is fine: only stores fault. */
        uint8_t *page = (uint8_t *)(addr & ~(uintptr_t)0x3fff);
        if (mprotect(page, 0x4000, PROT_READ) != 0) {
            fprintf(stderr, "[watch] mprotect %p: %s\n", (void *)page, strerror(errno));
            return;
        }
        watch_page = page;
        watch_target = addr;
        watch_armed = 1;
        fprintf(stderr, "[watch] write watch on %s+%#lx (page %p now read-only)\n", module, off, (void *)page);
        return;
    }
    fprintf(stderr, "[watch] no module named %s\n", module);
}

static void crash_report(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    uint64_t pc = (uint64_t)uc->uc_mcontext->__ss.__pc;
    uint64_t lr = (uint64_t)uc->uc_mcontext->__ss.__lr;
    uint64_t sp = (uint64_t)uc->uc_mcontext->__ss.__sp;
    /* macOS delivers a write to a read-only page as SIGBUS (KERN_PROTECTION_FAILURE), not
     * SIGSEGV, so both signals share the watchpoint check. */
    if (watch_armed && (sig == SIGSEGV || sig == SIGBUS) &&
        (uintptr_t)si->si_addr >= (uintptr_t)watch_page && (uintptr_t)si->si_addr < (uintptr_t)watch_page + 0x4000) {
        uintptr_t at = (uintptr_t)si->si_addr;
        int target = at >= watch_target && at < watch_target + 4;
        char where[64], caller[64];
        describe_addr(pc, where, sizeof where);
        describe_addr(lr, caller, sizeof caller);
        if (target || watch_hits < 12)
            fprintf(stderr, "[watch] %s %#llx from %s (lr %s) x19=%#llx x9=%#llx\n",
                    target ? "TARGET WRITE" : "write", (unsigned long long)at, where, caller,
                    (unsigned long long)uc->uc_mcontext->__ss.__x[19],
                    (unsigned long long)uc->uc_mcontext->__ss.__x[9]);
        if (target) {
            for (unsigned i = 0; i < 10; i++)
                fprintf(stderr, "[watch]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
            for (unsigned i = 19; i <= 21; i++)
                fprintf(stderr, "[watch]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
            watch_armed = 0;
        } else if (++watch_hits >= WATCH_MAX_HITS) {
            fprintf(stderr, "[watch] giving up after %u writes in this page (target not hit)\n", watch_hits);
            watch_armed = 0;
        }
        /* Make the page writable again and let the store retry: execution continues. If we are
         * still watching, re-protect on the next trip through this handler. */
        mprotect(watch_page, 0x4000, PROT_READ | PROT_WRITE);
        if (watch_armed) {
            /* Re-arm lazily: the write we just allowed is done, so protect again immediately. */
            if (mprotect(watch_page, 0x4000, PROT_READ) != 0) watch_armed = 0;
        }
        return;
    }
    {   /* async-signal-safe first line, so a thread SIGILL is always located */
        char b[96]; int n = snprintf(b, sizeof b, "[hades] SIGNAL %d pc=%#llx lr=%#llx sp=%#llx\n",
                                     sig, (unsigned long long)pc, (unsigned long long)lr, (unsigned long long)sp);
        if (n > 0) { ssize_t w = write(2, b, (size_t)n); (void)w; }
    }
    fprintf(stderr, "[hades] SIG%s at pc=%#llx lr=%#llx sp=%#llx addr=%#llx\n", sig == SIGSEGV ? "SEGV" : sig == SIGILL ? "ILL" : "BUS",
            (unsigned long long)pc, (unsigned long long)lr, (unsigned long long)sp,
            (unsigned long long)(uintptr_t)si->si_addr);
    {
        uint64_t seen = last_guest_pc;
        fprintf(stderr, "[hades] last sampled pc: %#llx\n", (unsigned long long)seen);
        for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
            const Module *m = &runtime_modules()[i];
            uint64_t start = (uint64_t)(uintptr_t)m->base;
            if (seen >= start && seen < start + m->file_size)
                fprintf(stderr, "[hades] last sampled pc: %s+%#llx\n", m->name, (unsigned long long)(seen - start));
        }
    }
    {
        uint64_t where = lr;
        for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
            const Module *m = &runtime_modules()[i];
            uint64_t start = (uint64_t)(uintptr_t)m->base;
            if (where >= start && where < start + m->file_size)
                fprintf(stderr, "[hades]   lr in %s+%#llx\n", m->name, (unsigned long long)(where - start));
        }
    }
    for (unsigned i = 0; i < 8; i++)
        fprintf(stderr, "[hades]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
    for (unsigned i = 8; i <= 10; i++)
        fprintf(stderr, "[hades]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
    for (unsigned i = 19; i <= 21; i++)
        fprintf(stderr, "[hades]   x%u=%#llx\n", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i]);
    uint64_t spv = (uint64_t)uc->uc_mcontext->__ss.__sp;
    for (unsigned off = 0x8; off <= 0x20; off += 8) {
        uint64_t v = 0; mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), spv + off, 8, (uintptr_t)&v, &got) == KERN_SUCCESS && got == 8)
            fprintf(stderr, "[hades]   [sp+%#x]=%#llx\n", off, (unsigned long long)v);
    }
    uint64_t fp = (uint64_t)uc->uc_mcontext->__ss.__fp;
    for (unsigned n = 0; n < 12; n++) {
        if (!fp || (fp & 7)) break;
        uint64_t frame[2] = {0, 0};
        mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), fp, sizeof frame, (uintptr_t)frame, &got) != KERN_SUCCESS
            || got != sizeof frame) break;
        uint64_t ra = frame[1];
        for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
            const Module *m = &runtime_modules()[i];
            uint64_t start = (uint64_t)(uintptr_t)m->base;
            if (ra >= start && ra < start + m->file_size)
                fprintf(stderr, "[hades]   frame %u: %s+%#llx\n", n, m->name, (unsigned long long)(ra - start));
        }
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
    {
        void *host[24];
        int n = backtrace(host, 24);
        fprintf(stderr, "[hades] host stack:\n");
        backtrace_symbols_fd(host, n, 2);
    }
    {
        unsigned found = 0;
        for (uint64_t off = 0; off < 0x800 && found < 24; off += 8) {
            uint64_t value = 0;
            mach_vm_size_t got = 0;
            if (mach_vm_read_overwrite(mach_task_self(), sp + off, 8, (uintptr_t)&value, &got) != KERN_SUCCESS
                || got != 8) break;
            for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
                const Module *m = &runtime_modules()[i];
                uint64_t start = (uint64_t)(uintptr_t)m->base;
                if (value >= start && value < start + m->text_end) {
                    fprintf(stderr, "[hades]   stack[%#llx] = %s+%#llx\n", (unsigned long long)off, m->name,
                            (unsigned long long)(value - start));
                    found++;
                    break;
                }
            }
        }
    }
    for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
        const Module *m = &runtime_modules()[i];
        uint64_t start = (uint64_t)(uintptr_t)m->base;
        if (pc >= start && pc < start + m->file_size)
            fprintf(stderr, "[hades]   in %s+%#llx\n", m->name, (unsigned long long)(pc - start));
    }
    _exit(5);
}
const Module *runtime_modules(void) { return modules; }
unsigned runtime_module_count(void) { return (unsigned)(sizeof(modules) / sizeof(modules[0])); }

#define NM (sizeof(modules) / sizeof(modules[0]))
#define GUEST_BASE 0x7000000000ULL      /* 480 GiB: below the SDK's 2^39 IPC address limit, clear of the host */
#define GUEST_STRIDE 0x20000000ULL

static void fail(const char *what) {
    fprintf(stderr, "[hades] FAIL: %s\n", what);
    exit(1);
}

static void need(int condition, const char *what) {
    if (!condition) fail(what);
}

static size_t page_up(size_t value) { return (value + 0x3fff) & ~(size_t)0x3fff; }

static uint32_t hash_name(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static void make_hash(Module *m) {
    uint32_t cap = 16;
    while (cap < m->nsym * 2) cap <<= 1;
    m->hash = calloc(cap, sizeof *m->hash);
    need(m->hash != NULL, "export hash allocation");
    m->hash_mask = cap - 1;
    for (uint32_t i = 1; i < m->nsym; i++) {
        if (!m->symbols[i].defined) continue;
        const char *name = m->symbols[i].name;
        uint32_t p = hash_name(name) & m->hash_mask;
        while (m->hash[p] && strcmp(name, m->symbols[m->hash[p]].name)) p = (p + 1) & m->hash_mask;
        if (!m->hash[p]) m->hash[p] = i;
    }
}

static const Symbol *module_find(const Module *m, const char *name) {
    if (!m->hash) return NULL;
    uint32_t p = hash_name(name) & m->hash_mask;
    while (m->hash[p]) {
        const Symbol *s = &m->symbols[m->hash[p]];
        if (!strcmp(name, s->name)) return s;
        p = (p + 1) & m->hash_mask;
    }
    return NULL;
}

void *runtime_symbol(const char *name) {
    for (unsigned i = 0; i < NM; i++) {
        const Symbol *s = module_find(&modules[i], name);
        if (s && s->value < modules[i].key_off) return modules[i].base + s->value;
    }
    return NULL;
}

uint8_t *runtime_module_base(const char *name) {
    for (unsigned i = 0; i < NM; i++)
        if (!strcmp(modules[i].name, name)) return modules[i].base;
    return NULL;
}

static void host_stub(void) {}

/* Service-layer initialization the SDK calls during nn::init ("init takeover" in nxnative's
 * dm/host/hle_sdkinit.c, which this list mirrors): on the console each of these connects to a
 * Horizon service process over IPC. The host has no such processes, and the SDK's own versions
 * either assert or dereference a session that was never opened, so they are answered here with
 * success (Result 0) and each service's real interfaces are taken over one by one as they are
 * used. This is what unblocked M1 at nn::oe::Initialize (PORT_STATUS §4.6). */
static uint64_t host_result_ok(void) { return 0; }

/* Fill the stub slots that neither DT_RELA nor DT_RELR covers.
 *
 * The SDK calls its own services through arm64e stubs:
 *     adrp x16, page ; ldr x17, [x16, #off] ; add x16, x16, #off ; br x17
 * The slot those stubs load is written by dyld for a lazily bound import; measured on this dump,
 * several slots have no relocation at all (`0xb7a9f8`, `0xb770198`, `0xb76ff8`), so they stay 0 and
 * `br x17` jumps to address zero. A stub that safely returns 0 is strictly better than that, and it
 * is what unblocks the calls that only want "did it work" (M1d, PORT_STATUS §4.8).
 *
 * Only slots that are still 0 are touched, so ordinary imports keep their resolved targets.
 */
/* The object at sdk+0xc02150 carries a state byte at +0x28 that the SDK checks before dispatching:
 *   ldrb w8,[x0,#0x28]; cmp w8,#1 -> impl A; cmp w8,#2 -> impl B; else panic (sdk+0x1399b0).
 * On a console nn::oe::Initialize sets it; our takeover skips that, so it stays 0 and every dispatch
 * panics. HADES_OE_STATE=1 seeds it to the "initialised" value so the dispatch has somewhere to go. */
static void seed_oe_state(void) {
    const char *want = getenv("HADES_OE_STATE");
    if (!want) return;
    for (unsigned i = 0; i < (unsigned)runtime_module_count(); i++) {
        const Module *m = &runtime_modules()[i];
        if (strcmp(m->name, "sdk")) continue;
        /* field layout probed from the accessors at sdk+0x13e3a0 / 0x13e400:
         *   +0x10 flags byte, +0x14 u32 the caller tests for bit 0, +0x18 another u32, +0x28 state. */
        const char *handle = getenv("HADES_OE_HANDLE");
        if (handle) {
            uint32_t *field = (uint32_t *)(m->base + 0xc02150 + 0x14);
            uintptr_t hp = (uintptr_t)field & ~(uintptr_t)0x3FFF;
            if (mprotect((void *)hp, 0x4000, PROT_READ | PROT_WRITE) == 0) {
                fprintf(stderr, "[hades] oe field +0x14: %#x -> %s\n", *field, handle);
                *field = (uint32_t)strtoul(handle, NULL, 0);
                uint8_t *flags = m->base + 0xc02150 + 0x10;
                *flags = 1;
            }
        }
        uint8_t *state = m->base + 0xc02150 + 0x28;
        uintptr_t page = (uintptr_t)state & ~(uintptr_t)0x3FFF;
        if (mprotect((void *)page, 0x4000, PROT_READ | PROT_WRITE) != 0) return;
        fprintf(stderr, "[hades] oe state at sdk+0xc02178: %u -> %s\n", *state, want);
        *state = (uint8_t)atoi(want);
        return;
    }
}

static void bind_stub_slots(void) {
    /* Off by default. Measured: 8484 of 8487 stub slots are already bound by RELA, and filling the
     * remaining 3 makes the SDK panic *earlier* (0xc8f808 instead of 0xc8f650) - those slots are
     * meant to read 0, because the code tests "is this callback installed". */
    if (!getenv("HADES_STUB_FILL")) return;
    unsigned filled = 0, already = 0;
    for (unsigned m = 0; m < (unsigned)runtime_module_count(); m++) {
        const Module *mod = &runtime_modules()[m];
        uint8_t *base = mod->base;
        uint32_t *text = (uint32_t *)base;
        unsigned text_words = mod->text_end / 4;
        uint64_t data_lo = (uint64_t)(uintptr_t)base + mod->data_off;
        uint64_t data_hi = (uint64_t)(uintptr_t)base + mod->key_off;

        for (unsigned i = 0; i + 3 < text_words; i++) {
            uint32_t w0 = text[i], w1 = text[i + 1], w2 = text[i + 2], w3 = text[i + 3];
            if ((w0 & 0x9F000000) != 0x90000000) continue;          /* adrp */
            if (((w0 >> 0) & 0x1F) != 16) continue;                  /* Rd == x16 */
            if ((w1 & 0xFFC00000) != 0xF9400000) continue;           /* ldr xN, [xM, #imm] */
            if ((w1 & 0x1F) != 17 || ((w1 >> 5) & 0x1F) != 16) continue;   /* Rt==x17, Rn==x16 */
            if ((w2 & 0xFF800000) != 0x91000000) continue;            /* add x16, x16, #imm */
            if (((w2 >> 5) & 0x1F) != 16 || (w2 & 0x1F) != 16) continue;
            if (w3 != 0xD61F0220u) continue;                          /* br x17 */

            /* resolve the adrp page, then the ldr offset (scaled by 8) */
            uint32_t immlo = (w0 >> 29) & 3, immhi = (w0 >> 5) & 0x7FFFF;
            int64_t imm = (int64_t)((immhi << 2) | immlo);
            if (imm & (1 << 20)) imm -= 1 << 21;
            uint64_t page = ((uintptr_t)(text + i) & ~(uintptr_t)0xFFF) + (uint64_t)(imm << 12);
            uint64_t slot_addr = page + ((w1 >> 10) & 0xFFF) * 8;
            if (slot_addr < data_lo || slot_addr + 8 > data_hi) continue;

            uint64_t *slot = (uint64_t *)(uintptr_t)slot_addr;
            if (*slot) { already++; continue; }
            uintptr_t page_addr = slot_addr & ~(uintptr_t)0x3FFF;
            if (mprotect((void *)page_addr, 0x4000, PROT_READ | PROT_WRITE) != 0) continue;
            *slot = (uint64_t)(uintptr_t)host_result_ok;
            mprotect((void *)page_addr, 0x4000, PROT_READ | PROT_WRITE);
            filled++;
        }
    }
    if (getenv("HADES_STUB_LOG"))
        fprintf(stderr, "[hades] stub slots: %u filled (were 0), %u already bound\n", filled, already);
}

/* The rest of the oe client surface the game imports (main has exactly these ten `nn::oe` imports).
 * Taking them over means main never enters the SDK's IPC client for the applet/oe environment, which
 * is where the M1 run panicked (sdk+0x3f8544, inside nn::oe::SetupGpuErrorHandler, called from the
 * SDK itself — an import-level takeover cannot reach it, but not entering the client can).
 * Values are the host's own defaults: handheld, normal performance, English. */
static uint64_t h_oe_GetOperationMode(void)  { return 1; }              /* handheld */
static uint64_t h_oe_GetPerformanceMode(void) { return 0; }             /* normal */
static uint64_t h_oe_GetDesiredLanguage(void) { return 0x53552d6e65ull; } /* "en-US" */
static uint64_t h_oe_TryPopNotificationMessage(void *out) { if (out) *(uint32_t *)out = 0; return 0; }
static uint64_t h_oe_GetNotificationMessageEvent(void) { return 0; }
static uint64_t h_oe_VoidResult(void) { return 0; }

typedef struct { const char *name; uint64_t (*fn)(void); const char *why; } OeTakeover;
static const OeTakeover oe_takeover[] = {
    { "_ZN2nn2oe10InitializeEv",                              (uint64_t (*)(void))host_result_ok, "connect to am/oe; no service process" },
    { "_ZN2nn2oe16GetOperationModeEv",                        h_oe_GetOperationMode,              "handheld" },
    { "_ZN2nn2oe18GetPerformanceModeEv",                      h_oe_GetPerformanceMode,            "normal" },
    { "_ZN2nn2oe18GetDesiredLanguageEv",                      h_oe_GetDesiredLanguage,            "en-US" },
    { "_ZN2nn2oe25TryPopNotificationMessageEPj",              (uint64_t (*)(void))h_oe_TryPopNotificationMessage, "no notifications" },
    { "_ZN2nn2oe27GetNotificationMessageEventEv",             h_oe_GetNotificationMessageEvent,   "no notification event" },
    { "_ZN2nn2oe15SetCpuBoostModeENS0_12CpuBoostModeE",        h_oe_VoidResult,                   "no CPU boost control" },
    { "_ZN2nn2oe27SetPerformanceConfigurationENS0_15PerformanceModeEi", h_oe_VoidResult,          "performance configuration is the host's" },
    { "_ZN2nn2oe28SetResumeNotificationEnabledEb",             h_oe_VoidResult,                   "no resume notification" },
    { "_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb", h_oe_VoidResult,                 "no operation-mode notification" },
};

/* One question for both tables: is this name taken over by the host? */
void *name_force_takeover(const char *name);

static uint64_t *oe_takeover_lookup(const char *name) {
    for (unsigned i = 0; i < sizeof oe_takeover / sizeof *oe_takeover; i++)
        if (!strcmp(oe_takeover[i].name, name)) return (uint64_t *)oe_takeover[i].fn;
    return NULL;
}

static const char *const sdk_init_takeover[] = {
    "nndiagStartup",                                   /* lm log service */
    "_ZN2nn2oe10InitializeEv",                         /* oe::Initialize */
    "_ZN2nn3aoc10InitializeEv",                        /* aoc::Initialize */
    "_ZN2nn3err26InitializeContextWriterApiEv",        /* err::InitializeContextWriterApi */
    "_ZN2nn2fs24InitializeForApplicationEv",           /* fs::InitializeForApplication */
    "_ZN2nn4pctl10InitializeEv",                       /* pctl::Initialize */
    "_ZN2nn4diag34InitializeApplicationAbortObserverEv", /* diag::InitializeApplicationAbortObserver */
};

static int is_sdk_init_takeover(const char *name) {
    for (unsigned i = 0; i < sizeof sdk_init_takeover / sizeof *sdk_init_takeover; i++)
        if (!strcmp(sdk_init_takeover[i], name)) return 1;
    return 0;
}

void *name_force_takeover(const char *name) {
    if (is_sdk_init_takeover(name)) return (void *)(uintptr_t)host_result_ok;
    return (void *)oe_takeover_lookup(name);
}

/* SDK runtime helper the sdk module imports: the main thread's default stack for user exception
 * handlers. Return a real, writable stack instead of an unspecified host_stub result. */
static uint8_t user_exception_stack[0x4000] __attribute__((aligned(16)));
static void *hades_user_exception_stack(void) {
    return user_exception_stack + sizeof user_exception_stack - 16;
}

/* Linker boundary symbols are addresses inside the module that refers to them, not imports. */
static uint64_t boundary(const Module *m, const char *name, int *known) {
    *known = 1;
    if (!strcmp(name, "__EX_start")) return (uint64_t)(uintptr_t)m->base;
    if (!strcmp(name, "__EX_end")) return (uint64_t)(uintptr_t)m->base + m->text_end;
    if (!strncmp(name, "__got_", 6)) return 0;
    if (!strncmp(name, "__rel_", 6) || !strncmp(name, "__rela_", 7)) return 0;
    if (!strncmp(name, "__tdata_", 8) || !strncmp(name, "__tbss_", 7)) return 0;
    *known = 0;
    return 0;
}

static uint32_t host_missing;
static const char *host_missing_names[64];

extern void *nnsocket_symbol(const char *name);
extern void *nfs_symbol(const char *name);
extern void *nvi_symbol(const char *name);
extern void *nhid_symbol(const char *name);
extern void *naccount_symbol(const char *name);
extern void *nnvn_bootstrap_symbol(const char *name);

static uint64_t resolve(Module *owner, const Symbol *sym) {
    const char *name = sym->name;

    /* nn::oe / applet environment: the host's own answers, so main never enters the SDK client. */
    if (name[0] == '_' && strstr(name, "2oe")) {
        uint64_t *h = oe_takeover_lookup(name);
        if (h) {
            owner->resolved_host++;
            if (getenv("HADES_VERBOSE_INIT"))
                fprintf(stderr, "[hades] oe takeover: %s.%s\n", owner->name, name);
            return (uint64_t)(uintptr_t)h;
        }
    }
    /* SDK service initialization: answer success instead of running the SDK's IPC client. */
    if (is_sdk_init_takeover(name)) {
        owner->resolved_host++;
        if (getenv("HADES_VERBOSE_INIT"))
            fprintf(stderr, "[hades] init takeover: %s.%s -> success\n", owner->name, name);
        return (uint64_t)(uintptr_t)host_result_ok;
    }
    /* Bypass the console's services: the game's nn::socket / nn::fs / nn::vi / nn::hid /
     * nvnBootstrapLoader imports resolve to host stand-ins (mirrors NSD3Recomp). The SDK's real
     * implementations assert or null-deref without the console's services. */
    if (!strncmp(name, "nvn", 3)) {
        void *h = nnvn_bootstrap_symbol(name);
        if (h) { owner->resolved_host++; return (uint64_t)(uintptr_t)h; }
    }
    if (!strncmp(name, "_ZN2nn6socket", 13)) {
        void *h = nnsocket_symbol(name);
        if (h) { owner->resolved_host++; return (uint64_t)(uintptr_t)h; }
    }
    if (!strncmp(name, "_ZN2nn2fs", 9) || !strncmp(name, "_ZN2nn2vi", 9) || !strncmp(name, "_ZN2nn3hid", 10)) {
        void *h = name[7] == 'f' ? nfs_symbol(name) : name[7] == 'v' ? nvi_symbol(name) : nhid_symbol(name);
        if (h) { owner->resolved_host++; return (uint64_t)(uintptr_t)h; }
    }
    if (!strncmp(name, "_ZN2nn7account", 14)) {
        void *h = naccount_symbol(name);
        if (h) { owner->resolved_host++; return (uint64_t)(uintptr_t)h; }
    }
    for (unsigned i = 0; i < NM; i++) {
        if (&modules[i] == owner) continue;
        const Symbol *s = module_find(&modules[i], name);
        if (s && s->value < modules[i].key_off) {
            owner->resolved_cross++;
            return (uint64_t)(uintptr_t)modules[i].base + s->value;
        }
    }
    int known = 0;
    uint64_t address = boundary(owner, name, &known);
    if (known) { owner->resolved_loader++; return address; }
    if (!strcmp(name, "nnosGetDefaultUserExceptionStackForApplication")) {
        owner->resolved_host++;
        return (uint64_t)(uintptr_t)hades_user_exception_stack;
    }
    void *host = dlsym(RTLD_DEFAULT, name);
    if (host) {
        owner->resolved_host++;
        if (getenv("HADES_HOSTLOG")) fprintf(stderr, "[host] %s.%s -> host libc\n", owner->name, name);
        return (uint64_t)(uintptr_t)host;
    }
    /* Epic Online Services lives in nro/EOSSDK-Switch-Shipping.nro in the game's RomFS, not in
     * ExeFS. M0 does not load that NRO: EOS_* entries get the no-op stub and are reported as
     * external rather than missing. An offline shim (with real EOS_EResult codes) comes with the
     * service milestone. */
    if (!strncmp(name, "EOS_", 4)) { owner->resolved_external++; return (uint64_t)(uintptr_t)host_stub; }
    /* STB_WEAK undefined imports (glslc*, the runtime shader compiler) resolve to NULL by ABI;
     * the game tests the pointer and takes its fallback path, so this is not a missing host call. */
    if (sym->binding == 2) { owner->resolved_weak++; return 0; }
    owner->unresolved++;
    if (host_missing < sizeof host_missing_names / sizeof *host_missing_names) {
        int seen = 0;
        for (uint32_t i = 0; i < host_missing; i++)
            if (!strcmp(host_missing_names[i], name)) { seen = 1; break; }
        if (!seen) host_missing_names[host_missing++] = name;
    } else {
        host_missing++;
    }
    return (uint64_t)(uintptr_t)host_stub;
}

int hades_loader_main(int argc, char **argv) {
    const char *folder = argc > 1 ? argv[1] : "rewritten/v0";
    fprintf(stderr, "[hades] Hades II 0.0.126424 loader probe: %zu modules from the player's own dump\n", NM);

    uint64_t base = GUEST_BASE;
    for (unsigned i = 0; i < NM; i++) {
        Module *m = &modules[i];
        size_t size = page_up(m->file_size);
        void *mapped = mmap((void *)(uintptr_t)base, size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (mapped != (void *)(uintptr_t)base) {
            fprintf(stderr, "[hades] mmap %#llx: %s\n", (unsigned long long)base, strerror(errno));
            fail("guest image mapping");
        }
        m->base = mapped;
        make_hash(m);
        fprintf(stderr, "[hades] %-4s at %#llx, %zu KiB, %u symbols, %u relocs, %u gates\n",
                m->name, (unsigned long long)base, size / 1024, m->nsym, m->nreloc, m->ngate);
        base += GUEST_STRIDE;
    }

    runtime_keys_init();   /* the key page below needs the Darwin key numbers */

    int install_handlers = getenv("HADES_NO_HANDLER") == NULL;
    /* A guest thread may fault with a bad stack (unmapped sp), so run the report on a private
     * alt stack; otherwise the kernel cannot deliver the signal and the process dies silently. */
    static char altstack[64 * 1024];
    stack_t ss = {0};
    ss.ss_sp = altstack; ss.ss_size = sizeof altstack;
    stack_t oldss; sigaltstack(&ss, &oldss);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_report;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (install_handlers) {
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGILL, &sa, NULL);
    }
    struct sigaction tr = {0};
    tr.sa_sigaction = trap_report;
    tr.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&tr.sa_mask);
    if (install_handlers) sigaction(SIGTRAP, &tr, NULL);

    for (unsigned i = 0; i < NM; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s.patched.bin", folder, modules[i].name);
        FILE *f = fopen(path, "rb");
        if (!f) { fprintf(stderr, "[hades] cannot open %s: %s\n", path, strerror(errno)); return 2; }
        size_t got = fread(modules[i].base, 1, modules[i].file_size, f);
        fclose(f);
        if (got != modules[i].file_size) fail("short image read");
    }

    for (unsigned i = 0; i < NM; i++) {
        Module *m = &modules[i];
        for (uint32_t r = 0; r < m->nreloc; r++) {
            const Reloc *rel = &m->relocs[r];
            uint8_t *slot = m->base + rel->where;
            uint64_t value;
            if (rel->kind == 1027) {
                value = (uint64_t)(uintptr_t)m->base + rel->addend;
            } else {
                need(rel->symbol < m->nsym, "relocation symbol out of range");
                const Symbol *s = &m->symbols[rel->symbol];
                /* Taking over a module's *own* definition is off by default: measured on this game
                 * it breaks the SDK's own init sequencing (the first panic moved from sdk+0xc8f808
                 * after the appletOE setup to an earlier point, with one service instead of three),
                 * because a no-op `oe::Initialize` inside sdk leaves the interfaces it builds
                 * uninitialised. HADES_FORCE_SELF=1 experiments with it. */
                /* Three levels, measured: no forcing (default) reaches the deepest point;
                 * forcing *everything* breaks the SDK earlier (1 service instead of 3); forcing
                 * only the seven service-init entry points is the untested middle, requested with
                 * HADES_FORCE_INIT=1. */
                int forced = getenv("HADES_FORCE_SELF") ? (name_force_takeover(s->name) != NULL)
                           : getenv("HADES_FORCE_INIT") ? is_sdk_init_takeover(s->name)
                           : 0;
                uint64_t target = (s->defined && s->value < m->key_off && !forced)
                    ? (uint64_t)(uintptr_t)m->base + s->value
                    : resolve(m, s);
                value = target + rel->addend;
            }
            /* Relative relocations may sit at 4-aligned addresses (RELR address entries), so the
             * store is a byte copy rather than a typed 8-byte dereference. */
            memcpy(slot, &value, sizeof value);
        }
        /* macOS does not let EL0 execute the SDK's inline cache maintenance (`mrs CTR_EL0`, `dc
         * civac`), so nn::os::FlushDataCache would fault with SIGILL. Host memory is coherent for
         * the CPU, so a no-op is correct here (GPU coherence is handled when NVN is reimplemented). */
        if (!strcmp(m->name, "sdk")) {
            static const char *const cache_fns[] = {
                "_ZN2nn2os14FlushDataCacheEPKvm",
                "_ZN2nn2os18InvalidateDataCacheEPKvm",
                "_ZN2nn2os15StoreDataCacheEPKvm",
            };
            for (unsigned c = 0; c < sizeof cache_fns / sizeof *cache_fns; c++) {
                const Symbol *s = module_find(m, cache_fns[c]);
                if (s && s->defined && s->value < m->text_end) {
                    uint32_t ret = 0xd65f03c0u;
                    memcpy(m->base + s->value, &ret, 4);
                    fprintf(stderr, "[hades] host fixup: %s -> ret\n", cache_fns[c]);
                }
            }
        }
        const char *brk_off = getenv("HADES_BRK");
        if (brk_off && !strcmp(m->name, "sdk")) {
            uint32_t brk = 0xD4200000u;
            memcpy(m->base + strtoul(brk_off, NULL, 16), &brk, 4);   /* temporary probe */
        }
        /* Same probe, in the main module (its own offsets). */
        const char *brk_main = getenv("HADES_BRKMAIN");
        if (brk_main && !strcmp(m->name, "main")) {
            uint32_t brk = 0xD4200000u;
            memcpy(m->base + strtoul(brk_main, NULL, 16), &brk, 4);
        }
        /* HADES_POKE="offset:word[,offset:word...]" overwrites a 32-bit instruction in sdk.
         * Debug only: tests a hypothesis without touching the rewrite inputs. */
        const char *pokes = getenv("HADES_POKE");
        if (pokes && !strcmp(m->name, "sdk")) {
            const char *p = pokes;
            while (*p) {
                unsigned long off = strtoul(p, (char **)&p, 16);
                if (*p != ':') break;
                unsigned long word = strtoul(p + 1, (char **)&p, 16);
                memcpy(m->base + off, &word, 4);
                if (*p == ',') p++;
            }
        }
        /* Key page: each slot holds the Darwin pthread key number x 8. */
        uint64_t *key = (uint64_t *)(m->base + m->key_off);
        for (unsigned k = 0; k < 8; k++) key[k] = (uint64_t)runtime_keys[k] * 8;
        size_t rx = page_up(m->text_end), ro_end = m->data_off & ~(size_t)0x3fff;
        need(mprotect(m->base, rx, PROT_READ | PROT_EXEC) == 0, "text RX");
        if (ro_end > rx) need(mprotect(m->base + rx, ro_end - rx, PROT_READ) == 0, "rodata R");
        need(mprotect(m->base + m->key_off, 0x4000, PROT_READ) == 0, "key page R");
        size_t patch_end = page_up(m->file_size);
        need(mprotect(m->base + m->patch_off, patch_end - m->patch_off, PROT_READ | PROT_EXEC) == 0, "patch RX");
        const char *watch = getenv("HADES_WATCH");
        if (watch && !strcmp(m->name, "sdk")) {
            uint64_t off = strtoul(watch, NULL, 16) & ~0x3fffULL;
            need(mprotect(m->base + off, 0x4000, PROT_READ) == 0, "watch mprotect");
            fprintf(stderr, "[hades] watching sdk page %#llx read-only\n", (unsigned long long)off);
        }
        sys_icache_invalidate(m->base, rx);
        sys_icache_invalidate(m->base + m->patch_off, patch_end - m->patch_off);
    }

    printf("%-6s %10s %10s %8s %8s %8s %6s %10s\n", "module", "relocs", "cross", "host", "extern", "loader", "weak", "unresolved");
    unsigned unresolved = 0;
    for (unsigned i = 0; i < NM; i++) {
        Module *m = &modules[i];
        unresolved += m->unresolved;
        printf("%-6s %10u %10u %8u %8u %8u %6u %10u\n", m->name, m->nreloc,
               m->resolved_cross, m->resolved_host, m->resolved_external, m->resolved_loader,
               m->resolved_weak, m->unresolved);
    }
    if (host_missing) {
        printf("\nhost functions with no libc match (%u distinct, first %u):\n", host_missing,
               host_missing < 24 ? host_missing : 24u);
        for (unsigned i = 0; i < host_missing && i < 24; i++) printf("  %s\n", host_missing_names[i]);
    }
    printf("\nrelocations applied and guest symbols resolved\n");
    /* M0 checkpoint: prove the loader core on the real images without executing guest code.
     * `HADES_LOAD_ONLY=1` (or a second --load-only argument) stops here. */
    if (getenv("HADES_LOAD_ONLY") || (argc > 2 && !strcmp(argv[2], "--load-only"))) {
        printf("\nload-only: images mapped, relocated and imports resolved; guest code not started.\n");
        fflush(stdout);
        return unresolved ? 1 : 0;
    }

    hades_debug_marker();
    seed_oe_state();
    bind_stub_slots();
    arm_hook();
    arm_watch();
    runtime_thread_init();
    runtime_memory_init();
    {
        void runtime_probe_start(void);
        runtime_probe_start();
    }
    main_thread_port = pthread_mach_thread_np(pthread_self());
    {
        pthread_t watchdog;
        pthread_create(&watchdog, NULL, pc_watchdog, NULL);
    }
    uint32_t handle = svc_thread_main_init();
    /* Hades II's SDK exports the five-argument form
     *   nn::init::Start(handle, arg, init, main, finalize)
     * (totk's SDK 20.5 and by3 use the same shape); keep the four-argument form for older modules. */
    void (*start5)(uint64_t, uint64_t, void (*)(void), void (*)(void), void (*)(void)) =
        (void (*)(uint64_t, uint64_t, void (*)(void), void (*)(void), void (*)(void)))
        runtime_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    void (*start4)(uint64_t, uint64_t, void (*)(void), void (*)(void)) =
        (void (*)(uint64_t, uint64_t, void (*)(void), void (*)(void)))
        runtime_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start5 && !start4) fail("nn::init::Start not found in sdk");
    if (getenv("HADES_LIGHTLOG")) fprintf(stderr, "[hades] main thread tid=%p\n", (void *)pthread_self());
    if (start5) {
        fprintf(stderr, "[hades] ENTER nn::init::Start (five arguments)\n");
        start5(handle, 0, loader_ready, module_inits, NULL);
    } else {
        fprintf(stderr, "[hades] ENTER nn::init::Start (four arguments)\n");
        start4(handle, 0, loader_ready, module_inits);
    }
    fail("nn::init::Start returned");
    return unresolved ? 1 : 0;
}

static void loader_ready(void) {
    fprintf(stderr, "[hades] rtld callback: modules linked\n");
}

static void module_inits(void) {
    fprintf(stderr, "[hades] running module initializers (sdk ctors, then the game)\n");
    /* `_init` runs a module's .init_array under a one-shot guard, so calling it here is safe
     * even if nn::init::Start already ran it.  The SDK's own constructors (the DK filesystem
     * mount table, the socket client heap, ...) live in sdk's .init_array; skipping sdk left
     * those globals zeroed and crashed the first nn::fs / nn::socket call. */
    static const char *const order[] = { "sdk", "main" };
    for (unsigned k = 0; k < sizeof order / sizeof *order; k++)
        for (unsigned i = 0; i < NM; i++) {
            if (strcmp(modules[i].name, order[k])) continue;
            uint64_t init = modules[i].init;
            if (!init) { fprintf(stderr, "[hades] %s has no DT_INIT\n", modules[i].name); continue; }
            fprintf(stderr, "[hades] ENTER %s DT_INIT\n", modules[i].name);
            ((void (*)(void))(uintptr_t)(modules[i].base + init))();
            fprintf(stderr, "[hades] RETURN %s DT_INIT\n", modules[i].name);
        }
}
