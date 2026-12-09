/* Runtime types shared with the generated table (build/runtime_tables.h). */
#ifndef HADES_RUNTIME_H
#define HADES_RUNTIME_H
#include <stdint.h>
#include <stddef.h>

typedef struct { uint64_t where; uint32_t kind; uint32_t symbol; int64_t addend; } Reloc;
typedef struct { const char *name; uint64_t value, size; uint8_t defined, binding, type; } Symbol;
typedef struct { uint64_t ret, original; uint32_t timer, arg; } Gate;

typedef struct {
    const char *name;
    uint64_t file_size, text_end, ro_off, data_off, patch_off, key_off;
    const Symbol *symbols; uint32_t nsym;
    const Reloc *relocs; uint32_t nreloc;
    const Gate *gates; uint32_t ngate;
    uint64_t init, init_array, init_size;
    uint8_t *base;              /* mapped image */
    uint32_t *hash;             /* export hash (defined symbols only) */
    uint32_t hash_mask;
    unsigned resolved_cross, resolved_host, resolved_loader, resolved_external, resolved_weak, unresolved;
} Module;

/* Loader entry point (map, relocate, resolve; optionally start guest code). The command-line
 * binary and the .app front end both call this. */
int hades_loader_main(int argc, char **argv);

void *runtime_symbol(const char *name);
uint8_t *runtime_module_base(const char *name);
uint64_t runtime_now_ns(void);

#endif
