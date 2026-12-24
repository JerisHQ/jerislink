#pragma once
// SHA-256 primitives shared by the Windows viewer, the Windows host and the
// Mac viewer (M0): HMAC-SHA256, PBKDF2-HMAC-SHA256, incremental SHA-256,
// random bytes and a wipe the compiler cannot drop.
//
// Windows: CNG (BCrypt), exactly the calls conn_auth.hpp and udp_tag.hpp
// made before. Apple: CommonCrypto (libSystem, no extra framework).
// personal/protocol/auth_vectors.json pins the results on both;
// conn_auth_test prints what it computed so CI can compare the two.

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CommonCrypto/CommonRandom.h>
#else
#error "crypto_compat.hpp: no SHA-256 backend for this platform (Windows CNG or Apple CommonCrypto)"
#endif

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif

#if defined(_WIN32) && !defined(NT_SUCCESS)
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif

namespace jl::crypto {

constexpr size_t kSha256Bytes = 32;
using Part = std::pair<const uint8_t*, size_t>;

inline void secureZero(void* p, size_t n) {
    if (!p || !n) return;
#ifdef _WIN32
    SecureZeroMemory(p, n);
#else
    // Volatile stores plus a compiler barrier: not removed as a dead store.
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) v[i] = 0;
    __asm__ __volatile__("" : : "r"(p) : "memory");
#endif
}

// Runs `f` when the scope it is declared in ends: on a normal return and when
// an exception (std::bad_alloc from a later copy) unwinds past it. Used to
// wipe a copy of a secret on every path out: declare it right after the copy,
// before anything that can throw.
template <class F>
class OnExit {
public:
    explicit OnExit(F f) noexcept : f_(std::move(f)) {}
    ~OnExit() { f_(); }
    OnExit(const OnExit&) = delete;
    OnExit& operator=(const OnExit&) = delete;

private:
    F f_;
};

// PBKDF2-HMAC-SHA256 over `password` (already NFC UTF-8). False: the
// platform call failed; `out` must not be used.
inline bool pbkdf2Sha256(const uint8_t* password, size_t passwordLen, const uint8_t* salt, size_t saltLen, uint32_t iterations,
                         uint8_t* out, size_t outLen) {
    if (!password || !passwordLen || iterations == 0) return false;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) return false;
    NTSTATUS st = BCryptDeriveKeyPBKDF2(alg, const_cast<PUCHAR>(password), ULONG(passwordLen), const_cast<PUCHAR>(salt),
                                        ULONG(saltLen), iterations, out, ULONG(outLen), 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    return NT_SUCCESS(st);
#else
    return CCKeyDerivationPBKDF(kCCPBKDF2, reinterpret_cast<const char*>(password), passwordLen, salt, saltLen, kCCPRFHmacAlgSHA256,
                                unsigned(iterations), out, outLen) == kCCSuccess;
#endif
}

// One HMAC-SHA256 over the concatenated parts. False: the platform call
// failed and `out` is all zero.
inline bool hmacSha256(const uint8_t* key, size_t keyLen, std::initializer_list<Part> parts, uint8_t out[kSha256Bytes]) {
    for (size_t i = 0; i < kSha256Bytes; ++i) out[i] = 0;
    bool ok = false;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    if (NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        if (NT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, const_cast<PUCHAR>(key), ULONG(keyLen), 0))) {
            ok = true;
            for (const auto& part : parts) {
                if (part.second && !NT_SUCCESS(BCryptHashData(h, const_cast<PUCHAR>(part.first), ULONG(part.second), 0))) ok = false;
            }
            if (!ok || !NT_SUCCESS(BCryptFinishHash(h, out, ULONG(kSha256Bytes), 0))) ok = false;
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
#else
    CCHmacContext ctx;
    CCHmacInit(&ctx, kCCHmacAlgSHA256, key, keyLen);
    for (const auto& part : parts) {
        if (part.second) CCHmacUpdate(&ctx, part.first, part.second);
    }
    CCHmacFinal(&ctx, out);
    secureZero(&ctx, sizeof(ctx));
    ok = true;
#endif
    if (!ok) secureZero(out, kSha256Bytes);
    return ok;
}

