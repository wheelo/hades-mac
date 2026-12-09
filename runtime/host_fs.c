/* Host stand-ins for nn::fs, so the game's file layer runs without fsp-srv.
 *
 * Provenance: mirrors repo_backup/NSD3Recomp/src/nn/fs/fs.cpp. The game names files as
 * "<mount>:/path"; each mount maps to a host folder:
 *   MountRom(name)      -> <game root>/romfs        (read-only game data; default "game/romfs")
 *   MountSaveData(name) -> <save root>/<user id>    (default "save/<id>")
 * The base game's CPKs are loose files in the RomFS (no data.d3pack), so plain host file I/O
 * is enough. The loader redirects the main module's `_ZN2nn2fs*` imports here, so the SDK's
 * own nn::fs (which aborts in IsAbortNeeded on a bad fsp result) is never entered; a missing
 * file simply returns PathNotFound and the caller decides.
 *
 * Override roots with HADES_GAME_ROOT / HADES_SAVE_ROOT; set HADES_FS_TRACE=1 to log opens/folders. */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#ifndef O_BINARY
#define O_BINARY 0
#endif

/* nn::Result: module 2 is the file system. Success is 0. */
#define FS_OK            0u
#define FS_PATH_NOT_FOUND (2u | (1u << 9))
#define FS_PATH_EXISTS    (2u | (2u << 9))
#define FS_NOT_MOUNTED    (2u | (6001u << 9))
#define FS_UNEXPECTED     (2u | (5000u << 9))

typedef struct { int fd; long long size; } HFile;
typedef struct {
    int count, next;
    struct { char name[256]; long long size; int isdir; } *e;
} HDir;

typedef struct { char name[64]; char folder[1024]; } Mount;
static Mount g_mounts[16];
static int g_nmounts;
/* Lightweight progress counter (HADES_FS_STATS), so the loader can be observed without the per-call
 * overhead of HADES_FS_TRACE (which perturbs the asynchronous loader's timing). */
static unsigned long g_reads, g_bytes;
static int fs_stats(void) { return getenv("HADES_FS_STATS") != NULL; }
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *game_root(void) { const char *r = getenv("HADES_GAME_ROOT"); return r ? r : "game"; }
static const char *save_root(void) { const char *r = getenv("HADES_SAVE_ROOT"); return r ? r : "save"; }
static int fs_trace(void) { return getenv("HADES_FS_TRACE") != NULL; }

static uint32_t from_errno(void) {
    if (errno == ENOENT || errno == ENOTDIR) return FS_PATH_NOT_FOUND;
    if (errno == EEXIST || errno == ENOTEMPTY) return FS_PATH_EXISTS;
    return FS_UNEXPECTED;
}

static void make_dirs(const char *path) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    mkdir(tmp, 0777);
}

/* "<mount>:/a/b" -> "<folder>/a/b". Returns 0 if the mount name is unknown. */
static int resolve(const char *path, char *out, unsigned n) {
    const char *colon = strchr(path, ':');
    if (!colon) { if (fs_trace()) fprintf(stderr, "[fs] %s (no mount)\n", path); return 0; }
    unsigned len = (unsigned)(colon - path);
    const char *folder = NULL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nmounts; i++)
        if (strlen(g_mounts[i].name) == len && !strncmp(g_mounts[i].name, path, len)) { folder = g_mounts[i].folder; break; }
    pthread_mutex_unlock(&g_lock);
    if (!folder) {
        /* The game uses "data:" (and the SDK default is "romfs:") for the game's own RomFS. */
        static char romfs[1100];
        if ((len == 4 && !strncmp(path, "data", 4)) || (len == 5 && !strncmp(path, "romfs", 5))) {
            snprintf(romfs, sizeof romfs, "%s/romfs", game_root());
            folder = romfs;
        } else {
            if (fs_trace()) fprintf(stderr, "[fs] %s (not mounted)\n", path);
            return 0;
        }
    }
    const char *rest = colon + 1;
    while (*rest == '/') rest++;
    snprintf(out, n, "%s/%s", folder, rest);
    for (char *p = out; *p; p++) if (*p == '\\') *p = '/';
    return 1;
}

