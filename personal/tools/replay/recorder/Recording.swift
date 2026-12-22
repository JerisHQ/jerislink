import CoreGraphics
import Foundation
import os
import zlib

struct Problem: LocalizedError {
    let errorDescription: String?
    init(_ text: String) { errorDescription = text }
}

/// Nanoseconds on the clock the window server stamps its frames with.
func now() -> UInt64 { clock_gettime_nsec_np(CLOCK_UPTIME_RAW) }

/// Something that happened, in points from the top left of the screen.
struct Event: Encodable, Sendable {
    var t = 0
    var e: String
    var n: Int?
    var x: Double?, y: Double?, w: Double?, h: Double?, view: Double?
    var down: Bool?, window: Bool?
    var key: String?
    var before: [Double]?, after: [Double]?, field: [Double]?, box: [Double]?
}

struct Meta: Encodable {
    struct Scene: Encodable { var name: String, complete: Bool, frames: Int }
    var format = 1
    var kind: String
    var stream: [Int]
    var scale: Double
    var menuBar: Double
    var title: Double
    var patches: [Look.Patch]
    var mark = Look.mark
    var caret = Look.caret
    var caretWidth = Look.caretWidth
    var macos = ProcessInfo.processInfo.operatingSystemVersionString
    var display: String
    var content: [Double]?                      // FrameInfo.content of the first frame
    var scenes: [Scene] = []
    var complete = false
}

/// Writes one recording; the format is in ../README.md. Events come from any
/// thread. Frames, and the start and end of a scene, run on `queue`.
final class Recording: @unchecked Sendable {
    let folder: URL
    let queue = DispatchQueue(label: "frames", qos: .userInteractive)

    private struct Frame: Encodable { var t: Int, cb: Int, dirty: [[Double]], boxes: [[Int]], stored: Bool }
    private struct Box { var x: Int, y: Int, w: Int, h: Int, packed: Data }
    private struct Scene {
        var name: String
        var storeEvery: Int
        var pixels: FileHandle
        var offset = 0
        var frames: [Frame] = []
    }

    private static let band = 64
    private static let most = 4 << 30           // bytes in one recording
    private static let free = 10 << 30          // bytes that stay free on the disk

    private let start: UInt64
    private let width: Int
    private let height: Int
    private let last: UnsafeMutableRawPointer   // the picture as of the last stored frame
    private var meta: Meta
    private var scene: Scene?
    private var written = 0
    private let events = OSAllocatedUnfairLock<[Event]?>(initialState: nil)
    private let trouble = OSAllocatedUnfairLock<String?>(initialState: nil)

    /// Why the recording cannot go on, when it cannot.
    var problem: String? { trouble.withLock { $0 } }

    init(folder: URL, meta: Meta, start: UInt64 = now()) throws {
        self.folder = folder
        self.meta = meta
        self.start = start
        width = meta.stream[0]
        height = meta.stream[1]
        last = .allocate(byteCount: width * height * 4, alignment: 64)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        var url = folder
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try url.setResourceValues(values)
        try checkSpace()
    }

    deinit { last.deallocate() }

    private func micros(_ time: UInt64) -> Int { Int((Int64(time) - Int64(start)) / 1000) }

    private func checkSpace() throws {
        let values = try FileManager.default.attributesOfFileSystem(forPath: folder.path)
        guard let free = (values[.systemFreeSize] as? NSNumber)?.intValue, free > Self.free, written < Self.most else {
            throw Problem("硬碟位唔夠，或者錄影太大。")
        }
    }

    // MARK: scenes

    /// storeEvery: keep the pixels of every nth frame only.
    func begin(_ name: String, storeEvery: Int = 1) throws {
        try queue.sync {
            let url = folder.appendingPathComponent("\(name).pixels")
            guard FileManager.default.createFile(atPath: url.path, contents: nil) else { throw Problem("寫唔到檔案：\(url.path)") }
            memset(last, 0, width * height * 4)
            scene = Scene(name: name, storeEvery: storeEvery, pixels: try FileHandle(forWritingTo: url))
            events.withLock { $0 = [] }
        }
    }

    /// The last event says when the scene ended: how long nothing changed before.
    func end(complete: Bool, at time: UInt64 = now()) throws {
        event(Event(e: "end"), at: time)
        try queue.sync {
            guard let scene else { return }
            self.scene = nil
            try scene.pixels.close()
            let events = self.events.withLock { list in defer { list = nil }; return list ?? [] }
            try write(events, to: "\(scene.name).events.jsonl")
            try write(scene.frames, to: "\(scene.name).frames.jsonl")
            meta.scenes.append(.init(name: scene.name, complete: complete && problem == nil, frames: scene.frames.count))
            try writeMeta()
        }
    }

    func finish(complete: Bool) throws {
        try queue.sync {
            meta.complete = complete && meta.scenes.allSatisfy(\.complete)
            try writeMeta()
        }
    }

    private func write(_ list: [some Encodable], to name: String) throws {
        let encoder = JSONEncoder()
        var text = Data()
        for item in list {
            text += try encoder.encode(item)
            text.append(UInt8(ascii: "\n"))
        }
        try text.write(to: folder.appendingPathComponent(name))
    }

