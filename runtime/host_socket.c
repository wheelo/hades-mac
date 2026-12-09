/* Host stand-ins for nn::socket, so the game's networking layer starts and runs without
 * bsd:u / the DNS resolver / the socket memory pool.
 *
 * Provenance: this mirrors repo_backup/NSD3Recomp/src/nn/socket/socket.cpp. NSD3Recomp does
 * not satisfy the console's BSD service at all — it reimplements the whole nn::socket API so
 * that behaviour is "a console with no network attached": sockets can be created and set up,
 * what is sent goes nowhere, nothing ever arrives, connect fails with ENETUNREACH, name lookups
 * fail with EAI_AGAIN. nn::socket::Initialize just succeeds. That is the same trade-off this
 * offline port needs (the real SDK path asserts in InitializeCommon without a working bsd:u).
 *
 * The loader redirects the main module's `_ZN2nn6socket*` imports to these functions, so the
 * SDK's own (asserting) implementations are never entered. Signatures follow the AAPCS64 shapes
 * the mangled symbols imply; return widths use `long`/`unsigned long` where the SDK uses
 * ssize_t/size_t (64-bit on AArch64). */
#include <stdint.h>
#include <string.h>
#include <time.h>

#define SOCK_EAGAIN      11
#define SOCK_ENETUNREACH 101
#define SOCK_EAI_AGAIN   2

static _Thread_local int g_last_error;
static int g_next_socket = 3;

static int sock_fail(int error) { g_last_error = error; return -1; }

static uint32_t s_Initialize(const void *config) { (void)config; return 0; }
static uint32_t s_Finalize(void) { return 0; }

static uint32_t s_InetHtonl(uint32_t v) { return __builtin_bswap32(v); }
static uint16_t s_InetHtons(uint16_t v) { return __builtin_bswap16(v); }
static uint32_t s_InetNtohl(uint32_t v) { return __builtin_bswap32(v); }
static uint16_t s_InetNtohs(uint16_t v) { return __builtin_bswap16(v); }

static int s_Socket(int domain, int type, int protocol) {
    (void)domain; (void)type; (void)protocol;
    return __atomic_fetch_add(&g_next_socket, 1, __ATOMIC_RELAXED) & 1023;
}
static int s_Close(int s) { (void)s; return 0; }
static int s_Bind(int s, const void *addr, uint32_t size) { (void)s; (void)addr; (void)size; return 0; }
static int s_Connect(int s, const void *addr, uint32_t size) { (void)s; (void)addr; (void)size; return sock_fail(SOCK_ENETUNREACH); }
static int s_Fcntl(int s, int cmd, ...) { (void)s; (void)cmd; return 0; }
static int s_SetSockOpt(int s, int level, int opt, const void *val, uint32_t len) { (void)s; (void)level; (void)opt; (void)val; (void)len; return 0; }
static int s_GetSockOpt(int s, int level, int opt, void *val, uint32_t *len) { (void)s; (void)level; (void)opt; (void)val; (void)len; return 0; }

/* Nothing ever becomes ready: sleep as asked (briefly, so no caller spins) and report timeout. */
static int s_Poll(void *fds, unsigned long nfds, int timeout_ms) {
    (void)fds; (void)nfds;
    struct timespec wait = { 0, (long)((timeout_ms < 0 || timeout_ms > 50 ? 50 : timeout_ms) * 1000000L) };
    nanosleep(&wait, NULL);
    return 0;
}
static int s_Select(int nfds, void *r, void *w, void *e, void *timeout) { (void)nfds; (void)r; (void)w; (void)e; (void)timeout; return 0; }

static long s_Recv(int s, void *buf, unsigned long size, int flags) { (void)s; (void)buf; (void)size; (void)flags; return sock_fail(SOCK_EAGAIN); }
static long s_RecvFrom(int s, void *buf, unsigned long size, int flags, void *from, uint32_t *from_size) {
    (void)s; (void)buf; (void)size; (void)flags; (void)from; (void)from_size;
    return sock_fail(SOCK_EAGAIN);
}
static long s_Send(int s, const void *buf, unsigned long size, int flags) { (void)s; (void)buf; (void)flags; return (long)size; }
static long s_SendTo(int s, const void *buf, unsigned long size, int flags, const void *to, uint32_t to_size) {
    (void)s; (void)buf; (void)flags; (void)to; (void)to_size; return (long)size;
}
static int s_Accept(int s, void *addr, uint32_t *size) { (void)s; (void)addr; (void)size; return -1; }
static int s_Listen(int s, int backlog) { (void)s; (void)backlog; return 0; }
static int s_Shutdown(int s, int how) { (void)s; (void)how; return 0; }

static int s_GetLastErrno(void) { return g_last_error; }
static void *s_GetHostByName(const char *name) { (void)name; return NULL; }
static int s_GetAddrInfo(const char *node, const char *service, const void *hints, void **result) {
    (void)node; (void)service; (void)hints;
    if (result) *result = NULL;
    return SOCK_EAI_AGAIN;
}
static void s_FreeAddrInfo(void *ai) { (void)ai; }