static void mount(const char *name, const char *folder) {
    pthread_mutex_lock(&g_lock);
    int slot = -1;
    for (int i = 0; i < g_nmounts; i++) if (!strcmp(g_mounts[i].name, name)) { slot = i; break; }
    if (slot < 0 && g_nmounts < 16) slot = g_nmounts++;
    if (slot >= 0) { snprintf(g_mounts[slot].name, sizeof g_mounts[slot].name, "%s", name);
                     snprintf(g_mounts[slot].folder, sizeof g_mounts[slot].folder, "%s", folder); }
    pthread_mutex_unlock(&g_lock);
    if (fs_trace()) fprintf(stderr, "[fs] mount \"%s\" -> %s\n", name, folder);
}

static void save_folder(const void *uid, char *out, unsigned n) {
    const uint64_t *u = (const uint64_t *)uid;
    char id[40];
    snprintf(id, sizeof id, "%016llx%016llx", (unsigned long long)u[1], (unsigned long long)u[0]);
    snprintf(out, n, "%s/%s", save_root(), id);
}

/* ---- mounting ---- */
/* The game allocates a real cache of this size and passes it to MountRom; returning 0 made the
 * mounted accessor unusable. A console reports a nonzero RomFS cache size. */
static uint32_t f_QueryMountRomCacheSize(unsigned long *size) { *size = 0x40000; return FS_OK; }
static uint32_t f_MountRom(const char *name, void *cache, unsigned long size) {
    (void)cache; (void)size;
    char folder[1100]; snprintf(folder, sizeof folder, "%s/romfs", game_root());
    mount(name, folder);
    return FS_OK;
}
static uint32_t f_Unmount(const char *name) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nmounts; i++) if (!strcmp(g_mounts[i].name, name)) { g_mounts[i] = g_mounts[--g_nmounts]; break; }
    pthread_mutex_unlock(&g_lock);
    return FS_OK;
}
static uint32_t f_Commit(const char *name) { (void)name; return FS_OK; }
static uint32_t f_QueryMountAddOnContentCacheSize(unsigned long *size, int index) { (void)index; *size = 0; return FS_OK; }
static uint32_t f_MountAddOnContent(const char *name, int index, void *cache, unsigned long size) {
    (void)name; (void)index; (void)cache; (void)size; return FS_PATH_NOT_FOUND;
}

/* ---- save data ---- */
static uint32_t f_EnsureSaveData(const void *uid) { char f[1200]; save_folder(uid, f, sizeof f); make_dirs(f); return FS_OK; }
static uint8_t  f_IsSaveDataExisting(const void *uid) { char f[1200]; struct stat st; save_folder(uid, f, sizeof f); return stat(f, &st) == 0; }
static uint32_t f_MountSaveData(const char *name, const void *uid) {
    char f[1200]; save_folder(uid, f, sizeof f); make_dirs(f); mount(name, f); return FS_OK;
}

