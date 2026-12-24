import CJerisLinkCore
import Foundation
import XCTest

// The C facade as the Mac viewer will call it, through the Swift import,
// against the shared vectors (personal/protocol/auth_vectors.json) that the
// Windows viewer, the Windows host and the Mac host are checked against too.
final class AuthVectorsTests: XCTestCase {
    private static let vectorsURL = URL(fileURLWithPath: #filePath)
        .deletingLastPathComponent()  // CJerisLinkCoreTests
        .deletingLastPathComponent()  // Tests
        .deletingLastPathComponent()  // core
        .deletingLastPathComponent()  // personal
        .appendingPathComponent("protocol")
        .appendingPathComponent("auth_vectors.json")

    private static let channels: [String: UInt8] = [
        "control": UInt8(JL_CHANNEL_CONTROL),
        "clipboard": UInt8(JL_CHANNEL_CLIPBOARD),
        "file": UInt8(JL_CHANNEL_FILE),
        "ping": UInt8(JL_CHANNEL_PING),
    ]

    private func loadVectors() throws -> (channels: [String: Int], vectors: [[String: Any]]) {
        let data = try Data(contentsOf: Self.vectorsURL)
        let root = try XCTUnwrap(try JSONSerialization.jsonObject(with: data) as? [String: Any])
        let channels = try XCTUnwrap(root["channels"] as? [String: Int])
        let vectors = try XCTUnwrap(root["vectors"] as? [[String: Any]])
        return (channels, vectors)
    }

    private func bytes(_ v: [String: Any], _ field: String) throws -> [UInt8] {
        let hex = Array(try XCTUnwrap(v[field] as? String, "missing \(field)").utf8)
        XCTAssertEqual(hex.count % 2, 0, field)
        var out: [UInt8] = []
        out.reserveCapacity(hex.count / 2)
        var i = 0
        while i + 1 < hex.count {
            let pair = String(decoding: hex[i..<i + 2], as: UTF8.self)
            out.append(try XCTUnwrap(UInt8(pair, radix: 16), "bad hex in \(field)"))
            i += 2
        }
        return out
    }

    func testFacadeVersion() {
        XCTAssertEqual(jl_core_facade_version(), JL_CORE_FACADE_VERSION)
    }

    func testChannelNumbersMatchTheVectorsFile() throws {
        let (channels, _) = try loadVectors()
        XCTAssertEqual(channels.count, Self.channels.count)
        for (name, value) in channels {
            XCTAssertEqual(Self.channels[name].map(Int.init), value, name)
        }
    }

    func testSharedVectors() throws {
        let (_, vectors) = try loadVectors()
        XCTAssertGreaterThanOrEqual(vectors.count, 3)
        for v in vectors {
            let name = try XCTUnwrap(v["name"] as? String)
            let password = try XCTUnwrap(v["password"] as? String)
            let passwordLength = password.utf8.count
            let iterations = try XCTUnwrap(v["iterations"] as? UInt32)
            let channel = try XCTUnwrap(Self.channels[try XCTUnwrap(v["channel"] as? String)])
            let salt = try bytes(v, "salt")
            let hostNonce = try bytes(v, "host_nonce")
            let clientNonce = try bytes(v, "client_nonce")
            let hostId = try bytes(v, "host_id")
            let sessionId = try bytes(v, "session_id")

            // NFC UTF-8: the "nfc clipboard" vector's password is typed
            // decomposed ("e" + U+0301); the facade must compose it.
            let need = password.withCString { jl_auth_password_nfc_utf8($0, passwordLength, nil, 0) }
            var nfc = [UInt8](repeating: 0, count: need)
            let got = password.withCString { jl_auth_password_nfc_utf8($0, passwordLength, &nfc, need) }
            XCTAssertEqual(got, need, name)
            XCTAssertEqual(nfc, try bytes(v, "password_nfc_utf8"), "\(name): NFC UTF-8")

            var key = [UInt8](repeating: 0, count: Int(JL_AUTH_KEY_BYTES))
            let derived = password.withCString { jl_auth_derive_key($0, passwordLength, salt, iterations, &key) }
            XCTAssertTrue(derived, name)
            XCTAssertEqual(key, try bytes(v, "key"), "\(name): PBKDF2 key")

            var mac = [UInt8](repeating: 0, count: Int(JL_AUTH_MAC_BYTES))
            let macCOk = jl_auth_mac_client(key, hostNonce, clientNonce, channel, hostId, nil, &mac)
            XCTAssertTrue(macCOk, name)
            XCTAssertEqual(mac, try bytes(v, "mac_c"), "\(name): mac_c")

            var resumed = [UInt8](repeating: 0, count: Int(JL_AUTH_MAC_BYTES))
            let resumedOk = jl_auth_mac_client(key, hostNonce, clientNonce, channel, hostId, sessionId, &resumed)
            XCTAssertTrue(resumedOk, name)
            XCTAssertNotEqual(resumed, mac, "\(name): the resume session id is under mac_c")

            let macHOk = jl_auth_mac_host(key, hostNonce, clientNonce, channel, &mac)
            XCTAssertTrue(macHOk, name)
            let macH = try bytes(v, "mac_h")
            XCTAssertEqual(mac, macH, "\(name): mac_h")
            XCTAssertTrue(jl_constant_time_equal(mac, macH, macH.count), name)

            var sessionKey = [UInt8](repeating: 0, count: Int(JL_UDP_SESSION_KEY_BYTES))
            let sessionKeyOk = jl_auth_session_key(key, hostNonce, clientNonce, sessionId, &sessionKey)
            XCTAssertTrue(sessionKeyOk, name)
            XCTAssertEqual(sessionKey, try bytes(v, "session_key"), "\(name): UDP session key")

            var tag = [UInt8](repeating: 0, count: Int(JL_UDP_TAG_BYTES))
            let v2h = try bytes(v, "udp_v2h_packet")
            let v2hOk = jl_udp_tag(sessionKey, false, v2h, v2h.count, &tag)
            XCTAssertTrue(v2hOk, name)
            XCTAssertEqual(tag, try bytes(v, "udp_v2h_tag"), "\(name): UDP tag viewer to host")
            let h2v = try bytes(v, "udp_h2v_packet")
            let h2vOk = jl_udp_tag(sessionKey, true, h2v, h2v.count, &tag)
            XCTAssertTrue(h2vOk, name)
            XCTAssertEqual(tag, try bytes(v, "udp_h2v_tag"), "\(name): UDP tag host to viewer")

            jl_secure_zero(&key, Int(JL_AUTH_KEY_BYTES))
            jl_secure_zero(&sessionKey, Int(JL_UDP_SESSION_KEY_BYTES))
            XCTAssertEqual(key, [UInt8](repeating: 0, count: Int(JL_AUTH_KEY_BYTES)), "\(name): key wiped")
        }
    }

    // An output may be an input's memory (jerislink_core.h): K_s computed
    // over K in place, through the Swift import, is the vector's K_s.
    func testSessionKeyInPlaceOverTheKey() throws {
        let (_, vectors) = try loadVectors()
        let v = try XCTUnwrap(vectors.first)
        let hostNonce = try bytes(v, "host_nonce")
        let clientNonce = try bytes(v, "client_nonce")
        let sessionId = try bytes(v, "session_id")
        var buffer = try bytes(v, "key")
        XCTAssertEqual(buffer.count, Int(JL_UDP_SESSION_KEY_BYTES))
        let ok = buffer.withUnsafeMutableBufferPointer { p -> Bool in
            let base = p.baseAddress!
            return jl_auth_session_key(UnsafePointer(base), hostNonce, clientNonce, sessionId, base)
        }
        XCTAssertTrue(ok)
        XCTAssertEqual(buffer, try bytes(v, "session_key"), "K_s written over K")
        jl_secure_zero(&buffer, Int(JL_UDP_SESSION_KEY_BYTES))
    }

    func testRefusalsLeaveTheOutputZeroed() {
        let salt = [UInt8](repeating: 0, count: Int(JL_AUTH_SALT_BYTES))
        let zeroKey = [UInt8](repeating: 0, count: Int(JL_AUTH_KEY_BYTES))
        var key = [UInt8](repeating: 0xAA, count: Int(JL_AUTH_KEY_BYTES))
        let lowOk = jl_auth_derive_key("pw", 2, salt, JL_AUTH_MIN_ITERATIONS - 1, &key)
        XCTAssertFalse(lowOk)
        XCTAssertEqual(key, zeroKey, "iterations below the minimum")

        key = [UInt8](repeating: 0xAA, count: Int(JL_AUTH_KEY_BYTES))
        let emptyOk = jl_auth_derive_key("", 0, salt, JL_AUTH_MIN_ITERATIONS, &key)
        XCTAssertFalse(emptyOk)
        XCTAssertEqual(key, zeroKey, "empty password")

        let nonce = [UInt8](repeating: 1, count: Int(JL_AUTH_NONCE_BYTES))
        let hostId = [UInt8](repeating: 2, count: Int(JL_AUTH_HOST_ID_BYTES))
        var mac = [UInt8](repeating: 0xAA, count: Int(JL_AUTH_MAC_BYTES))
        let channelZeroOk = jl_auth_mac_client(zeroKey, nonce, nonce, 0, hostId, nil, &mac)
        XCTAssertFalse(channelZeroOk)
        XCTAssertEqual(mac, [UInt8](repeating: 0, count: Int(JL_AUTH_MAC_BYTES)), "channel 0")
    }
}
