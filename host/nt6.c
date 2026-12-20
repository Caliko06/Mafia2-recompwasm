// The NT 6 (Vista and later) kernel32 surface, for targets whose OS profile is NT 6 (rn_winver >= 0x600: GOG).
// These names are what Galaxy.dll (the 2018 layer the default target no longer lifts, census/fn/gog/p6-common-host.md)
// statically imported: GetTickCount64, InitializeCriticalSectionEx, QueryFullProcessImageNameA and bcrypt.dll. Kept for
// RN_GOG_WRAPPER=keep; the 10-image build reaches them only if a shipped PhysX/APEX DLL asks. On an XP profile
// GetProcAddress hides every name here (nt6_hidden).
//
// Why these: the Wine oracle (Win10) answers non-NULL to every GetProcAddress probe of the VS2015+ CRTs of Galaxy.dll
// (+0x39b610..+0x39b991, +0x39d2d7..+0x39d2f3, +0x3a6f33, +0x3e28a3) and common.dll (+0xd305..+0xd686, +0x11b31, +0x1940f),
// and Galaxy then calls FlsAlloc, InitOnceExecuteOnce, WakeAllConditionVariable, SetWaitableTimerEx (5365 calls),
// GetLocaleInfoEx, LCMapStringEx and GetCurrentPackageId (oracle o5). With NULL answers the CRTs take their XP fallbacks
// (ConcRT events at Galaxy+0x39d33d instead of condition variables: port p8), a path no Windows that can load Galaxy runs.
// Names the oracle only probes and nobody calls before the first Present are in `declared`: GetProcAddress finds them and
// a call halts as a missing API (call_host), never a forged success.
#include <stdatomic.h>
#include <string.h>
#include <strings.h>
#include "host.h"

void host_wait(uint64_t deadline_us);   // host/threads.c: give up the GIL until some object changes or the deadline
void host_notify(void);

__attribute__((weak)) extern const uint32_t rn_winver;
__attribute__((weak)) const uint32_t rn_winver = 0x0501;     // tools/recomp/target.py WINVER (images.py); difftests: XP

#define INFINITE 0xffffffffu
static uint32_t tid(Ctx *c) { return ld(c, c->fs + 0x24, 4); }
static uint64_t deadline_of(uint32_t ms) { return ms == INFINITE ? 0 : now_us() + (uint64_t)ms * 1000 + (ms == 0); }
// Calls the host function `name` of kernel32 with its first stack argument replaced by v (restored after).
static uint32_t with_arg0(Ctx *c, const char *name, uint32_t v) {
    uint32_t slot = c->r[ESP] + 4, saved = ld(c, slot, 4);
    st(c, slot, v, 4);
    uint32_t r = find_api("kernel32.dll", name)->fn(c);
    st(c, slot, saved, 4);
    return r;
}

