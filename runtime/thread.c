/* Guest thread slots and the host-stack slot.
 *
 * The rewriter stores every guest x18 access, tpidr_el0 (TLS), tpidrro_el0 (ThreadLocalRegion)
 * and the gate address in Darwin thread-specific data. The module key page holds "pthread key
 * number x 8", so the guest's "TPIDRRO + slot" arithmetic lands on the right TSD entry.
 *
 *   slot 0 K18      guest x18 value
 *   slot 1 KTLS     guest tpidr_el0 (TLS block)
 *   slot 2 KTLR     guest tpidrro_el0 (ThreadLocalRegion pointer)
 *   slot 3 KGATE    address of runtime_gate
 *   slot 4          host stack top (also the rewriter's KRES0 slot)
 */
#include "runtime.h"
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define HOST_STACK_SIZE (1u << 20)
/* Guest threads run on a generous stack: the SDK's MapMemory thread stack is only 32-256 KiB and
 * Hades's loader threads overflow it (which smashed the return address and jumped into host code). */
#define GUEST_STACK_SIZE (8u << 20)

pthread_key_t runtime_keys[8];
uint64_t runtime_hle_tsd_off;

extern void runtime_gate(void);

typedef struct { void *tls, *tlr, *dummy, *stack, *gstack; } ThreadEnv;

static pthread_key_t env_key;
static int keys_ready;

static void env_destroy(void *p) {
    ThreadEnv *e = p;
    if (!e) return;
    if (e->stack) munmap(e->stack, HOST_STACK_SIZE);
    if (e->gstack) munmap(e->gstack, GUEST_STACK_SIZE);
    free(e->tls); free(e->tlr); free(e->dummy); free(e);
}

static uintptr_t thread_pointer(void) {
    uintptr_t tp;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tp));
    return tp;
}

void runtime_hle_stack_set(uintptr_t top) {
    *(volatile uintptr_t *)(thread_pointer() + runtime_hle_tsd_off) = top & ~(uintptr_t)15;
}

void runtime_keys_init(void) {
    if (keys_ready) return;
    for (unsigned i = 0; i < 8; i++) {
        if (pthread_key_create(&runtime_keys[i], NULL) != 0 || !runtime_keys[i]) {
            fprintf(stderr, "[hades] pthread_key_create failed\n");
            exit(1);
        }
    }
    runtime_hle_tsd_off = (uint64_t)runtime_keys[4] * 8;
    if (pthread_key_create(&env_key, env_destroy) != 0) {
        fprintf(stderr, "[hades] environment key failed\n");
        exit(1);
    }
    keys_ready = 1;
}

void runtime_thread_env_init(void) {
    ThreadEnv *e = calloc(1, sizeof *e);
    if (!e) exit(1);
    e->tls = calloc(1, 8192);
    e->tlr = calloc(1, 0x2000);
    e->dummy = calloc(1, 0x400);
    e->stack = mmap(NULL, HOST_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    e->gstack = mmap(NULL, GUEST_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (!e->tls || !e->tlr || !e->dummy || e->stack == MAP_FAILED || e->gstack == MAP_FAILED) {
        fprintf(stderr, "[hades] thread environment allocation failed\n");
        exit(1);
    }
    memcpy((uint8_t *)e->tlr + 0x1f8, &e->dummy, 8);
    /* Horizon's thread trampoline (sdk+0xb3b50) reads the guest TLS pointer from TLR+0x1f0 and
     * stores it into TPIDR_EL0; without it the new thread's TLS is null. */
    memcpy((uint8_t *)e->tlr + 0x1f0, &e->tls, 8);
    pthread_setspecific(env_key, e);
    pthread_setspecific(runtime_keys[0], NULL);
    pthread_setspecific(runtime_keys[1], e->tls);
    pthread_setspecific(runtime_keys[2], e->tlr);
    pthread_setspecific(runtime_keys[3], (void *)runtime_gate);
    if ((thread_pointer() & 7) != 0) {
        fprintf(stderr, "[hades] unaligned Darwin TSD\n");
        exit(1);
    }
    runtime_hle_stack_set((uintptr_t)e->stack + HOST_STACK_SIZE - 64);
    /* Give this thread its own signal alt stack so a crash here (even with a bad guest sp) is
     * caught and reported instead of dying silently. */
    {
        static __thread char alt[64 * 1024];
        stack_t ss = {0};
        ss.ss_sp = alt; ss.ss_size = sizeof alt;
        sigaltstack(&ss, NULL);
    }
}

/* Top of this thread's large guest stack (see GUEST_STACK_SIZE), or 0 if not set up. */
void *runtime_thread_guest_stack(void) {
    ThreadEnv *e = pthread_getspecific(env_key);
    if (!e || !e->gstack) return NULL;
    return (uint8_t *)e->gstack + GUEST_STACK_SIZE - 16;
}

void runtime_thread_init(void) {
    runtime_keys_init();
    runtime_thread_env_init();
}

/* The SDK calls nn::init::Start with the handle of the thread that runs the game. */
uint32_t svc_thread_main_init(void) {
    return 0x100;   /* synthetic: 0x100 is the host's own thread */
}
