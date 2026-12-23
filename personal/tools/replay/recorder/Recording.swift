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
    var tool = Recording.tool
    var kind: String
    var stream: [Int]
    var scale: Double
    var menuBar: Double
    var title: Double
    var patches: [Look.Patch]
    var backdrop = Look.backdrop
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
    /// In bytes. The self-test has smaller ones, and a made-up disk.
    struct Limits: Sendable {
        var most = 4 << 30                      // in one recording
        var free = 10 << 30                     // stays free on the disk
        var available: @Sendable (URL) throws -> Int = { folder in
            let values = try FileManager.default.attributesOfFileSystem(forPath: folder.path)
            return (values[.systemFreeSize] as? NSNumber)?.intValue ?? 0
        }
    }

    /// In every meta.json: this app made the recording.
    static let tool = "org.jeris.jerislink.replay-recorder"

    let folder: URL
    let queue = DispatchQueue(label: "frames", qos: .userInteractive)

    private struct Frame: Encodable { var t: Int, cb: Int, dirty: [[Double]], boxes: [[Int]], stored: Bool }
    private struct Box { var x: Int, y: Int, w: Int, h: Int, packed: Data }
    private final class Scene {
        let name: String
        let storeEvery: Int
        let before: Int                         // bytes written before this scene
        let pixels: FileHandle
        var size = 0                            // of the pixels file
        var count = 0                           // frames
        var frames = Data()                     // their lines, for the end of the scene

        init(_ name: String, storeEvery: Int, before: Int, pixels: FileHandle) {
            self.name = name
            self.storeEvery = storeEvery
            self.before = before
            self.pixels = pixels
        }
    }

    static let spare = 1 << 20                  // kept back for what comes after a scene's last frame
    private static let band = 64
    private static let spareForMeta = 1 << 16

    private let limits: Limits
    private let start: UInt64
    private let width: Int
    private let height: Int
    private let last: UnsafeMutableRawPointer   // the picture as of the last stored frame
    private var meta: Meta
    private var scene: Scene?
    private var made: [String] = []             // the files of this scene
    private var written = 0
    private var gone = false
    private let events = OSAllocatedUnfairLock<Data?>(initialState: nil)    // lines, for the end of the scene
    private let trouble = OSAllocatedUnfairLock<String?>(initialState: nil)

    /// Why the recording cannot go on, when it cannot.
    var problem: String? { trouble.withLock { $0 } }

    /// `folder` must not be there yet: a recording never goes into one that is.
    init(folder: URL, meta: Meta, limits: Limits = Limits(), start: UInt64 = now()) throws {
        self.folder = folder
        self.meta = meta
        self.limits = limits
        self.start = start
        width = meta.stream[0]
        height = meta.stream[1]
        last = .allocate(byteCount: width * height * 4, alignment: 64)
        try FileManager.default.createDirectory(at: folder.deletingLastPathComponent(), withIntermediateDirectories: true)
        try checkRoom()
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false)
        do {
            var url = folder
            var values = URLResourceValues()
            values.isExcludedFromBackup = true
            try url.setResourceValues(values)
            try writeMeta()                     // from the start, so that a recording that breaks off can be told
        } catch {
            rmdir(folder.path)                  // does nothing when something is in it
            throw error
        }
    }

    deinit { last.deallocate() }

    private func micros(_ time: UInt64) -> Int { Int((Int64(time) - Int64(start)) / 1000) }

    private func path(_ name: String) -> String { folder.appendingPathComponent(name).path }

    /// Comes before everything that is written. What the end of the scene will
    /// write counts too, so that there is room for it then.
    private func checkRoom(for bytes: Int = 0, spare: Int = Recording.spare) throws {
        let more = bytes + (scene?.frames.count ?? 0) + events.withLock { $0?.count ?? 0 } + spare
        if written + more > limits.most { throw Problem("錄影去到 \(limits.most >> 30) GB 上限。") }
        if try limits.available(folder.deletingLastPathComponent()) - more < limits.free {
            throw Problem("硬碟位唔夠，要留返 \(limits.free >> 30) GB。")
        }
    }

    /// A new file for this scene. One that is already there is not touched.
    private func create(_ name: String) throws -> FileHandle {
        let file = open(path(name), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0o600)
        guard file >= 0 else { throw Problem("開唔到新檔案 \(path(name))：\(String(cString: strerror(errno)))") }
        made.append(name)
        return FileHandle(fileDescriptor: file, closeOnDealloc: true)
    }

    private static func line(_ item: some Encodable) throws -> Data {
        var text = try JSONEncoder().encode(item)
        text.append(UInt8(ascii: "\n"))
        return text
    }

    // MARK: scenes

    /// storeEvery: keep the pixels of every nth frame only.
    func begin(_ name: String, storeEvery: Int = 1) throws {
        try queue.sync {
            try checkRoom()
            let pixels = try create("\(name).pixels")
            memset(last, 0, width * height * 4)
            scene = Scene(name, storeEvery: storeEvery, before: written, pixels: pixels)
            events.withLock { $0 = Data() }
        }
    }

    /// The last event says when the scene ended: how long nothing changed
    /// before. When there is no room for the scene's lines, the scene goes.
    func end(complete: Bool, at time: UInt64 = now()) throws {
        event(Event(e: "end"), at: time)
        try queue.sync {
            guard let scene else { return }
            do {
                try checkRoom(spare: Self.spareForMeta)
                let events = self.events.withLock { lines in defer { lines = nil }; return lines ?? Data() }
                for (kind, lines) in [("events", events), ("frames", scene.frames)] {
                    let file = try create("\(scene.name).\(kind).jsonl")
                    try file.write(contentsOf: lines)
                    try file.close()
                }
                try scene.pixels.close()
                written += events.count + scene.frames.count
            } catch {
                try? drop()
                throw error
            }
            self.scene = nil
            made = []
            meta.scenes.append(.init(name: scene.name, complete: complete && problem == nil, frames: scene.count))
            try writeMeta()
        }
    }

    func finish(complete: Bool) throws {
        try queue.sync {
            if meta.scenes.isEmpty { return leave() }
            try checkRoom(spare: Self.spareForMeta)
            meta.complete = complete && meta.scenes.allSatisfy(\.complete)
            try writeMeta()
        }
    }

    private func writeMeta() throws {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        try encoder.encode(meta).write(to: folder.appendingPathComponent("meta.json"), options: .atomic)
    }

    /// Removes the files this scene has made, and no others.
    private func drop() throws {
        guard let scene else { return }
        self.scene = nil
        events.withLock { $0 = nil }
        try? scene.pixels.close()
        written = scene.before
        defer { made = [] }
        for name in made where unlink(path(name)) != 0 { throw Problem("刪唔到 \(path(name))：\(String(cString: strerror(errno)))") }
    }

    /// Takes back the scene that is being recorded, and the recording when no
    /// other scene is in it.
    func discard() throws {
        try queue.sync {
            try drop()
            if meta.scenes.isEmpty { leave() }
        }
    }

    /// A recording without a scene goes. What somebody else put into its folder
    /// stays, and the folder with it.
    private func leave() {
        if gone { return }
        gone = true
        unlink(path("meta.json"))
        rmdir(folder.path)                      // does nothing when something is in it
    }

    // MARK: removing recordings

    /// The files a recording can have.
    private static let files: Set<String> = {
        let scenes = ["drag", "scroll", "filter"] + Typist.Document.allCases.map { "typing-\($0.rawValue)" }
        return Set(scenes.flatMap { ["\($0).pixels", "\($0).events.jsonl", "\($0).frames.jsonl"] } + ["meta.json"])
    }()

    /// Of the thing itself, not of what a link leads to.
    private static func isPlain(_ path: String, _ type: FileAttributeType) -> Bool {
        (try? FileManager.default.attributesOfItem(atPath: path))?[.type] as? FileAttributeType == type
    }

    /// The recordings in `folder` that this app made: their meta.json says so.
    static func ours(in folder: URL) throws -> [URL] {
        struct Mark: Decodable { var tool: String }
        return try FileManager.default.contentsOfDirectory(atPath: folder.path).sorted().compactMap { name in
            let path = "\(folder.path)/\(name)"
            guard isPlain(path, .typeDirectory), isPlain("\(path)/meta.json", .typeRegular),
                  let text = FileManager.default.contents(atPath: "\(path)/meta.json"),
                  let mark = try? JSONDecoder().decode(Mark.self, from: text), mark.tool == tool else { return nil }
            return URL(fileURLWithPath: path, isDirectory: true)
        }
    }

    /// Removes one of `ours`: the files a recording has, each by its name, and
    /// the folder when nothing else is in it. Anything else stays.
    static func remove(_ recording: URL) throws {
        let path = recording.path
        // meta.json goes last: until then it is still one of ours.
        for name in files.subtracting(["meta.json"]).sorted() + ["meta.json"] where isPlain("\(path)/\(name)", .typeRegular) {
            if unlink("\(path)/\(name)") != 0 { throw Problem("刪唔到 \(path)/\(name)：\(String(cString: strerror(errno)))") }
        }
        if rmdir(path) != 0, errno != ENOTEMPTY { throw Problem("刪唔到 \(path)：\(String(cString: strerror(errno)))") }
    }

    // MARK: what happened

    func event(_ event: Event, at time: UInt64 = now()) {
        var event = event
        event.t = micros(time)
        do {
            let line = try Self.line(event)
            events.withLock { $0?.append(line) }
        } catch {
            trouble.withLock { $0 = error.localizedDescription }
        }
    }

    /// Whether the last stored picture of this scene has this colour there.
    func shows(_ patch: Look.Patch) -> Bool {
        queue.sync {
            let x = Int(patch.x * meta.scale)
            let y = Int(patch.y * meta.scale)
            guard let scene, scene.count > 0, (0 ..< width).contains(x), (0 ..< height).contains(y) else { return false }
            let pixel = last.advanced(by: (y * width + x) * 4).assumingMemoryBound(to: UInt8.self)
            return (0 ..< 3).allSatisfy { abs(Int(pixel[2 - $0]) - patch.colour[$0]) <= 40 }
        }
    }

    /// Call on `queue`. A frame there is no room for is left out as a whole,
    /// and all that come after it.
    func frame(_ info: FrameInfo, callback: UInt64, pixels: UnsafeRawPointer, rowBytes: Int) {
        guard let scene, problem == nil else { return }
        if meta.content == nil { meta.content = info.content }
        let store = scene.count % scene.storeEvery == 0
        let changed = store ? changes(pixels, rowBytes) : []
        var size = scene.size
        let boxes = changed.map { box in
            defer { size += box.packed.count }
            return [box.x, box.y, box.w, box.h, size, box.packed.count]
        }
        do {
            let line = try Self.line(Frame(
                t: micros(info.shown), cb: micros(callback),
                dirty: info.dirty.map { [$0.minX, $0.minY, $0.width, $0.height] }, boxes: boxes, stored: store))
            try checkRoom(for: size - scene.size + line.count)
            for box in changed { try scene.pixels.write(contentsOf: box.packed) }
            written += size - scene.size
            scene.size = size
            scene.frames += line
            scene.count += 1
        } catch {
            trouble.withLock { $0 = error.localizedDescription }
        }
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
