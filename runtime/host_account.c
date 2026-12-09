/* Host stand-ins for nn::account (user profiles), so the game's account layer runs without the
 * console's account service. Provenance: repo_backup/NSD3Recomp/src/nn/account/account.cpp.
 *
 * One local user, profile 1 (its save folder is the game's; the keyboard/first pad signs in as
 * it). There is no Nintendo network account, so the network-account calls report "not available"
 * (Result module 124, description 100) and IsNetworkServiceAccountAvailable is false. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

typedef struct { uint64_t data[2]; } Uid;           /* nn::account::Uid */
typedef struct { uint64_t data[2]; uintptr_t context; } UserHandle;
typedef struct { char name[0x21]; } Nickname;
typedef struct { uintptr_t storage[4]; } AsyncContext;  /* 0x20 bytes */

#define LOCAL_UID_DATA0 1ull
#define LOCAL_UID_DATA1 0x4433000000000000ull
#define NO_NETWORK_ACCOUNT (124u | (100u << 9))   /* Result: module 124, "not available" */

static Uid local_user(void) { Uid u; u.data[0] = LOCAL_UID_DATA0; u.data[1] = LOCAL_UID_DATA1; return u; }

static uint32_t a_Initialize(void) { return 0; }

static uint32_t a_ListAllUsers(int *count, Uid *users, int capacity) {
    *count = 0;
    if (capacity > 0) { users[0] = local_user(); *count = 1; }
    return 0;
}

static uint32_t a_OpenUser(UserHandle *out, const Uid *user) {
    out->data[0] = user->data[0]; out->data[1] = user->data[1]; out->context = 0;
    return 0;
}
static uint32_t a_OpenPreselectedUser(UserHandle *out) { Uid u = local_user(); return a_OpenUser(out, &u); }
static void     a_CloseUser(const UserHandle *h) { (void)h; }
static uint32_t a_GetUserId(Uid *out, const UserHandle *h) { out->data[0] = h->data[0]; out->data[1] = h->data[1]; return 0; }

static uint32_t a_GetNickname(Nickname *out, const Uid *user) {
    (void)user;
    memset(out, 0, sizeof *out);
    const char *name = getenv("D3_PLAYER_NAME");
    if (!name || !*name) name = "Player";
    strncpy(out->name, name, sizeof(out->name) - 1);
    return 0;
}

static uint32_t a_ShowUserSelector(Uid *out, const void *settings) { (void)settings; *out = local_user(); return 0; }

static uint32_t a_IsNetworkServiceAccountAvailable(uint8_t *available, const UserHandle *h) { (void)h; *available = 0; return 0; }
static uint32_t a_GetNetworkServiceAccountId(void *id, const UserHandle *h) { (void)id; (void)h; return NO_NETWORK_ACCOUNT; }
static uint32_t a_EnsureNetworkServiceAccountAvailable(const UserHandle *h) { (void)h; return NO_NETWORK_ACCOUNT; }
static uint32_t a_LoadNetworkServiceAccountIdTokenCache(unsigned long *a, char *b, unsigned long c, const UserHandle *h) { (void)a;(void)b;(void)c;(void)h; return NO_NETWORK_ACCOUNT; }
static uint32_t a_ShowLicenseRequirementsForNetworkService(const UserHandle *h) { (void)h; return NO_NETWORK_ACCOUNT; }
static uint32_t a_EnsureNetworkServiceAccountIdTokenCacheAsync(AsyncContext *ctx, const UserHandle *h) { (void)ctx; (void)h; return NO_NETWORK_ACCOUNT; }

static void     ac_Ctor(AsyncContext *ctx) { memset(ctx, 0, sizeof *ctx); }
static void     ac_Dtor(AsyncContext *ctx) { (void)ctx; }
static uint32_t ac_HasDone(AsyncContext *ctx, uint8_t *done) { (void)ctx; *done = 1; return 0; }
static uint32_t ac_GetResult(AsyncContext *ctx) { (void)ctx; return NO_NETWORK_ACCOUNT; }

typedef struct { const char *name; void *fn; } AccEntry;
void *naccount_symbol(const char *name) {
    static const AccEntry t[] = {
        { "_ZN2nn7account10InitializeEv", (void *)a_Initialize },
        { "_ZN2nn7account12ListAllUsersEPiPNS0_3UidEi", (void *)a_ListAllUsers },
        { "_ZN2nn7account8OpenUserEPNS0_10UserHandleERKNS0_3UidE", (void *)a_OpenUser },
        { "_ZN2nn7account19OpenPreselectedUserEPNS0_10UserHandleE", (void *)a_OpenPreselectedUser },
        { "_ZN2nn7account9CloseUserERKNS0_10UserHandleE", (void *)a_CloseUser },
        { "_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE", (void *)a_GetUserId },
        { "_ZN2nn7account11GetNicknameEPNS0_8NicknameERKNS0_3UidE", (void *)a_GetNickname },
        { "_ZN2nn7account16ShowUserSelectorEPNS0_3UidERKNS0_21UserSelectionSettingsE", (void *)a_ShowUserSelector },
        { "_ZN2nn7account32IsNetworkServiceAccountAvailableEPbRKNS0_10UserHandleE", (void *)a_IsNetworkServiceAccountAvailable },
        { "_ZN2nn7account26GetNetworkServiceAccountIdEPNS0_23NetworkServiceAccountIdERKNS0_10UserHandleE", (void *)a_GetNetworkServiceAccountId },
        { "_ZN2nn7account36EnsureNetworkServiceAccountAvailableERKNS0_10UserHandleE", (void *)a_EnsureNetworkServiceAccountAvailable },
        { "_ZN2nn7account37LoadNetworkServiceAccountIdTokenCacheEPmPcmRKNS0_10UserHandleE", (void *)a_LoadNetworkServiceAccountIdTokenCache },
        { "_ZN2nn7account40ShowLicenseRequirementsForNetworkServiceERKNS0_10UserHandleE", (void *)a_ShowLicenseRequirementsForNetworkService },
        { "_ZN2nn7account44EnsureNetworkServiceAccountIdTokenCacheAsyncEPNS0_12AsyncContextERKNS0_10UserHandleE", (void *)a_EnsureNetworkServiceAccountIdTokenCacheAsync },
        { "_ZN2nn7account12AsyncContextC1Ev", (void *)ac_Ctor },
        { "_ZN2nn7account12AsyncContextD1Ev", (void *)ac_Dtor },
        { "_ZN2nn7account12AsyncContext7HasDoneEPb", (void *)ac_HasDone },
        { "_ZN2nn7account12AsyncContext9GetResultEv", (void *)ac_GetResult },
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (!strcmp(name, t[i].name)) return t[i].fn;
    return NULL;
}
