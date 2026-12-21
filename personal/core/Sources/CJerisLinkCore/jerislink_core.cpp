// The plain C facade (include/jerislink_core.h) over the shared C++ core two
// directories up. SwiftPM builds it as the CJerisLinkCore target
// (Package.swift); CMake builds it into facade_test.c's test.
//
// No exception crosses into C: the core maths used here only throws
// std::bad_alloc (the password copies), which becomes a false return. The
// password copies made here (UTF-8, wide, NFC) are wiped by a scope guard
// (crypto::OnExit), so the wipe runs on a normal return and when
// std::bad_alloc unwinds past it alike (facade_wipe_test.cpp). What the
// facade cannot wipe is listed in jerislink_core.h.
//
// Every function reads all of its inputs before it writes its output, and
// writes it once, last (finish below). An output may then share memory with
// an input, the same buffer or an overlapping one, and still gets the result
// of the inputs as they were passed (facade_test.c, overlap tests).

#include "jerislink_core.h"

#include <cstring>
#include <optional>
#include <string>

#include "../../conn_auth.hpp"

namespace {

namespace auth = jl::auth;
using jl::crypto::OnExit;

static_assert(JL_AUTH_KEY_BYTES == auth::kKeyBytes);
static_assert(JL_AUTH_MAC_BYTES == auth::kMacBytes);
static_assert(JL_AUTH_NONCE_BYTES == auth::kNonceBytes);
static_assert(JL_AUTH_SALT_BYTES == auth::kSaltBytes);
static_assert(JL_AUTH_HOST_ID_BYTES == auth::kHostIdBytes);
static_assert(JL_AUTH_SESSION_ID_BYTES == auth::kSessionIdBytes);
static_assert(JL_UDP_SESSION_KEY_BYTES == std::tuple_size_v<jl::udptag::SessionKey>);
static_assert(JL_UDP_TAG_BYTES == jl::udptag::kTagBytes);
static_assert(JL_AUTH_MIN_ITERATIONS == auth::kMinIterations);
static_assert(JL_AUTH_MAX_ITERATIONS == auth::kMaxIterations);
static_assert(JL_CHANNEL_CONTROL == uint8_t(auth::Channel::Control));
static_assert(JL_CHANNEL_CLIPBOARD == uint8_t(auth::Channel::Clipboard));
static_assert(JL_CHANNEL_FILE == uint8_t(auth::Channel::File));
static_assert(JL_CHANNEL_PING == uint8_t(auth::Channel::Ping));

// Strict UTF-8: no overlong forms, no surrogates, nothing past U+10FFFF.
// text::wideFromUtf8 turns bad bytes into U+FFFD, which must not reach
// PBKDF2 as if the user had typed it.
bool validUtf8(const unsigned char* s, size_t n) {
    size_t i = 0;
    while (i < n) {
        const unsigned char b = s[i];
        if (b < 0x80) { ++i; continue; }
        size_t len;
        uint32_t v;
        if ((b >> 5) == 0x6) { len = 2; v = b & 0x1F; }
        else if ((b >> 4) == 0xE) { len = 3; v = b & 0x0F; }
        else if ((b >> 3) == 0x1E) { len = 4; v = b & 0x07; }
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((s[i + k] >> 6) != 0x2) return false;
            v = (v << 6) | (s[i + k] & 0x3F);
        }
        const uint32_t minimum = len == 2 ? 0x80 : len == 3 ? 0x800 : 0x10000;
        if (v < minimum || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return false;
        i += len;
    }
    return true;
}

// Copies the password as typed into `utf8`, which the caller has declared
// with its wipe guard. False (nothing copied) for an empty password or bad
// UTF-8.
bool copyPassword(const char* password, size_t len, std::string& utf8) {
    if (!password || len == 0 || !validUtf8(reinterpret_cast<const unsigned char*>(password), len)) return false;
    utf8.assign(password, len);
    return true;
}

bool validChannel(uint8_t c) { return c >= JL_CHANNEL_CONTROL && c <= JL_CHANNEL_PING; }

auth::Key keyFrom(const uint8_t* key) {
    auth::Key k;
    std::memcpy(k.data(), key, k.size());
    return k;
}

// The one write to a function's output, after every input has been read:
// the n bytes of `result`, or zeroes for a failure (result null). Returns
// whether there was a result.
bool finish(uint8_t* out, const uint8_t* result, size_t n) {
    if (result) std::memcpy(out, result, n);
    else std::memset(out, 0, n);
    return result != nullptr;
}

}  // namespace

