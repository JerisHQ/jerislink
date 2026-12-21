// The C facade's password copies are wiped on every path out, std::bad_alloc
// included (jerislink_core.cpp's crypto::OnExit guards, text::nfcUtf8).
//
// This binary replaces the global operator new and delete. While a facade
// call is tracked, new fails its Nth call with std::bad_alloc, and delete
// looks for the password (its UTF-8 bytes, and its wchar_t form) in every
// block before freeing it. For N = 1, 2, ... the call is repeated with the
// Nth allocation failing, until a call makes fewer than N allocations: each
// allocation the call makes has then failed once, and the last run is the
// normal path. No block freed on any of those paths may hold the password.
//
// The platform's own copies (CFString on the Mac, NormalizeString on
// Windows) are not made with operator new and are not seen here.

#include "jerislink_core.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {

// Long enough that no std::string or std::wstring keeps it inline (SSO):
// every copy is a heap block that delete sees.
const char kPassword[] = "correct-horse-battery-staple-0123456789";
constexpr size_t kPasswordLen = sizeof(kPassword) - 1;

constexpr size_t kHeader = alignof(std::max_align_t);

std::atomic<bool> g_track{false};
std::atomic<long> g_calls{0};
std::atomic<long> g_failAt{0};  // 0: no failure
std::atomic<long> g_leaks{0};
std::atomic<long> g_lastLeakSize{0};

unsigned char g_wideNeedle[kPasswordLen * sizeof(wchar_t)];

bool tracking() { return g_track.load(); }

bool holds(const unsigned char* p, size_t n, const unsigned char* needle, size_t len) {
    if (n < len) return false;
    for (size_t i = 0; i + len <= n; ++i)
        if (std::memcmp(p + i, needle, len) == 0) return true;
    return false;
}

void* allocate(size_t n) {
    if (tracking()) {
        const long call = ++g_calls;
        if (call == g_failAt.load()) throw std::bad_alloc();
    }
    void* raw = std::malloc(n + kHeader);
    if (!raw) throw std::bad_alloc();
    std::memcpy(raw, &n, sizeof n);
    return static_cast<unsigned char*>(raw) + kHeader;
}

void release(void* p) noexcept {
    if (!p) return;
    unsigned char* raw = static_cast<unsigned char*>(p) - kHeader;
    size_t n = 0;
    std::memcpy(&n, raw, sizeof n);
    if (tracking()) {
        const unsigned char* block = static_cast<const unsigned char*>(p);
        if (holds(block, n, reinterpret_cast<const unsigned char*>(kPassword), kPasswordLen) ||
            holds(block, n, g_wideNeedle, sizeof g_wideNeedle)) {
            ++g_leaks;
            g_lastLeakSize = long(n);
        }
    }
    std::free(raw);
}

int g_pass = 0;
int g_fail = 0;

void expect(bool ok, const char* what) {
    std::printf("%s wipe: %s\n", ok ? "PASS" : "FAIL", what);
    ++(ok ? g_pass : g_fail);
}

bool allZero(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return false;
    return true;
}

// Runs `call` with allocation N failing for N = 1, 2, ... (see the top).
// `failed(N)` checks the result of a run whose allocation N failed, `normal()`
// that of the last run. Returns how many allocations the normal path makes.
template <class Call, class Failed, class Normal>
long everyAllocationFails(const char* name, Call call, Failed failed, Normal normal) {
    const long leaksBefore = g_leaks.load();
    long n = 1;
    for (;; ++n) {
        g_calls = 0;
        g_failAt = n;
        g_track = true;
        call();
        g_track = false;
        g_failAt = 0;
        const long made = g_calls.load();
        if (made < n) {
            char what[160];
            std::snprintf(what, sizeof what, "%s: the normal path still works (%ld allocations)", name, made);
            expect(normal(), what);
            break;
        }
        char what[160];
        std::snprintf(what, sizeof what, "%s: allocation %ld fails -> refused cleanly", name, n);
        expect(failed(), what);
    }
    char what[160];
    const long leaks = g_leaks.load() - leaksBefore;
    if (leaks == 0)
        std::snprintf(what, sizeof what, "%s: no freed block held the password", name);
    else
        std::snprintf(what, sizeof what, "%s: %ld freed blocks held the password (last one %ld bytes)", name, leaks,
                      g_lastLeakSize.load());
    expect(leaks == 0, what);
    return n - 1;
}

}  // namespace

void* operator new(std::size_t n) { return allocate(n); }
void* operator new[](std::size_t n) { return allocate(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try { return allocate(n); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try { return allocate(n); } catch (...) { return nullptr; }
}
void operator delete(void* p) noexcept { release(p); }
void operator delete[](void* p) noexcept { release(p); }
void operator delete(void* p, std::size_t) noexcept { release(p); }
void operator delete[](void* p, std::size_t) noexcept { release(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { release(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { release(p); }

int main() {
    for (size_t i = 0; i < kPasswordLen; ++i) {
        const wchar_t c = wchar_t(kPassword[i]);
        std::memcpy(g_wideNeedle + i * sizeof(wchar_t), &c, sizeof(wchar_t));
    }
    const uint8_t salt[JL_AUTH_SALT_BYTES] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    uint8_t key[JL_AUTH_KEY_BYTES];
    bool keyOk = false;
    const long deriveAllocations = everyAllocationFails(
        "derive key",
        [&] {
            std::memset(key, 0xAA, sizeof key);
            keyOk = jl_auth_derive_key(kPassword, kPasswordLen, salt, JL_AUTH_MIN_ITERATIONS, key);
        },
        [&] { return !keyOk && allZero(key, sizeof key); },
        [&] { return keyOk && !allZero(key, sizeof key); });
    // The UTF-8 copy, the wchar_t copy and the NFC copy: if fewer are seen,
    // this binary's operator new is not the one the facade's strings use.
    expect(deriveAllocations >= 3, "derive key: the password copies go through this operator new");

    uint8_t nfc[64];
    size_t nfcLen = 0;
    const long nfcAllocations = everyAllocationFails(
        "NFC UTF-8",
        [&] {
            std::memset(nfc, 0xAA, sizeof nfc);
            nfcLen = jl_auth_password_nfc_utf8(kPassword, kPasswordLen, nfc, sizeof nfc);
        },
        [&] { return nfcLen == 0 && nfc[0] == 0xAA; },
        [&] { return nfcLen == kPasswordLen && std::memcmp(nfc, kPassword, kPasswordLen) == 0; });
    expect(nfcAllocations >= 3, "NFC UTF-8: the password copies go through this operator new");

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