// ---- fiber-local storage: per-thread slots and their destructors (the ucrt's per-thread data) ----
// FLS_MAXIMUM_AVAILABLE 128 (winnt.h, Vista). Values live host side, by thread id (TEB+0x24, 4-aligned).
#define FLS_N 128
#define FLS_T 256
static uint32_t fls_cb[FLS_N], fls_used[FLS_N], fls_val[FLS_T][FLS_N];
static _Atomic uint32_t fls_tid[FLS_T];
static __thread uint32_t t_fls_tid;
static __thread uint32_t *t_fls_row;
static uint32_t *fls_row(Ctx *c, int make) {
    uint32_t t = tid(c);
    if (__builtin_expect(t_fls_row && t_fls_tid == t, 1)) return t_fls_row;
    uint32_t k = (t >> 2) % FLS_T;
    for (uint32_t n = 0; n < FLS_T; n++, k = (k + 1) % FLS_T) {
        uint32_t cur = atomic_load_explicit(&fls_tid[k], memory_order_acquire);
        if (cur == t) { t_fls_tid = t; t_fls_row = fls_val[k]; return fls_val[k]; }
        if (!cur) {
            if (!make) return NULL;
            uint32_t zero = 0;
            if (atomic_compare_exchange_strong_explicit(&fls_tid[k], &zero, t, memory_order_acq_rel, memory_order_acquire)) {
                memset(fls_val[k], 0, sizeof fls_val[k]);
                t_fls_tid = t; t_fls_row = fls_val[k];
                return fls_val[k];
            }
            if (zero == t) { t_fls_tid = t; t_fls_row = fls_val[k]; return fls_val[k]; }
        }
    }
    rn_halt(c, "FLS: more than %d threads", FLS_T);
    return NULL;
}
static uint32_t FlsAlloc_(Ctx *c) {
    for (uint32_t i = 1; i < FLS_N; i++)
        if (!fls_used[i]) {
            fls_used[i] = 1;
            fls_cb[i] = ARG(0);
            for (int k = 0; k < FLS_T; k++) fls_val[k][i] = 0;
            return i;
        }
    set_error(c, 8);                                           // FLS_OUT_OF_INDEXES, ERROR_NOT_ENOUGH_MEMORY
    return 0xffffffffu;
}
static int fls_ok(Ctx *c, uint32_t i) {
    if (i < FLS_N && fls_used[i]) return 1;
    set_error(c, 87);
    return 0;
}
static uint32_t FlsGetValue_(Ctx *c) {
    uint32_t i = ARG(0);
    if (!fls_ok(c, i)) return 0;
    uint32_t *row = fls_row(c, 0);
    set_error(c, 0);                                           // kernelbase FlsGetValue: SetLastError(ERROR_SUCCESS)
    return row ? row[i] : 0;
}
static uint32_t FlsSetValue_(Ctx *c) {
    uint32_t i = ARG(0);
    if (!fls_ok(c, i)) return 0;
    uint32_t *row = fls_row(c, 1);
    if (row) row[i] = ARG(1);
    return row != NULL;
}
// FlsFree runs the slot's destructor on every thread's non-NULL value, on the calling thread (RtlFlsFree).
static uint32_t FlsFree_(Ctx *c) {
    uint32_t i = ARG(0);
    if (!fls_ok(c, i)) return 0;
    for (int k = 0; k < FLS_T && !c->halt; k++)
        if (atomic_load_explicit(&fls_tid[k], memory_order_relaxed) && fls_val[k][i]) {
            uint32_t v = fls_val[k][i];
            fls_val[k][i] = 0;
            if (fls_cb[i]) call_guest(c, fls_cb[i], 1, &v);
        }
    fls_used[i] = 0;
    fls_cb[i] = 0;
    return 1;
}
// Thread end (host/threads.c thread_detach, before DLL_THREAD_DETACH as LdrShutdownThread does): each destructor once.
void nt6_thread_exit(Ctx *c) {
    uint32_t *row = fls_row(c, 0);
    if (!row) return;
    for (uint32_t i = 1; i < FLS_N && !c->halt; i++)
        if (fls_used[i] && row[i]) {
            uint32_t v = row[i];
            row[i] = 0;
            if (fls_cb[i]) call_guest(c, fls_cb[i], 1, &v);
        }
    for (int k = 0; k < FLS_T; k++) if (fls_val[k] == row) fls_tid[k] = 0;
}

// ---- one-time initialization: INIT_ONCE is one pointer; low 2 bits 0 new, 1 running, 2 done (value above) ----
static uint32_t InitOnceExecuteOnce_(Ctx *c) {
    uint32_t once = ARG(0), fn = ARG(1), param = ARG(2), ctxp = ARG(3);
    for (;;) {
        uint32_t s = ld(c, once, 4);
        if ((s & 3) == 2) { if (ctxp) st(c, ctxp, s & ~3u, 4); return 1; }
        if ((s & 3) == 0) break;
        host_wait(0);                                          // another thread runs the callback
    }
    st(c, once, 1, 4);
    uint32_t outv = guest_alloc(4), args[3] = {once, param, outv};
    uint32_t ok = call_guest(c, fn, 3, args), v = ld(c, outv, 4);
    guest_free(outv);
    st(c, once, ok ? (v & ~3u) | 2 : 0, 4);
    host_notify();
    if (ok && ctxp) st(c, ctxp, v & ~3u, 4);
    return ok != 0;                                            // failure: FALSE with the callback's last error
}

