/* The C facade (Sources/CJerisLinkCore) against the shared vectors.
 *
 * Plain C on purpose: building this file proves jerislink_core.h has no C++
 * in it, which is what lets Swift import it without C++ interop. The Swift
 * tests (Tests/CJerisLinkCoreTests) check the same vectors through the
 * Swift import on macOS; this one runs wherever the CMake core build runs.
 *
 * Usage: JerislinkCoreFacadeTest <path to auth_vectors.json>
 */
#include "jerislink_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

static void expect(int ok, const char* vector, const char* what) {
    if (ok) {
        ++g_pass;
        printf("PASS %s: %s\n", vector, what);
    } else {
        ++g_fail;
        printf("FAIL %s: %s\n", vector, what);
    }
}

/* The value of "name" in [obj, end): a JSON string (with \uXXXX in the BMP
 * turned into UTF-8) or a bare number. The vectors file is flat. */
static size_t json_field(const char* obj, const char* end, const char* name, char* out, size_t cap) {
    char key[64];
    snprintf(key, sizeof key, "\"%s\"", name);
    const size_t klen = strlen(key);
    const char* p = obj;
    for (; p + klen <= end; ++p) {
        if (memcmp(p, key, klen) == 0) break;
    }
    if (p + klen > end) return 0;
    p += klen;
    while (p < end && (*p == ' ' || *p == ':' || *p == '\n' || *p == '\r' || *p == '\t')) ++p;
    size_t n = 0;
    if (p < end && *p != '"') {
        while (p < end && *p != ',' && *p != '}' && *p != '\n' && n + 1 < cap) out[n++] = *p++;
        out[n] = '\0';
        return n;
    }
    for (++p; p < end && *p != '"' && n + 4 < cap; ++p) {
        if (*p != '\\') { out[n++] = *p; continue; }
        if (++p >= end) break;
        if (*p == 'u' && p + 4 < end) {
            char hex[5];
            memcpy(hex, p + 1, 4);
            hex[4] = '\0';
            const unsigned cp = (unsigned)strtoul(hex, NULL, 16);
            p += 4;
            if (cp < 0x80) {
                out[n++] = (char)cp;
            } else if (cp < 0x800) {
                out[n++] = (char)(0xC0 | (cp >> 6));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            } else {
                out[n++] = (char)(0xE0 | (cp >> 12));
                out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            }
        } else {
            out[n++] = *p;
        }
    }
    out[n] = '\0';
    return n;
}

/* Hex field to bytes; returns the byte count. */
static size_t hex_field(const char* obj, const char* end, const char* name, uint8_t* out, size_t cap) {
    char h[512];
    const size_t len = json_field(obj, end, name, h, sizeof h);
    size_t n = 0;
    for (size_t i = 0; i + 1 < len && n < cap; i += 2) {
        char two[3];
        two[0] = h[i];
        two[1] = h[i + 1];
        two[2] = '\0';
        out[n++] = (uint8_t)strtoul(two, NULL, 16);
    }
    return n;
}

static int same(const uint8_t* a, const uint8_t* b, size_t n) { return memcmp(a, b, n) == 0; }

static uint8_t channel_from(const char* s) {
    if (strcmp(s, "control") == 0) return JL_CHANNEL_CONTROL;
    if (strcmp(s, "clipboard") == 0) return JL_CHANNEL_CLIPBOARD;
    if (strcmp(s, "file") == 0) return JL_CHANNEL_FILE;
    if (strcmp(s, "ping") == 0) return JL_CHANNEL_PING;
    return 0;
}