inline bool randomBytes(uint8_t* p, size_t n) {
#ifdef _WIN32
    // The CNG call and its status, as before the shared core: zero bytes too.
    return NT_SUCCESS(BCryptGenRandom(nullptr, p, ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
#else
    if (!n) return true;
    return CCRandomGenerateBytes(p, n) == kCCSuccess;
#endif
}

// HMAC-SHA256 under one key for many messages (the UDP tags: one per
// datagram). Windows: a CNG reusable hash, no allocation per message, one
// mutex; after a failed call the hash is reset (or made again from a copy
// of the key) so the next message never includes the failed one's input.
// Apple: CCHmacInit per message on a stack context (two SHA-256 blocks for
// the key pads), so calls never share state.
class KeyedHmac {
public:
    KeyedHmac(const uint8_t* key, size_t keyLen) {
#ifdef _WIN32
        if (keyLen <= sizeof(key_)) {
            for (size_t i = 0; i < keyLen; ++i) key_[i] = key[i];
            keyLen_ = keyLen;
            keyKept_ = true;
        }
        if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr,
                                                    BCRYPT_ALG_HANDLE_HMAC_FLAG | BCRYPT_HASH_REUSABLE_FLAG))) {
            alg_ = nullptr;
            return;
        }
        if (!NT_SUCCESS(BCryptCreateHash(alg_, &h_, nullptr, 0, const_cast<PUCHAR>(key), ULONG(keyLen), BCRYPT_HASH_REUSABLE_FLAG))) {
            h_ = nullptr;
        }
#else
        if (keyLen > sizeof(key_)) return;
        for (size_t i = 0; i < keyLen; ++i) key_[i] = key[i];
        keyLen_ = keyLen;
        ok_ = true;
#endif
    }
    ~KeyedHmac() {
#ifdef _WIN32
        if (h_) BCryptDestroyHash(h_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
#endif
        secureZero(key_, sizeof(key_));
    }
    KeyedHmac(const KeyedHmac&) = delete;
    KeyedHmac& operator=(const KeyedHmac&) = delete;

    bool ok() const {
#ifdef _WIN32
        std::lock_guard<std::mutex> g(m_);
        return h_ != nullptr;
#else
        return ok_;
#endif
    }

    // HMAC of the concatenated parts. False (and `out` zero) on failure.
    bool mac(std::initializer_list<Part> parts, uint8_t out[kSha256Bytes]) const {
        for (size_t i = 0; i < kSha256Bytes; ++i) out[i] = 0;
#ifdef _WIN32
        std::lock_guard<std::mutex> g(m_);
        if (!h_) return false;
        bool fed = true;
        for (const auto& part : parts) {
            if (part.second && !NT_SUCCESS(BCryptHashData(h_, const_cast<PUCHAR>(part.first), ULONG(part.second), 0))) {
                fed = false;
                break;
            }
        }
        if (fed && NT_SUCCESS(BCryptFinishHash(h_, out, ULONG(kSha256Bytes), 0))) return true;
        secureZero(out, kSha256Bytes);
        resetLocked(/*finishFailed=*/fed);
        return false;
#else
        if (!ok_) return false;
        return hmacSha256(key_, keyLen_, parts, out);
#endif
    }

private:
#ifdef _WIN32
    // After a failed mac, under m_: the next message must start from the key
    // alone. A reusable hash starts again after BCryptFinishHash; when that
    // fails (here or in mac), the hash is made again from the kept key. If
    // that fails too, or the key was too long to keep, ok() turns false and
    // every later mac fails.
    void resetLocked(bool finishFailed) const {
        if (!finishFailed) {
            uint8_t scratch[kSha256Bytes];
            const bool reset = NT_SUCCESS(BCryptFinishHash(h_, scratch, ULONG(kSha256Bytes), 0));
            secureZero(scratch, sizeof(scratch));
            if (reset) return;
        }
        BCryptDestroyHash(h_);
        h_ = nullptr;
        if (!keyKept_) return;
        if (!NT_SUCCESS(BCryptCreateHash(alg_, &h_, nullptr, 0, const_cast<PUCHAR>(key_), ULONG(keyLen_), BCRYPT_HASH_REUSABLE_FLAG)))
            h_ = nullptr;
    }

    BCRYPT_ALG_HANDLE alg_ = nullptr;
    mutable BCRYPT_HASH_HANDLE h_ = nullptr;
    mutable std::mutex m_;
    uint8_t key_[64]{};
    size_t keyLen_ = 0;
    bool keyKept_ = false;
#else
    uint8_t key_[64]{};
    size_t keyLen_ = 0;
    bool ok_ = false;
#endif
};

// Incremental SHA-256 (a file upload is hashed chunk by chunk as it is
// sent). One message per object: update any number of times, then finish
// once. Windows: CNG, the calls the file session made before. Apple:
// CommonCrypto CC_SHA256_*.
class Sha256 {
public:
    Sha256() {
#ifdef _WIN32
        ok_ = NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
              NT_SUCCESS(BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0));
#else
        ok_ = CC_SHA256_Init(&ctx_) == 1;
#endif
    }
    ~Sha256() {
#ifdef _WIN32
        if (hash_) BCryptDestroyHash(hash_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
#else
        secureZero(&ctx_, sizeof(ctx_));
#endif
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    bool ok() const { return ok_; }

    bool update(const uint8_t* d, size_t n) {
        if (!ok_) return false;
        while (n) {
            const size_t step = n > 0x40000000u ? 0x40000000u : n;  // fits ULONG / CC_LONG
#ifdef _WIN32
            if (!NT_SUCCESS(BCryptHashData(hash_, const_cast<PUCHAR>(d), ULONG(step), 0))) return false;
#else
            if (CC_SHA256_Update(&ctx_, d, CC_LONG(step)) != 1) return false;
#endif
            d += step;
            n -= step;
        }
        return true;
    }

    // The 32-byte digest. After this the object is spent (ok() false).
    bool finish(std::vector<uint8_t>& out) {
        out.assign(kSha256Bytes, 0);
        if (!ok_) return false;
        ok_ = false;
#ifdef _WIN32
        return NT_SUCCESS(BCryptFinishHash(hash_, out.data(), ULONG(kSha256Bytes), 0));
#else
        return CC_SHA256_Final(out.data(), &ctx_) == 1;
#endif
    }

private:
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
#else
    CC_SHA256_CTX ctx_{};
#endif
    bool ok_ = false;
};

}  // namespace jl::crypto