/* "1.2.3.4" <-> four bytes, IPv4 (family 2) only, as inet_pton/inet_ntop return. */
static int s_InetPton(int family, const char *text, void *out) {
    if (family != 2 || !text || !out) return family == 2 ? 0 : -1;
    unsigned char bytes[4];
    for (int i = 0; i < 4; i++) {
        if (*text < '0' || *text > '9') return 0;
        unsigned value = 0;
        while (*text >= '0' && *text <= '9') {
            value = value * 10 + (unsigned)(*text++ - '0');
            if (value > 255) return 0;
        }
        bytes[i] = (unsigned char)value;
        if (i < 3 && *text++ != '.') return 0;
    }
    if (*text) return 0;
    memcpy(out, bytes, 4);
    return 1;
}

static void format_ipv4(const unsigned char *b, char *out, unsigned int size) {
    char text[16];
    int n = 0;
    for (int i = 0; i < 4; i++) {
        unsigned v = b[i];
        if (v >= 100) text[n++] = (char)('0' + v / 100);
        if (v >= 10) text[n++] = (char)('0' + v / 10 % 10);
        text[n++] = (char)('0' + v % 10);
        text[n++] = i < 3 ? '.' : '\0';
    }
    for (unsigned int i = 0; i < size; i++) out[i] = i < (unsigned int)n ? text[i] : '\0';
    if (size) out[size - 1] = '\0';
}

static const char *s_InetNtop(int family, const void *addr, char *out, uint32_t size) {
    if (family != 2 || !addr || !out || size < 16) return NULL;
    format_ipv4((const unsigned char *)addr, out, size);
    return out;
}
static char *s_InetNtoa(uint32_t addr) {
    static char text[16];
    format_ipv4((const unsigned char *)&addr, text, sizeof text);
    return text;
}

/* Map a mangled nn::socket symbol to its host stand-in, or NULL to fall back to the SDK. */
typedef struct { const char *name; void *fn; } NnSocketEntry;

void *nnsocket_symbol(const char *name) {
    static const NnSocketEntry table[] = {
        { "_ZN2nn6socket10InitializeERKNS0_6ConfigE", (void *)s_Initialize },
        { "_ZN2nn6socket8FinalizeEv",                 (void *)s_Finalize },
        { "_ZN2nn6socket9InetHtonlEj",                (void *)s_InetHtonl },
        { "_ZN2nn6socket9InetHtonsEt",                (void *)s_InetHtons },
        { "_ZN2nn6socket9InetNtohlEj",                (void *)s_InetNtohl },
        { "_ZN2nn6socket9InetNtohsEt",                (void *)s_InetNtohs },
        { "_ZN2nn6socket6SocketEiii",                 (void *)s_Socket },
        { "_ZN2nn6socket5CloseEi",                    (void *)s_Close },
        { "_ZN2nn6socket4BindEiPK8sockaddrj",         (void *)s_Bind },
        { "_ZN2nn6socket7ConnectEiPK8sockaddrj",      (void *)s_Connect },
        { "_ZN2nn6socket5FcntlEiiz",                  (void *)s_Fcntl },
        { "_ZN2nn6socket10SetSockOptEiiiPKvj",        (void *)s_SetSockOpt },
        { "_ZN2nn6socket10GetSockOptEiiiPvPj",        (void *)s_GetSockOpt },
        { "_ZN2nn6socket4PollEP6pollfdmi",            (void *)s_Poll },
        { "_ZN2nn6socket6SelectEiP6fd_setS2_S2_P7timeval", (void *)s_Select },
        { "_ZN2nn6socket4RecvEiPvmi",                 (void *)s_Recv },
        { "_ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj", (void *)s_RecvFrom },
        { "_ZN2nn6socket4SendEiPKvmi",                (void *)s_Send },
        { "_ZN2nn6socket6SendToEiPKvmiPK8sockaddrj",  (void *)s_SendTo },
        { "_ZN2nn6socket6AcceptEiP8sockaddrPj",       (void *)s_Accept },
        { "_ZN2nn6socket6ListenEii",                  (void *)s_Listen },
        { "_ZN2nn6socket8ShutdownEii",                (void *)s_Shutdown },
        { "_ZN2nn6socket12GetLastErrnoEv",            (void *)s_GetLastErrno },
        { "_ZN2nn6socket13GetHostByNameEPKc",         (void *)s_GetHostByName },
        { "_ZN2nn6socket11GetAddrInfoEPKcS2_PK8addrinfoPPS3_", (void *)s_GetAddrInfo },
        { "_ZN2nn6socket12FreeAddrInfoEP8addrinfo",   (void *)s_FreeAddrInfo },
        { "_ZN2nn6socket8InetPtonEiPKcPv",            (void *)s_InetPton },
        { "_ZN2nn6socket8InetNtopEiPKvPcj",           (void *)s_InetNtop },
        { "_ZN2nn6socket8InetNtoaE7in_addr",          (void *)s_InetNtoa },
    };
    for (unsigned i = 0; i < sizeof table / sizeof *table; i++)
        if (!strcmp(name, table[i].name)) return table[i].fn;
    return NULL;
}