static void vector_tests(const char* obj, const char* end) {
    char name[128], password[256], channel_name[32], iter_text[32];
    uint8_t nfc_want[256], salt[JL_AUTH_SALT_BYTES], key_want[JL_AUTH_KEY_BYTES];
    uint8_t host_nonce[JL_AUTH_NONCE_BYTES], client_nonce[JL_AUTH_NONCE_BYTES], host_id[JL_AUTH_HOST_ID_BYTES];
    uint8_t mac_c_want[JL_AUTH_MAC_BYTES], mac_h_want[JL_AUTH_MAC_BYTES], session_id[JL_AUTH_SESSION_ID_BYTES];
    uint8_t ks_want[JL_UDP_SESSION_KEY_BYTES], v2h[256], h2v[256];
    uint8_t v2h_want[JL_UDP_TAG_BYTES], h2v_want[JL_UDP_TAG_BYTES];

    json_field(obj, end, "name", name, sizeof name);
    const size_t pw_len = json_field(obj, end, "password", password, sizeof password);
    const size_t nfc_len = hex_field(obj, end, "password_nfc_utf8", nfc_want, sizeof nfc_want);
    json_field(obj, end, "channel", channel_name, sizeof channel_name);
    json_field(obj, end, "iterations", iter_text, sizeof iter_text);
    const uint32_t iterations = (uint32_t)strtoul(iter_text, NULL, 10);
    const int fields_ok = pw_len > 0 && nfc_len > 0 &&
                          hex_field(obj, end, "salt", salt, sizeof salt) == sizeof salt &&
                          hex_field(obj, end, "key", key_want, sizeof key_want) == sizeof key_want &&
                          hex_field(obj, end, "host_nonce", host_nonce, sizeof host_nonce) == sizeof host_nonce &&
                          hex_field(obj, end, "client_nonce", client_nonce, sizeof client_nonce) == sizeof client_nonce &&
                          hex_field(obj, end, "host_id", host_id, sizeof host_id) == sizeof host_id &&
                          hex_field(obj, end, "mac_c", mac_c_want, sizeof mac_c_want) == sizeof mac_c_want &&
                          hex_field(obj, end, "mac_h", mac_h_want, sizeof mac_h_want) == sizeof mac_h_want &&
                          hex_field(obj, end, "session_id", session_id, sizeof session_id) == sizeof session_id &&
                          hex_field(obj, end, "session_key", ks_want, sizeof ks_want) == sizeof ks_want &&
                          hex_field(obj, end, "udp_v2h_tag", v2h_want, sizeof v2h_want) == sizeof v2h_want &&
                          hex_field(obj, end, "udp_h2v_tag", h2v_want, sizeof h2v_want) == sizeof h2v_want &&
                          channel_from(channel_name) != 0;
    expect(fields_ok, name, "vector fields read");
    if (!fields_ok) return;
    const uint8_t channel = channel_from(channel_name);

    uint8_t nfc[256];
    const size_t need = jl_auth_password_nfc_utf8(password, pw_len, NULL, 0);
    const size_t got = jl_auth_password_nfc_utf8(password, pw_len, nfc, sizeof nfc);
    expect(need == nfc_len && got == nfc_len && same(nfc, nfc_want, nfc_len), name, "NFC UTF-8 of the password");

    uint8_t key[JL_AUTH_KEY_BYTES];
    expect(jl_auth_derive_key(password, pw_len, salt, iterations, key) && same(key, key_want, sizeof key), name,
           "PBKDF2 key");

    uint8_t mac[JL_AUTH_MAC_BYTES];
    expect(jl_auth_mac_client(key, host_nonce, client_nonce, channel, host_id, NULL, mac) &&
               same(mac, mac_c_want, sizeof mac),
           name, "mac_c");
    expect(jl_auth_mac_host(key, host_nonce, client_nonce, channel, mac) && same(mac, mac_h_want, sizeof mac), name,
           "mac_h");
    expect(jl_constant_time_equal(mac, mac_h_want, sizeof mac), name, "mac_h compares equal in constant time");

    /* A resume id is under mac_c: the MAC changes with it. */
    uint8_t resumed[JL_AUTH_MAC_BYTES];
    expect(jl_auth_mac_client(key, host_nonce, client_nonce, channel, host_id, session_id, resumed) &&
               !same(resumed, mac_c_want, sizeof resumed),
           name, "mac_c covers the resume session id");

    uint8_t ks[JL_UDP_SESSION_KEY_BYTES];
    expect(jl_auth_session_key(key, host_nonce, client_nonce, session_id, ks) && same(ks, ks_want, sizeof ks), name,
           "UDP session key");

    uint8_t tag[JL_UDP_TAG_BYTES];
    const size_t v2h_len = hex_field(obj, end, "udp_v2h_packet", v2h, sizeof v2h);
    const size_t h2v_len = hex_field(obj, end, "udp_h2v_packet", h2v, sizeof h2v);
    expect(jl_udp_tag(ks, false, v2h, v2h_len, tag) && same(tag, v2h_want, sizeof tag), name, "UDP tag viewer to host");
    expect(jl_udp_tag(ks, true, h2v, h2v_len, tag) && same(tag, h2v_want, sizeof tag), name, "UDP tag host to viewer");
    expect(jl_udp_tag(ks, true, v2h, v2h_len, tag) && !same(tag, v2h_want, sizeof tag), name,
           "the direction is under the UDP tag");

    /* An output in the same memory as an input, or overlapping one
     * (jerislink_core.h): the result is that of the input as passed. Each
     * case copies the input into buf and points the output into buf. */
    uint8_t buf[512];
    memcpy(buf, password, pw_len);
    expect(jl_auth_password_nfc_utf8((const char*)buf, pw_len, buf, sizeof buf) == nfc_len &&
               same(buf, nfc_want, nfc_len),
           name, "overlap: NFC written over the password");
    memcpy(buf, password, pw_len);
    expect(jl_auth_derive_key((const char*)buf, pw_len, salt, iterations, buf) && same(buf, key_want, sizeof key_want),
           name, "overlap: K written over the password");
    memcpy(buf, salt, sizeof salt);
    expect(jl_auth_derive_key(password, pw_len, buf, iterations, buf) && same(buf, key_want, sizeof key_want), name,
           "overlap: K written over the salt");

    memcpy(buf, key, sizeof key);
    expect(jl_auth_mac_client(buf, host_nonce, client_nonce, channel, host_id, NULL, buf) &&
               same(buf, mac_c_want, sizeof mac_c_want),
           name, "overlap: mac_c written over K");
    memcpy(buf, host_nonce, sizeof host_nonce);
    expect(jl_auth_mac_client(key, buf, client_nonce, channel, host_id, NULL, buf) &&
               same(buf, mac_c_want, sizeof mac_c_want),
           name, "overlap: mac_c written over the host nonce");
    memcpy(buf, client_nonce, sizeof client_nonce);
    expect(jl_auth_mac_client(key, host_nonce, buf, channel, host_id, NULL, buf) &&
               same(buf, mac_c_want, sizeof mac_c_want),
           name, "overlap: mac_c written over the client nonce");
    memcpy(buf, host_id, sizeof host_id);
    expect(jl_auth_mac_client(key, host_nonce, client_nonce, channel, buf, NULL, buf) &&
               same(buf, mac_c_want, sizeof mac_c_want),
           name, "overlap: mac_c written over the host id");
    memcpy(buf, session_id, sizeof session_id);
    expect(jl_auth_mac_client(key, host_nonce, client_nonce, channel, host_id, buf, buf) &&
               same(buf, resumed, sizeof resumed),
           name, "overlap: mac_c written over the resume session id");
    memcpy(buf, host_nonce, sizeof host_nonce);
    expect(jl_auth_mac_client(key, buf, client_nonce, channel, host_id, NULL, buf + 16) &&
               same(buf + 16, mac_c_want, sizeof mac_c_want),
           name, "overlap: mac_c written over the second half of the host nonce");

    memcpy(buf, key, sizeof key);
    expect(jl_auth_mac_host(buf, host_nonce, client_nonce, channel, buf) && same(buf, mac_h_want, sizeof mac_h_want),
           name, "overlap: mac_h written over K");
    memcpy(buf, host_nonce, sizeof host_nonce);
    expect(jl_auth_mac_host(key, buf, client_nonce, channel, buf) && same(buf, mac_h_want, sizeof mac_h_want), name,
           "overlap: mac_h written over the host nonce");
    memcpy(buf, client_nonce, sizeof client_nonce);
    expect(jl_auth_mac_host(key, host_nonce, buf, channel, buf) && same(buf, mac_h_want, sizeof mac_h_want), name,
           "overlap: mac_h written over the client nonce");

    memcpy(buf, key, sizeof key);
    expect(jl_auth_session_key(buf, host_nonce, client_nonce, session_id, buf) && same(buf, ks_want, sizeof ks_want),
           name, "overlap: K_s written over K (in place)");
    memcpy(buf, host_nonce, sizeof host_nonce);
    expect(jl_auth_session_key(key, buf, client_nonce, session_id, buf) && same(buf, ks_want, sizeof ks_want), name,
           "overlap: K_s written over the host nonce");
    memcpy(buf, client_nonce, sizeof client_nonce);
    expect(jl_auth_session_key(key, host_nonce, buf, session_id, buf) && same(buf, ks_want, sizeof ks_want), name,
           "overlap: K_s written over the client nonce");
    memcpy(buf, session_id, sizeof session_id);
    expect(jl_auth_session_key(key, host_nonce, client_nonce, buf, buf) && same(buf, ks_want, sizeof ks_want), name,
           "overlap: K_s written over the session id");
    memcpy(buf + 8, key, sizeof key);
    expect(jl_auth_session_key(buf + 8, host_nonce, client_nonce, session_id, buf) && same(buf, ks_want, sizeof ks_want),
           name, "overlap: K_s written over the first 24 bytes of K");

    memcpy(buf, ks, sizeof ks);
    expect(jl_udp_tag(buf, false, v2h, v2h_len, buf) && same(buf, v2h_want, sizeof v2h_want), name,
           "overlap: UDP tag written over K_s");
    memcpy(buf, v2h, v2h_len);
    expect(jl_udp_tag(ks, false, buf, v2h_len, buf) && same(buf, v2h_want, sizeof v2h_want), name,
           "overlap: UDP tag written over the start of the packet");
    memcpy(buf, v2h, v2h_len);
    expect(jl_udp_tag(ks, false, buf, v2h_len, buf + v2h_len / 2) && same(buf + v2h_len / 2, v2h_want, sizeof v2h_want),
           name, "overlap: UDP tag written over the middle of the packet");

    jl_secure_zero(buf, sizeof buf);
    jl_secure_zero(key, sizeof key);
    jl_secure_zero(ks, sizeof ks);
}

