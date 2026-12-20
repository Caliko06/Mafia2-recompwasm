// The OS surface of the GOG images (common.dll, GOG's Steam API shim, and Galaxy.dll, the GOG Galaxy SDK it imports),
// answered as a real offline Windows PC with no GOG Galaxy client installed: documented failure codes, never forged
// success (census/gog-startup.md section 4). Winsock is the offline model in host/mafia.c (ws2_32 entries there).
// The default GOG target no longer lifts those two images (tools/recomp/target.py, census/fn/gog/p6-common-host.md):
// mafia2.exe's 18 common.dll imports are host entries in host/mafia.c. These entries are reached only by a
// RN_GOG_WRAPPER=keep build, kept for oracle comparisons.
// Entries are added when a run reaches them; RN_IMPORTS=1 lists the unbound ones.
#include <unistd.h>
#ifdef __APPLE__
#include <sys/random.h>         // getentropy (emscripten and glibc: unistd.h)
#endif
#include "host.h"

static void random_bytes(uint8_t *p, uint32_t n) {
    while (n) { uint32_t k = n > 256 ? 256 : n; if (getentropy(p, k)) abort(); p += k; n -= k; }
}

// ---- advapi32 service control manager: the SCM answers; the "GalaxyCommunication" service is not installed ----
// SC_HANDLEs are opaque pointers (not kernel handles): a small guest block each.
static uint32_t OpenSCManagerA_(Ctx *c) {
    uint32_t h = guest_alloc(16);
    rn_log("OpenSCManagerA(%s, access %#x) -> %08x", ARG(0) ? G(ARG(0)) : "local", ARG(2), h);
    if (!h) set_error(c, 8);
    return h;
}
static uint32_t OpenServiceA_(Ctx *c) {
    rn_log("OpenServiceA(%s) -> NULL, ERROR_SERVICE_DOES_NOT_EXIST", ARG(1) ? G(ARG(1)) : "(null)");
    set_error(c, 1060);
    return 0;
}
static uint32_t CloseServiceHandle_(Ctx *c) {
    if (!ARG(0)) { set_error(c, 6); return 0; }
    guest_free(ARG(0));
    return 1;
}
// Only reachable with a service handle, which OpenServiceA never returns here.
static uint32_t no_service_(Ctx *c) { set_error(c, 6); return 0; }       // ERROR_INVALID_HANDLE

// ---- CryptoAPI (advapi32): the base provider's RNG ----
static uint32_t CryptAcquireContextA_(Ctx *c) {
    uint32_t out = ARG(0), flags = ARG(4);
    if (!out) { set_error(c, 87); return 0; }
    if (flags & 8) { set_error(c, 0x8009000f); return 0; }                // CRYPT_NEWKEYSET: NTE_EXISTS for the default set
    uint32_t h = guest_alloc(16);
    st(c, out, h, 4);
    return h != 0;
}
static uint32_t CryptReleaseContext_(Ctx *c) { if (!ARG(0)) { set_error(c, 87); return 0; } guest_free(ARG(0)); return 1; }
static uint32_t CryptGenRandom_(Ctx *c) {
    if (!ARG(0)) { set_error(c, 87); return 0; }
    random_bytes((uint8_t *)G(ARG(2)), ARG(1));
    return 1;
}

// ---- bcrypt.dll (CNG): NTSTATUS results ----
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_NOT_FOUND 0xc0000225u
static void wide_to(Ctx *c, uint32_t w, char *out, size_t n) {
    size_t k = 0;
    for (; w && k + 1 < n && ld(c, w + 2 * (uint32_t)k, 2); k++) out[k] = (char)ld(c, w + 2 * (uint32_t)k, 2);
    out[k] = 0;
}
// BCryptOpenAlgorithmProvider(&h, algId, impl, flags): the Microsoft primitive provider has these algorithms.
static uint32_t BCryptOpenAlgorithmProvider_(Ctx *c) {
    static const char *const algs[] = {"RNG", "SHA1", "SHA256", "SHA384", "SHA512", "MD5", "AES", "RSA", "ECDH_P256",
                                       "ECDSA_P256", "ECDH_P384", "ECDSA_P384", "HMAC"};   // documented CNG algorithm ids
    char id[32];
    wide_to(c, ARG(1), id, sizeof id);
    if (!ARG(0) || !ARG(1)) return STATUS_INVALID_PARAMETER;
    int known = 0;
    for (size_t k = 0; k < sizeof algs / sizeof algs[0]; k++) if (!strcmp(id, algs[k])) known = 1;
    rn_log("BCryptOpenAlgorithmProvider(%s, flags %#x)%s", id, ARG(3), known ? "" : " -> STATUS_NOT_FOUND");
    if (!known) return STATUS_NOT_FOUND;
    uint32_t h = guest_alloc(64);
    snprintf(G(h), 32, "%s", id);
    st(c, ARG(0), h, 4);
    return STATUS_SUCCESS;
}
static uint32_t BCryptCloseAlgorithmProvider_(Ctx *c) { if (!ARG(0)) return STATUS_INVALID_PARAMETER; guest_free(ARG(0)); return 0; }
// BCryptGenRandom(alg, buf, n, flags): BCRYPT_USE_SYSTEM_PREFERRED_RNG (2) allows a NULL algorithm handle.
static uint32_t BCryptGenRandom_(Ctx *c) {
    if (!ARG(0) && !(ARG(3) & 2)) return 0xc0000008u;                    // STATUS_INVALID_HANDLE
    if (!ARG(1) && ARG(2)) return STATUS_INVALID_PARAMETER;
    random_bytes((uint8_t *)G(ARG(1)), ARG(2));
    return STATUS_SUCCESS;
}

const Api galaxy_apis[] = {
    {"advapi32.dll", "OpenSCManagerA", 3, OpenSCManagerA_}, {"advapi32.dll", "OpenServiceA", 3, OpenServiceA_},
    {"advapi32.dll", "CloseServiceHandle", 1, CloseServiceHandle_}, {"advapi32.dll", "StartServiceA", 3, no_service_},
    {"advapi32.dll", "QueryServiceStatus", 2, no_service_}, {"advapi32.dll", "ControlService", 3, no_service_},
    {"advapi32.dll", "CryptAcquireContextA", 5, CryptAcquireContextA_}, {"advapi32.dll", "CryptReleaseContext", 2, CryptReleaseContext_},
    {"advapi32.dll", "CryptGenRandom", 3, CryptGenRandom_},
    {"bcrypt.dll", "BCryptOpenAlgorithmProvider", 4, BCryptOpenAlgorithmProvider_},
    {"bcrypt.dll", "BCryptCloseAlgorithmProvider", 2, BCryptCloseAlgorithmProvider_},
    {"bcrypt.dll", "BCryptGenRandom", 4, BCryptGenRandom_},
};
const int galaxy_api_count = sizeof galaxy_apis / sizeof galaxy_apis[0];
