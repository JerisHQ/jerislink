/* JerisLink shared core: the plain C facade.
 *
 * The Mac viewer imports this header from Swift as the CJerisLinkCore module
 * (../../../Package.swift). Plain C on purpose: Swift would need C++ interop
 * to use the C++ core directly, and every Swift module that depends on one
 * with interop on has to turn it on too, the Mac host included. Behind this
 * header the C++ core is used as it is.
 *
 * Rules of the facade:
 * - no C++ types, no exceptions across it;
 * - byte buffers have the fixed sizes of the JL_* constants below;
 * - a function with an output that returns bool returns false when it fails
 *   and leaves its output zeroed. jl_auth_password_nfc_utf8 instead returns
 *   0 when it fails and leaves its output as it was (see there);
 * - an output buffer may be the same memory as an input buffer, or overlap
 *   one: every input is read in full before the output is written, so the
 *   result is that of the inputs as passed (K_s computed over K in place,
 *   say). A bool function's failure then zeroes the shared bytes along with
 *   the output; a failed jl_auth_password_nfc_utf8 leaves them as they were;
 * - secrets (the password, K, the session key) are only read from the
 *   caller's buffers. The buffers the facade manages itself are wiped on
 *   every way out, also when a copy cannot be allocated: the password's
 *   UTF-8, wide and NFC copies and the copies of K and of the session key;
 *   a failed bool function's output is zeroed (above). Not covered: copies
 *   made inside the system libraries (on Apple, CoreFoundation's copies of
 *   the password while it is normalised are released, not wiped) and
 *   temporaries the compiler leaves on the stack or in registers.
 *
 * It starts with the connection password maths (conn_auth.hpp, udp_tag.hpp),
 * checked against the shared vectors (personal/protocol/auth_vectors.json)
 * by the Swift tests (Tests/CJerisLinkCoreTests) and facade_test.c under
 * CMake. More of the core (control channel, video receive, input) comes
 * through here as the Mac viewer needs it.
 */
#ifndef JERISLINK_CORE_H
#define JERISLINK_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped when a function is added or changed. */
#define JL_CORE_FACADE_VERSION 1u

#define JL_AUTH_KEY_BYTES 32
#define JL_AUTH_MAC_BYTES 32
#define JL_AUTH_NONCE_BYTES 32
#define JL_AUTH_SALT_BYTES 16
#define JL_AUTH_HOST_ID_BYTES 16
#define JL_AUTH_SESSION_ID_BYTES 8
#define JL_UDP_SESSION_KEY_BYTES 32
#define JL_UDP_TAG_BYTES 8

/* The PBKDF2 iteration counts a host may ask for (AUTH_CHALLENGE iter). */
#define JL_AUTH_MIN_ITERATIONS 100000u
#define JL_AUTH_MAX_ITERATIONS 10000000u

/* The channel byte under mac_c and mac_h. */
#define JL_CHANNEL_CONTROL 1
#define JL_CHANNEL_CLIPBOARD 2
#define JL_CHANNEL_FILE 3
#define JL_CHANNEL_PING 4

/* JL_CORE_FACADE_VERSION of the core this was built from. */
uint32_t jl_core_facade_version(void);

/* The bytes PBKDF2 takes: the password in NFC, as UTF-8.
 * `password`, `password_len`: the password as typed, UTF-8.
 * Returns the length of the result, or 0 when there is none: an empty
 * password, bad UTF-8, or a failure such as a copy that cannot be allocated.
 * The result is written only when `out_cap` is at least that length: call
 * with out = NULL, out_cap = 0 first to learn it. On 0, and when `out_cap`
 * is too small, nothing is written: `out` keeps what it held (it is not
 * zeroed). */
size_t jl_auth_password_nfc_utf8(const char* password, size_t password_len, uint8_t* out, size_t out_cap);

/* K = PBKDF2-HMAC-SHA256(NFC UTF-8 of the password, salt, iterations), 32 bytes.
 * False for an empty password, bad UTF-8, iterations outside
 * [JL_AUTH_MIN_ITERATIONS, JL_AUTH_MAX_ITERATIONS] or a crypto failure. */
bool jl_auth_derive_key(const char* password, size_t password_len, const uint8_t salt[JL_AUTH_SALT_BYTES],
                        uint32_t iterations, uint8_t key_out[JL_AUTH_KEY_BYTES]);

/* mac_c = HMAC-SHA256(K, "jl-c" | host_nonce | client_nonce | channel | host_id [| resume_session_id]).
 * `resume_session_id`: NULL for a first login, else the 8-byte session id a
 * reconnect resumes (it is under mac_c too). False for a channel outside
 * JL_CHANNEL_CONTROL..JL_CHANNEL_PING or a crypto failure. */
bool jl_auth_mac_client(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                        const uint8_t client_nonce[JL_AUTH_NONCE_BYTES], uint8_t channel,
                        const uint8_t host_id[JL_AUTH_HOST_ID_BYTES], const uint8_t* resume_session_id,
                        uint8_t mac_out[JL_AUTH_MAC_BYTES]);

/* mac_h = HMAC-SHA256(K, "jl-h" | host_nonce | client_nonce | channel). The
 * viewer compares it with the host's in constant time (jl_constant_time_equal). */
bool jl_auth_mac_host(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                      const uint8_t client_nonce[JL_AUTH_NONCE_BYTES], uint8_t channel,
                      uint8_t mac_out[JL_AUTH_MAC_BYTES]);

/* K_s = HMAC-SHA256(K, "jl-udp" | host_nonce | client_nonce | session_id), the
 * key of the UDP tags, from the control channel's AUTH. */
bool jl_auth_session_key(const uint8_t key[JL_AUTH_KEY_BYTES], const uint8_t host_nonce[JL_AUTH_NONCE_BYTES],
                         const uint8_t client_nonce[JL_AUTH_NONCE_BYTES],
                         const uint8_t session_id[JL_AUTH_SESSION_ID_BYTES],
                         uint8_t session_key_out[JL_UDP_SESSION_KEY_BYTES]);

/* The first 8 bytes of HMAC-SHA256(K_s, "h2v" or "v2h" | packet), for a
 * packet without its tag. */
bool jl_udp_tag(const uint8_t session_key[JL_UDP_SESSION_KEY_BYTES], bool host_to_viewer, const uint8_t* packet,
                size_t packet_len, uint8_t tag_out[JL_UDP_TAG_BYTES]);

/* True when the n bytes at a and b are equal; time does not depend on where
 * they differ. */
bool jl_constant_time_equal(const uint8_t* a, const uint8_t* b, size_t n);

/* Zeroes n bytes in a way the compiler does not remove. */
void jl_secure_zero(void* p, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* JERISLINK_CORE_H */