// ---- condition variables and slim reader/writer locks ----
// CONDITION_VARIABLE: a wake generation; a sleeper returns once it changes (wake-one wakes all: spurious wakeups are
// part of the contract, MSDN SleepConditionVariableCS). SRWLOCK: 1 = exclusive, 2 * n = n shared owners.
static uint32_t InitializeConditionVariable_(Ctx *c) { st(c, ARG(0), 0, 4); return 0; }
static uint32_t WakeAllConditionVariable_(Ctx *c) { st(c, ARG(0), ld(c, ARG(0), 4) + 4, 4); host_notify(); return 0; }
static int cv_wait(Ctx *c, uint32_t cv, uint32_t g, uint32_t ms) {
    uint64_t dl = deadline_of(ms);
    while (ld(c, cv, 4) == g && !c->halt) {
        if (dl && now_us() >= dl) return 0;
        host_wait(dl);
    }
    return 1;
}
static uint32_t SleepConditionVariableCS_(Ctx *c) {
    uint32_t cv = ARG(0), cs = ARG(1), g = ld(c, cv, 4);
    with_arg0(c, "LeaveCriticalSection", cs);
    int woke = cv_wait(c, cv, g, ARG(2));
    with_arg0(c, "EnterCriticalSection", cs);
    if (!woke) { set_error(c, 1460); return 0; }               // ERROR_TIMEOUT
    return 1;
}
static uint32_t InitializeSRWLock_(Ctx *c) { st(c, ARG(0), 0, 4); return 0; }
static void srw_lock(Ctx *c, uint32_t l, int shared) {
    while (shared ? (ld(c, l, 4) & 1) : ld(c, l, 4)) host_wait(0);
    st(c, l, shared ? ld(c, l, 4) + 2 : 1, 4);
}
static void srw_unlock(Ctx *c, uint32_t l, int shared) {
    uint32_t v = shared ? ld(c, l, 4) - 2 : 0;
    st(c, l, v, 4);
    if (!v) host_notify();
}
static uint32_t AcquireSRWLockExclusive_(Ctx *c) { srw_lock(c, ARG(0), 0); return 0; }
static uint32_t AcquireSRWLockShared_(Ctx *c) { srw_lock(c, ARG(0), 1); return 0; }
static uint32_t ReleaseSRWLockExclusive_(Ctx *c) { srw_unlock(c, ARG(0), 0); return 0; }
static uint32_t ReleaseSRWLockShared_(Ctx *c) { srw_unlock(c, ARG(0), 1); return 0; }
static uint32_t TryAcquireSRWLockExclusive_(Ctx *c) { if (ld(c, ARG(0), 4)) return 0; st(c, ARG(0), 1, 4); return 1; }
static uint32_t TryAcquireSRWLockShared_(Ctx *c) {
    if (ld(c, ARG(0), 4) & 1) return 0;
    st(c, ARG(0), ld(c, ARG(0), 4) + 2, 4);
    return 1;
}
// SleepConditionVariableSRW(cv, lock, ms, flags): CONDITION_VARIABLE_LOCKMODE_SHARED (1) holds the lock shared.
static uint32_t SleepConditionVariableSRW_(Ctx *c) {
    uint32_t cv = ARG(0), l = ARG(1), shared = ARG(3) & 1, g = ld(c, cv, 4);
    srw_unlock(c, l, (int)shared);
    int woke = cv_wait(c, cv, g, ARG(2));
    srw_lock(c, l, (int)shared);
    if (!woke) { set_error(c, 1460); return 0; }
    return 1;
}