    private func writeMeta() throws {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        try encoder.encode(meta).write(to: folder.appendingPathComponent("meta.json"))
    }

    /// Takes back the scene that is being recorded, and the whole folder when
    /// no other scene is in it.
    func discard() throws {
        try queue.sync {
            if let scene {
                self.scene = nil
                events.withLock { $0 = nil }
                try scene.pixels.close()
                try FileManager.default.removeItem(at: folder.appendingPathComponent("\(scene.name).pixels"))
            }
            if meta.scenes.isEmpty { try FileManager.default.removeItem(at: folder) }
        }
    }

    // MARK: what happened

    func event(_ event: Event, at time: UInt64 = now()) {
        var event = event
        event.t = micros(time)
        events.withLock { [event] in $0?.append(event) }
    }

    /// Whether the last stored picture of this scene has this colour there.
    func shows(_ patch: Look.Patch) -> Bool {
        queue.sync {
            let x = Int(patch.x * meta.scale)
            let y = Int(patch.y * meta.scale)
            guard let scene, !scene.frames.isEmpty, (0 ..< width).contains(x), (0 ..< height).contains(y) else { return false }
            let pixel = last.advanced(by: (y * width + x) * 4).assumingMemoryBound(to: UInt8.self)
            return (0 ..< 3).allSatisfy { abs(Int(pixel[2 - $0]) - patch.colour[$0]) <= 40 }
        }
    }

    /// Call on `queue`.
    func frame(_ info: FrameInfo, callback: UInt64, pixels: UnsafeRawPointer, rowBytes: Int) {
        guard scene != nil, problem == nil else { return }
        if meta.content == nil { meta.content = info.content }
        let count = scene!.frames.count
        let store = count % scene!.storeEvery == 0
        var boxes: [[Int]] = []
        do {
            if store {
                for box in changes(pixels, rowBytes) {
                    try scene!.pixels.write(contentsOf: box.packed)
                    boxes.append([box.x, box.y, box.w, box.h, scene!.offset, box.packed.count])
                    scene!.offset += box.packed.count
                    written += box.packed.count
                }
            }
            if count % 200 == 0 { try checkSpace() }
        } catch {
            trouble.withLock { $0 = error.localizedDescription }
        }
        scene!.frames.append(Frame(
            t: micros(info.shown), cb: micros(callback),
            dirty: info.dirty.map { [$0.minX, $0.minY, $0.width, $0.height] }, boxes: boxes, stored: store))
    }

    /// What differs from the last stored picture: at most one box in each band
    /// of rows. Brings the last picture up to date.
    private func changes(_ pixels: UnsafeRawPointer, _ rowBytes: Int) -> [Box] {
        let bands = (height + Self.band - 1) / Self.band
        let found = OSAllocatedUnfairLock<[Int: Box]>(initialState: [:])
        nonisolated(unsafe) let pixels = pixels
        DispatchQueue.concurrentPerform(iterations: bands) { band in
            if let box = self.change(in: band, pixels, rowBytes) { found.withLock { $0[band] = box } }
        }
        return found.withLock { boxes in boxes.sorted { $0.key < $1.key }.map(\.value) }
    }

    private func change(in band: Int, _ pixels: UnsafeRawPointer, _ rowBytes: Int) -> Box? {
        let length = width * 4
        var top = -1, bottom = -1, left = width, right = -1
        for y in band * Self.band ..< min(height, (band + 1) * Self.band) {
            let new = pixels + y * rowBytes
            let old = UnsafeRawPointer(last + y * length)
            if memcmp(new, old, length) == 0 { continue }
            if top < 0 { top = y }
            bottom = y
            let a = new.assumingMemoryBound(to: UInt32.self)
            let b = old.assumingMemoryBound(to: UInt32.self)
            var x = 0
            while x < left, a[x] == b[x] { x += 1 }
            left = min(left, x)
            x = width - 1
            while x > right, a[x] == b[x] { x -= 1 }
            right = max(right, x)
        }
        guard top >= 0 else { return nil }
        let w = right - left + 1
        let h = bottom - top + 1
        let raw = UnsafeMutableRawPointer.allocate(byteCount: w * h * 4, alignment: 16)
        defer { raw.deallocate() }
        for y in 0 ..< h {
            let row = pixels + (top + y) * rowBytes + left * 4
            memcpy(raw + y * w * 4, row, w * 4)
            memcpy(last + (top + y) * length + left * 4, row, w * 4)
        }
        var size = compressBound(uLong(w * h * 4))
        var packed = Data(count: Int(size))
        let status = packed.withUnsafeMutableBytes {
            compress2($0.bindMemory(to: Bytef.self).baseAddress, &size, raw.assumingMemoryBound(to: Bytef.self), uLong(w * h * 4), 1)
        }
        precondition(status == Z_OK, "zlib \(status)")
        packed.count = Int(size)
        return Box(x: left, y: top, w: w, h: h, packed: packed)
    }
}