/* ---- files ---- */
static uint32_t f_OpenFile(void **out, const char *path, int mode) {
    char host[1200];
    if (!resolve(path, host, sizeof host)) return FS_NOT_MOUNTED;
    int fd = open(host, ((mode & 2) ? O_RDWR : O_RDONLY) | O_BINARY);
    if (fs_trace()) fprintf(stderr, "[fs] open %s%s\n", path, fd < 0 ? "  (not found)" : "");
    if (fd < 0) return from_errno();
    struct stat st; long long size = 0;
    if (fstat(fd, &st) == 0) size = st.st_size;
    HFile *h = malloc(sizeof *h); h->fd = fd; h->size = size;
    *out = h;
    return FS_OK;
}
static uint32_t f_CloseFile(void *h) { HFile *f = h; if (fs_trace()) fprintf(stderr, "[fs] close h=%p\n", h); if (f) { close(f->fd); free(f); } return FS_OK; }
static uint32_t f_FlushFile(void *h) { HFile *f = h; if (f) fsync(f->fd); return FS_OK; }
static uint32_t f_GetFileSize(long *out, void *h) { HFile *f = h; struct stat st; if (fstat(f->fd, &st) != 0) return from_errno(); *out = (long)st.st_size; if (fs_trace()) fprintf(stderr, "[fs] getsize h=%p -> %ld\n", h, *out); return FS_OK; }
static uint32_t f_ReadFile(unsigned long *out, void *h, long offset, void *buf, unsigned long size) {
    HFile *f = h; size_t done = 0;
    while (done < size) {
        ssize_t n = pread(f->fd, (char *)buf + done, size - done, (off_t)offset + (off_t)done);
        if (n < 0) return from_errno();
        if (n == 0) break;
        done += (size_t)n;
    }
    if (fs_trace()) fprintf(stderr, "[fs] read fd=%d off=%ld size=%lu got=%zu\n", f->fd, offset, size, done);
    if (getenv("HADES_FS_RET")) {
        static unsigned n; if (n < 12) { void *ra = __builtin_return_address(0);
            fprintf(stderr, "[fsret] #%u off=%ld size=%lu ra=%p\n", n++, offset, size, ra); }
    }
    if (fs_stats()) {
        unsigned long r = __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bytes, done, __ATOMIC_RELAXED);
        if ((r % 64u) == 0) fprintf(stderr, "[fsstat] reads=%lu bytes=%lu\n", r, g_bytes);
    }
    *out = done; return FS_OK;
}
static uint32_t f_WriteFile(void *h, long offset, const void *buf, unsigned long size, const void *opt) {
    (void)opt; HFile *f = h; size_t done = 0;
    while (done < size) {
        ssize_t n = pwrite(f->fd, (const char *)buf + done, size - done, (off_t)offset + (off_t)done);
        if (n < 0) return from_errno();
        done += (size_t)n;
    }
    return FS_OK;
}
static uint32_t f_CreateFile(const char *path, long size) {
    char host[1200];
    if (!resolve(path, host, sizeof host)) return FS_NOT_MOUNTED;
    int fd = open(host, O_CREAT | O_RDWR | O_BINARY, 0666);
    if (fd < 0) return from_errno();
    if (size > 0) ftruncate(fd, (off_t)size);
    close(fd);
    return FS_OK;
}
static uint32_t f_DeleteFile(const char *path) { char host[1200]; if (!resolve(path, host, sizeof host)) return FS_NOT_MOUNTED; return unlink(host) == 0 ? FS_OK : from_errno(); }
static uint32_t f_RenameFile(const char *from, const char *to) {
    char a[1200], b[1200];
    if (!resolve(from, a, sizeof a) || !resolve(to, b, sizeof b)) return FS_NOT_MOUNTED;
    return rename(a, b) == 0 ? FS_OK : from_errno();
}
static uint32_t f_CreateDirectory(const char *path) { char host[1200]; if (!resolve(path, host, sizeof host)) return FS_NOT_MOUNTED; make_dirs(host); return FS_OK; }
static uint32_t f_DeleteDirectory(const char *path) { char host[1200]; if (!resolve(path, host, sizeof host)) return FS_NOT_MOUNTED; return rmdir(host) == 0 ? FS_OK : from_errno(); }
static void rm_rf(const char *path) {
    DIR *d = opendir(path);
    if (!d) { unlink(path); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[1400]; snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        struct stat st; if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) rm_rf(child); else unlink(child);
    }
    closedir(d); rmdir(path);
}
static uint32_t f_DeleteDirectoryRecursively(const char *path) { char host[1200]; if (!resolve(path, host, sizeof host)) return FS_NOT_MOUNTED; rm_rf(host); return FS_OK; }