extern "C" {

uint32_t jl_core_facade_version(void) { return JL_CORE_FACADE_VERSION; }

size_t jl_auth_password_nfc_utf8(const char* password, size_t password_len, uint8_t* out, size_t out_cap) {
    try {
        std::string utf8;
        const OnExit wipeUtf8([&] { auth::wipe(utf8); });
        if (!copyPassword(password, password_len, utf8)) return 0;
        std::wstring wide = jl::text::wideFromUtf8(utf8);
        const OnExit wipeWide([&] { auth::wipe(wide); });
        std::string nfc = auth::normalizedUtf8(wide);
        const OnExit wipeNfc([&] { auth::wipe(nfc); });
        const size_t n = nfc.size();
        if (n > 0 && out && out_cap >= n) std::memcpy(out, nfc.data(), n);
        return n;
    } catch (...) {
        return 0;
    }
}

bool jl_auth_derive_key(const char* password, size_t password_len, const uint8_t salt[JL_AUTH_SALT_BYTES],
                        uint32_t iterations, uint8_t key_out[JL_AUTH_KEY_BYTES]) {
    if (!key_out) return false;
    if (!salt || iterations < JL_AUTH_MIN_ITERATIONS || iterations > JL_AUTH_MAX_ITERATIONS)
        return finish(key_out, nullptr, JL_AUTH_KEY_BYTES);
    try {
        std::string utf8;
        const OnExit wipeUtf8([&] { auth::wipe(utf8); });
        if (!copyPassword(password, password_len, utf8)) return finish(key_out, nullptr, JL_AUTH_KEY_BYTES);
        std::wstring wide = jl::text::wideFromUtf8(utf8);
        const OnExit wipeWide([&] { auth::wipe(wide); });
        const std::optional<auth::Key> k = auth::deriveKey(wide, salt, JL_AUTH_SALT_BYTES, iterations);  // *k wipes itself
        return finish(key_out, k ? k->data() : nullptr, JL_AUTH_KEY_BYTES);
    } catch (...) {
        return finish(key_out, nullptr, JL_AUTH_KEY_BYTES);
    }
}

bool jl_auth_mac_client(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                        const uint8_t client_nonce[JL_AUTH_NONCE_BYTES], uint8_t channel,
                        const uint8_t host_id[JL_AUTH_HOST_ID_BYTES], const uint8_t* resume_session_id,
                        uint8_t mac_out[JL_AUTH_MAC_BYTES]) {
    if (!mac_out) return false;
    if (!key || !host_nonce || !client_nonce || !host_id || !validChannel(channel))
        return finish(mac_out, nullptr, JL_AUTH_MAC_BYTES);
    const auth::Key k = keyFrom(key);
    const auto m = auth::macClient(k, host_nonce, client_nonce, auth::Channel(channel), host_id, resume_session_id);
    return finish(mac_out, m ? m->data() : nullptr, JL_AUTH_MAC_BYTES);
}

bool jl_auth_mac_host(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                      const uint8_t client_nonce[JL_AUTH_NONCE_BYTES], uint8_t channel,
                      uint8_t mac_out[JL_AUTH_MAC_BYTES]) {
    if (!mac_out) return false;
    if (!key || !host_nonce || !client_nonce || !validChannel(channel)) return finish(mac_out, nullptr, JL_AUTH_MAC_BYTES);
    const auth::Key k = keyFrom(key);
    const auto m = auth::macHost(k, host_nonce, client_nonce, auth::Channel(channel));
    return finish(mac_out, m ? m->data() : nullptr, JL_AUTH_MAC_BYTES);
}

bool jl_auth_session_key(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                         const uint8_t client_nonce[JL_AUTH_NONCE_BYTES],
                         const uint8_t session_id[JL_AUTH_SESSION_ID_BYTES],
                         uint8_t session_key_out[JL_UDP_SESSION_KEY_BYTES]) {
    if (!session_key_out) return false;
    if (!key || !host_nonce || !client_nonce || !session_id) return finish(session_key_out, nullptr, JL_UDP_SESSION_KEY_BYTES);
    const auth::Key k = keyFrom(key);
    std::optional<jl::udptag::SessionKey> ks = auth::sessionKey(k, host_nonce, client_nonce, session_id);
    const OnExit wipeKs([&] { if (ks) auth::wipe(ks->data(), ks->size()); });
    return finish(session_key_out, ks ? ks->data() : nullptr, JL_UDP_SESSION_KEY_BYTES);
}

bool jl_udp_tag(const uint8_t session_key[JL_UDP_SESSION_KEY_BYTES], bool host_to_viewer, const uint8_t* packet,
                size_t packet_len, uint8_t tag_out[JL_UDP_TAG_BYTES]) {
    if (!tag_out) return false;
    if (!session_key || (!packet && packet_len > 0)) return finish(tag_out, nullptr, JL_UDP_TAG_BYTES);
    jl::udptag::SessionKey ks{};
    const OnExit wipeKs([&] { auth::wipe(ks.data(), ks.size()); });
    std::memcpy(ks.data(), session_key, ks.size());
    static const uint8_t kEmpty = 0;
    const auto t = auth::udpTag(ks, host_to_viewer, packet ? packet : &kEmpty, packet_len);
    return finish(tag_out, t ? t->data() : nullptr, JL_UDP_TAG_BYTES);
}

bool jl_constant_time_equal(const uint8_t* a, const uint8_t* b, size_t n) {
    if (n == 0) return true;
    if (!a || !b) return false;
    return auth::constantTimeEqual(a, b, n);
}

void jl_secure_zero(void* p, size_t n) {
    if (p && n > 0) jl::crypto::secureZero(p, n);
}

}  // extern "C"
