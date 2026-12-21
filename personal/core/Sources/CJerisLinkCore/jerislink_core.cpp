// The plain C facade (include/jerislink_core.h) over the shared C++ core two
// directories up. SwiftPM builds it as the CJerisLinkCore target
// (Package.swift); CMake builds it into facade_test.c's test.
//
// No exception crosses into C: the core maths used here only throws
// std::bad_alloc (the password copies), which becomes a false return.

#include "jerislink_core.h"

#include <cstring>
#include <optional>
#include <string>

#include "../../conn_auth.hpp"

namespace {

namespace auth = jl::auth;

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

// The password as std::wstring, the form the core takes (UTF-16 on Windows,
// UTF-32 on Apple). Empty for an empty password or bad UTF-8.
std::wstring widePassword(const char* password, size_t len) {
    if (!password || len == 0 || !validUtf8(reinterpret_cast<const unsigned char*>(password), len)) return {};
    std::string utf8(password, len);
    std::wstring wide = jl::text::wideFromUtf8(utf8);
    auth::wipe(utf8);
    return wide;
}

bool validChannel(uint8_t c) { return c >= JL_CHANNEL_CONTROL && c <= JL_CHANNEL_PING; }

auth::Key keyFrom(const uint8_t* key) {
    auth::Key k;
    std::memcpy(k.data(), key, k.size());
    return k;
}

}  // namespace

extern "C" {

uint32_t jl_core_facade_version(void) { return JL_CORE_FACADE_VERSION; }

size_t jl_auth_password_nfc_utf8(const char* password, size_t password_len, uint8_t* out, size_t out_cap) {
    try {
        std::wstring wide = widePassword(password, password_len);
        std::string nfc = auth::normalizedUtf8(wide);
        auth::wipe(wide);
        const size_t n = nfc.size();
        if (n > 0 && out && out_cap >= n) std::memcpy(out, nfc.data(), n);
        auth::wipe(nfc);
        return n;
    } catch (...) {
        return 0;
    }
}

bool jl_auth_derive_key(const char* password, size_t password_len, const uint8_t salt[JL_AUTH_SALT_BYTES],
                        uint32_t iterations, uint8_t key_out[JL_AUTH_KEY_BYTES]) {
    if (!key_out) return false;
    std::memset(key_out, 0, JL_AUTH_KEY_BYTES);
    if (!salt || iterations < JL_AUTH_MIN_ITERATIONS || iterations > JL_AUTH_MAX_ITERATIONS) return false;
    try {
        std::wstring wide = widePassword(password, password_len);
        if (wide.empty()) return false;
        std::optional<auth::Key> k = auth::deriveKey(wide, salt, JL_AUTH_SALT_BYTES, iterations);
        auth::wipe(wide);
        if (!k) return false;
        std::memcpy(key_out, k->data(), JL_AUTH_KEY_BYTES);
        return true;  // *k wipes itself
    } catch (...) {
        return false;
    }
}

bool jl_auth_mac_client(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                        const uint8_t client_nonce[JL_AUTH_NONCE_BYTES], uint8_t channel,
                        const uint8_t host_id[JL_AUTH_HOST_ID_BYTES], const uint8_t* resume_session_id,
                        uint8_t mac_out[JL_AUTH_MAC_BYTES]) {
    if (!mac_out) return false;
    std::memset(mac_out, 0, JL_AUTH_MAC_BYTES);
    if (!key || !host_nonce || !client_nonce || !host_id || !validChannel(channel)) return false;
    const auth::Key k = keyFrom(key);
    const auto m = auth::macClient(k, host_nonce, client_nonce, auth::Channel(channel), host_id, resume_session_id);
    if (!m) return false;
    std::memcpy(mac_out, m->data(), JL_AUTH_MAC_BYTES);
    return true;
}

bool jl_auth_mac_host(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                      const uint8_t client_nonce[JL_AUTH_NONCE_BYTES], uint8_t channel,
                      uint8_t mac_out[JL_AUTH_MAC_BYTES]) {
    if (!mac_out) return false;
    std::memset(mac_out, 0, JL_AUTH_MAC_BYTES);
    if (!key || !host_nonce || !client_nonce || !validChannel(channel)) return false;
    const auth::Key k = keyFrom(key);
    const auto m = auth::macHost(k, host_nonce, client_nonce, auth::Channel(channel));
    if (!m) return false;
    std::memcpy(mac_out, m->data(), JL_AUTH_MAC_BYTES);
    return true;
}

bool jl_auth_session_key(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                         const uint8_t client_nonce[JL_AUTH_NONCE_BYTES],
                         const uint8_t session_id[JL_AUTH_SESSION_ID_BYTES],
                         uint8_t session_key_out[JL_UDP_SESSION_KEY_BYTES]) {
    if (!session_key_out) return false;
    std::memset(session_key_out, 0, JL_UDP_SESSION_KEY_BYTES);
    if (!key || !host_nonce || !client_nonce || !session_id) return false;
    const auth::Key k = keyFrom(key);
    auto ks = auth::sessionKey(k, host_nonce, client_nonce, session_id);
    if (!ks) return false;
    std::memcpy(session_key_out, ks->data(), JL_UDP_SESSION_KEY_BYTES);
    auth::wipe(ks->data(), ks->size());
    return true;
}

bool jl_udp_tag(const uint8_t session_key[JL_UDP_SESSION_KEY_BYTES], bool host_to_viewer, const uint8_t* packet,
                size_t packet_len, uint8_t tag_out[JL_UDP_TAG_BYTES]) {
    if (!tag_out) return false;
    std::memset(tag_out, 0, JL_UDP_TAG_BYTES);
    if (!session_key || (!packet && packet_len > 0)) return false;
    jl::udptag::SessionKey ks{};
    std::memcpy(ks.data(), session_key, ks.size());
    static const uint8_t kEmpty = 0;
    const auto t = auth::udpTag(ks, host_to_viewer, packet ? packet : &kEmpty, packet_len);
    auth::wipe(ks.data(), ks.size());
    if (!t) return false;
    std::memcpy(tag_out, t->data(), JL_UDP_TAG_BYTES);
    return true;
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