/* ---- directories ---- */
static uint32_t f_OpenDirectory(void **out, const char *path, int mode) {
    char host[1200];
    if (!resolve(path, host, sizeof host)) return FS_NOT_MOUNTED;
    DIR *d = opendir(host);
    if (fs_trace()) fprintf(stderr, "[fs] folder %s -> %s%s\n", path, host, d ? "" : "  (not found)");
    if (!d) return from_errno();
    HDir *h = calloc(1, sizeof *h);
    h->e = calloc(4096, sizeof *h->e);
    struct dirent *e;
    while ((e = readdir(d)) && h->count < 4096) {
        if (e->d_name[0] == '.') continue;   /* ".", "..", .DS_Store */
        char c[1400]; snprintf(c, sizeof c, "%s/%s", host, e->d_name);
        struct stat st; if (stat(c, &st) != 0) continue;
        int folder = S_ISDIR(st.st_mode);
        if ((folder && (mode & 1)) || (!folder && (mode & 2))) {
            snprintf(h->e[h->count].name, sizeof h->e[h->count].name, "%s", e->d_name);
            h->e[h->count].isdir = folder;
            h->e[h->count].size = folder ? 0 : (long long)st.st_size;
            h->count++;
        }
    }
    closedir(d);
    *out = h;
    return FS_OK;
}
static uint32_t f_CloseDirectory(void *h) { HDir *d = h; if (d) { free(d->e); free(d); } return FS_OK; }
static uint32_t f_GetDirectoryEntryCount(long *out, void *h) { HDir *d = h; *out = d ? d->count - d->next : 0; return FS_OK; }
static uint32_t f_ReadDirectory(long *out, void *entries, void *h, long count) {
    HDir *d = h;
    uint8_t *base = entries;
    long n = 0;
    while (d && n < count && d->next < d->count) {
        uint8_t *e = base + (size_t)n * 0x310;
        memset(e, 0, 0x310);
        snprintf((char *)e, 769, "%s", d->e[d->next].name);   /* name[769] at +0 */
        e[0x304] = d->e[d->next].isdir ? 0 : 1;               /* directoryEntryType at +0x304 */
        *(int64_t *)(e + 0x308) = d->e[d->next].size;         /* fileSize at +0x308 */
        d->next++; n++;
    }
    *out = n;
    return FS_OK;
}

typedef struct { const char *name; void *fn; } FsEntry;
void *nfs_symbol(const char *name) {
    static const FsEntry t[] = {
        { "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci",              (void *)f_OpenFile },
        { "_ZN2nn2fs9CloseFileENS0_10FileHandleE",                  (void *)f_CloseFile },
        { "_ZN2nn2fs9FlushFileENS0_10FileHandleE",                  (void *)f_FlushFile },
        { "_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm",             (void *)f_ReadFile },
        { "_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", (void *)f_WriteFile },
        { "_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE",             (void *)f_GetFileSize },
        { "_ZN2nn2fs10CreateFileEPKcl",                             (void *)f_CreateFile },
        { "_ZN2nn2fs10DeleteFileEPKc",                              (void *)f_DeleteFile },
        { "_ZN2nn2fs10RenameFileEPKcS2_",                           (void *)f_RenameFile },
        { "_ZN2nn2fs15CreateDirectoryEPKc",                         (void *)f_CreateDirectory },
        { "_ZN2nn2fs15DeleteDirectoryEPKc",                         (void *)f_DeleteDirectory },
        { "_ZN2nn2fs26DeleteDirectoryRecursivelyEPKc",              (void *)f_DeleteDirectoryRecursively },
        { "_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci",   (void *)f_OpenDirectory },
        { "_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE",       (void *)f_CloseDirectory },
        { "_ZN2nn2fs22GetDirectoryEntryCountEPlNS0_15DirectoryHandleE", (void *)f_GetDirectoryEntryCount },
        { "_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", (void *)f_ReadDirectory },
        { "_ZN2nn2fs8MountRomEPKcPvm",                              (void *)f_MountRom },
        { "_ZN2nn2fs22QueryMountRomCacheSizeEPm",                   (void *)f_QueryMountRomCacheSize },
        { "_ZN2nn2fs7UnmountEPKc",                                  (void *)f_Unmount },
        { "_ZN2nn2fs6CommitEPKc",                                   (void *)f_Commit },
        { "_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE",         (void *)f_MountSaveData },
        { "_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE",           (void *)f_EnsureSaveData },
        { "_ZN2nn2fs18IsSaveDataExistingERKNS_7account3UidE",       (void *)f_IsSaveDataExisting },
        { "_ZN2nn2fs17MountAddOnContentEPKciPvm",                   (void *)f_MountAddOnContent },
        { "_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmi",         (void *)f_QueryMountAddOnContentCacheSize },
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++)
        if (!strcmp(name, t[i].name)) return t[i].fn;
    return NULL;
}