// ---- Ex forms of XP objects ----
// CreateEventExW(attr, name, flags, access): CREATE_EVENT_MANUAL_RESET 1, CREATE_EVENT_INITIAL_SET 2 -> CreateEventW.
static uint32_t CreateEventExW_(Ctx *c) {
    uint32_t sp = c->r[ESP] + 4, a1 = ARG(1), a2 = ARG(2), a3 = ARG(3);
    st(c, sp + 4, a2 & 1, 4); st(c, sp + 8, (a2 >> 1) & 1, 4); st(c, sp + 12, a1, 4);
    uint32_t r = find_api("kernel32.dll", "CreateEventW")->fn(c);
    st(c, sp + 4, a1, 4); st(c, sp + 8, a2, 4); st(c, sp + 12, a3, 4);
    return r;
}
// CreateSemaphoreW(attr, init, max, name): an XP export too; the name narrowed for CreateSemaphoreA.
static uint32_t CreateSemaphoreW_(Ctx *c) {
    uint32_t w = ARG(3), slot = c->r[ESP] + 16, a = 0, n = 0;
    if (w) {
        while (ld(c, w + 2 * n, 2)) n++;
        a = guest_alloc(n + 1);
        for (uint32_t i = 0; i < n; i++) { uint16_t ch = (uint16_t)ld(c, w + 2 * i, 2); G(a)[i] = ch < 0x80 ? (char)ch : '?'; }
        st(c, slot, a, 4);
    }
    uint32_t r = find_api("kernel32.dll", "CreateSemaphoreA")->fn(c);
    if (w) { st(c, slot, w, 4); guest_free(a); }
    return r;
}
// CreateSemaphoreExW(attr, init, max, name, flags 0, access): CreateSemaphoreW on the first four.
static uint32_t CreateSemaphoreExW_(Ctx *c) { return CreateSemaphoreW_(c); }
// SetWaitableTimerEx(h, due, period, cb, arg, wake context, tolerable delay): SetWaitableTimer with fResume FALSE (a
// wake context only asks to wake a sleeping machine; this one never sleeps).
static uint32_t SetWaitableTimerEx_(Ctx *c) {
    uint32_t slot = c->r[ESP] + 4 + 20, saved = ld(c, slot, 4);
    st(c, slot, 0, 4);
    uint32_t r = find_api("kernel32.dll", "SetWaitableTimer")->fn(c);
    st(c, slot, saved, 4);
    return r;
}

// ---- small NT 6 calls ----
static uint32_t FlushProcessWriteBuffers_(Ctx *c) { (void)c; atomic_thread_fence(memory_order_seq_cst); return 0; }
static uint32_t GetCurrentProcessorNumber_(Ctx *c) { (void)c; return 0; }       // CPU 0 of GetSystemInfo's (any is valid)
// GetProductInfo(os major, minor, sp major, sp minor, *type): Windows 7 Ultimate, PRODUCT_ULTIMATE 1 (the Wine oracle's
// answer too). mafia2 0x1842ed0 appends the edition to the benchmark's OS name (0x1842eed table; row 3).
static uint32_t GetProductInfo_(Ctx *c) { st(c, ARG(4), 1, 4); return 1; }

// ---- locale-name forms: the LCID form of the same call ----
// LOCALE_NAME_USER_DEFAULT (NULL) = LOCALE_USER_DEFAULT 0x400; LOCALE_NAME_INVARIANT "" = 0x7f; "!x-sys-default-locale" =
// LOCALE_SYSTEM_DEFAULT 0x800; "en-US" = 0x409 (the host's one locale). The CRTs pass NULL (oracle o5, all 11 calls).
static int lcid_of(Ctx *c, uint32_t w, uint32_t *lcid) {
    char n[32];
    uint32_t k = 0;
    if (!w) { *lcid = 0x400; return 1; }
    for (uint16_t ch; (ch = (uint16_t)ld(c, w + 2 * k, 2)) && k < sizeof n - 1; k++) n[k] = ch < 0x80 ? (char)ch : '?';
    n[k] = 0;
    if (!n[0]) { *lcid = 0x7f; return 1; }
    if (!strcmp(n, "!x-sys-default-locale")) { *lcid = 0x800; return 1; }
    if (!strcasecmp(n, "en-US")) { *lcid = 0x409; return 1; }
    rn_halt(c, "locale name \"%s\" (only en-US is installed)", n);
    return 0;
}
static uint32_t by_lcid(Ctx *c, const char *w_form) {
    uint32_t lcid;
    if (!lcid_of(c, ARG(0), &lcid)) return 0;
    return with_arg0(c, w_form, lcid);
}
static uint32_t GetLocaleInfoEx_(Ctx *c) { return by_lcid(c, "GetLocaleInfoW"); }
static uint32_t LCMapStringEx_(Ctx *c) {
    if (ARG(6) || ARG(7) || ARG(8)) { set_error(c, 87); return 0; }   // version info, reserved, sort handle must be NULL/0
    return by_lcid(c, "LCMapStringW");
}
static uint32_t CompareStringEx_(Ctx *c) {
    if (ARG(6) || ARG(7) || ARG(8)) { set_error(c, 87); return 0; }
    return by_lcid(c, "CompareStringW");
}