static int all_zero(const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return 0;
    return 1;
}

/* What the facade refuses, and that a refused bool function leaves its
 * output zeroed. */
static void refusal_tests(void) {
    const char* t = "refusals";
    uint8_t salt[JL_AUTH_SALT_BYTES] = {0};
    uint8_t key[JL_AUTH_KEY_BYTES];
    uint8_t nonce[JL_AUTH_NONCE_BYTES] = {1};
    uint8_t host_id[JL_AUTH_HOST_ID_BYTES] = {2};
    uint8_t mac[JL_AUTH_MAC_BYTES];

    expect(jl_core_facade_version() == JL_CORE_FACADE_VERSION, t, "facade version matches the header");

    memset(key, 0xAA, sizeof key);
    expect(!jl_auth_derive_key("pw", 2, salt, JL_AUTH_MIN_ITERATIONS - 1, key) && all_zero(key, sizeof key), t,
           "iterations below the minimum");
    memset(key, 0xAA, sizeof key);
    expect(!jl_auth_derive_key("pw", 2, salt, JL_AUTH_MAX_ITERATIONS + 1, key) && all_zero(key, sizeof key), t,
           "iterations above the maximum");
    memset(key, 0xAA, sizeof key);
    expect(!jl_auth_derive_key("", 0, salt, JL_AUTH_MIN_ITERATIONS, key) && all_zero(key, sizeof key), t,
           "empty password");
    memset(key, 0xAA, sizeof key);
    expect(!jl_auth_derive_key("a\xC3", 2, salt, JL_AUTH_MIN_ITERATIONS, key) && all_zero(key, sizeof key), t,
           "a cut UTF-8 sequence");
    memset(key, 0xAA, sizeof key);
    expect(!jl_auth_derive_key("\xC0\xAF", 2, salt, JL_AUTH_MIN_ITERATIONS, key) && all_zero(key, sizeof key), t,
           "an overlong UTF-8 form");
    memset(key, 0xAA, sizeof key);
    expect(!jl_auth_derive_key("\xED\xA0\x80", 3, salt, JL_AUTH_MIN_ITERATIONS, key) && all_zero(key, sizeof key), t,
           "a UTF-8 surrogate");
    expect(jl_auth_password_nfc_utf8("a\xC3", 2, NULL, 0) == 0, t, "bad UTF-8 has no NFC form");

    memset(key, 0x11, sizeof key);
    memset(mac, 0xAA, sizeof mac);
    expect(!jl_auth_mac_client(key, nonce, nonce, 0, host_id, NULL, mac) && all_zero(mac, sizeof mac), t,
           "mac_c: channel 0");
    memset(mac, 0xAA, sizeof mac);
    expect(!jl_auth_mac_host(key, nonce, nonce, JL_CHANNEL_PING + 1, mac) && all_zero(mac, sizeof mac), t,
           "mac_h: channel past ping");
    memset(mac, 0xAA, sizeof mac);
    expect(!jl_auth_mac_client(NULL, nonce, nonce, JL_CHANNEL_CONTROL, host_id, NULL, mac) && all_zero(mac, sizeof mac),
           t, "mac_c: no key");
    /* A refusal still zeroes the output when it is an input's memory too. */
    memset(key, 0x11, sizeof key);
    expect(!jl_auth_session_key(key, nonce, nonce, NULL, key) && all_zero(key, sizeof key), t,
           "K_s over K: no session id, the shared bytes are zeroed");
    expect(!jl_constant_time_equal(nonce, host_id, 4), t, "different bytes do not compare equal");

    uint8_t wiped[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    jl_secure_zero(wiped, sizeof wiped);
    expect(all_zero(wiped, sizeof wiped), t, "secure zero");
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <auth_vectors.json>\n", argv[0]);
        return 2;
    }
    FILE* f = fopen(argv[1], "rb");
    expect(f != NULL, "file", "vectors file opens");
    if (!f) return 1;
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* all = (char*)malloc((size_t)size + 1);
    const size_t read = all ? fread(all, 1, (size_t)size, f) : 0;
    fclose(f);
    if (!all || read != (size_t)size) {
        expect(0, "file", "vectors file reads");
        free(all);
        return 1;
    }
    all[size] = '\0';

    const char* p = strstr(all, "\"vectors\"");
    expect(p != NULL, "file", "vectors array present");
    int count = 0;
    while (p) {
        const char* a = strchr(p, '{');
        if (!a) break;
        const char* b = strchr(a, '}');
        if (!b) break;
        vector_tests(a, b + 1);
        ++count;
        p = b + 1;
    }
    expect(count >= 3, "file", "at least three vectors");
    free(all);

    refusal_tests();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