#define V(name, n) {"kernel32.dll", #name, n, name##_}
const Api nt6_apis[] = {
    V(FlsAlloc, 1), V(FlsFree, 1), V(FlsGetValue, 1), V(FlsSetValue, 2), V(InitOnceExecuteOnce, 4),
    V(InitializeConditionVariable, 1), V(WakeAllConditionVariable, 1), {"kernel32.dll", "WakeConditionVariable", 1, WakeAllConditionVariable_},
    V(SleepConditionVariableCS, 3), V(SleepConditionVariableSRW, 4), V(InitializeSRWLock, 1),
    V(AcquireSRWLockExclusive, 1), V(AcquireSRWLockShared, 1), V(ReleaseSRWLockExclusive, 1), V(ReleaseSRWLockShared, 1),
    V(TryAcquireSRWLockExclusive, 1), V(TryAcquireSRWLockShared, 1),
    V(CreateEventExW, 4), V(CreateSemaphoreW, 4), V(CreateSemaphoreExW, 6), V(SetWaitableTimerEx, 7),
    V(FlushProcessWriteBuffers, 0),
    V(GetCurrentProcessorNumber, 0), V(GetLocaleInfoEx, 4), V(LCMapStringEx, 9), V(CompareStringEx, 9),
    V(GetProductInfo, 5),
};
const int nt6_api_count = sizeof nt6_apis / sizeof nt6_apis[0];
// Exports of Windows 7 SP1 (with KB2533623) kernel32 the oracle's GetProcAddress finds but nothing calls before the first
// Present. Windows 8+ names the oracle (Windows 10) also has are not here: GetCurrentPackageId, GetSystemTimePrecise-
// AsFileTime, AppPolicyGetProcessTerminationMethod (census/wine-vs-windows.md row 24); on 7 the CRTs take "no package"
// and GetSystemTimeAsFileTime.
static const char *const declared[] = {
    "CreateThreadpoolTimer", "SetThreadpoolTimer", "WaitForThreadpoolTimerCallbacks", "CloseThreadpoolTimer",
    "CreateThreadpoolWait", "SetThreadpoolWait", "CloseThreadpoolWait", "CreateThreadpoolWork", "SubmitThreadpoolWork",
    "CloseThreadpoolWork", "FreeLibraryWhenCallbackReturns", "CreateSymbolicLinkW", "GetFileInformationByHandleEx",
    "SetFileInformationByHandle", "AddDllDirectory", "RemoveDllDirectory", "SetDefaultDllDirectories", NULL};
// Exports XP has as well: visible on every profile.
static const char *const xp_too[] = {"CreateSemaphoreW", "CreateHardLinkW", NULL};

static int listed(const char *const *l, const char *name) {
    for (int k = 0; l[k]; k++) if (!strcmp(l[k], name)) return 1;
    return 0;
}
// GetProcAddress(kernel32-like module, name): 1 = a real export the host does not implement (call halts as missing).
int nt6_declared(const char *name) { return listed(xp_too, name) || (rn_winver >= 0x600 && listed(declared, name)); }
// 1 = this name is not an export of the profile's kernel32 (an NT 6 name on an XP profile).
int nt6_hidden(const char *name) {
    if (rn_winver >= 0x600 || listed(xp_too, name)) return 0;
    for (int k = 0; k < nt6_api_count; k++) if (!strcmp(nt6_apis[k].name, name)) return 1;
    return listed(declared, name);
}

// ---- snapshot (host/snap.c): FLS slots and every thread's values (the CRT's per-thread data pointer lives here) ----
#include "snap.h"
int nt6_snap_save(FILE *f) {
    SNAP_W(f, fls_cb); SNAP_W(f, fls_used); SNAP_W(f, fls_val); SNAP_W(f, fls_tid);
    return 1;
}
int nt6_snap_load(FILE *f, Ctx *c) {
    (void)c;
    return SNAP_R(f, fls_cb) && SNAP_R(f, fls_used) && SNAP_R(f, fls_val) && SNAP_R(f, fls_tid);
}
