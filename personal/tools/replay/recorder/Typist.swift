import AppKit

/// Types one of the documents of typing.json into its own text view. There is
/// no keyboard in it: the text is changed the way an editor or a terminal would.
@MainActor final class Typist {
    enum Document: String, CaseIterable { case english, code, terminal }

    struct Key {
        var name: String                        // as in the recording
        var character: Character
        var hidden: Bool                        // nothing appears, as for a password
        var gap: Double                         // seconds since the key before
        var reply = ""                          // what the program adds by itself
    }

    private struct Step: Decodable { var type: String?, print: String?, complete: String?, hidden: Bool? }

    private static let inset = 20.0             // plain margin around the text
    private static let names: [Character: String] = ["\n": "Return", "\t": "Tab", "\u{8}": "Backspace", "↓": "Down"]
    private static let pairs: [String: String] = ["(": ")", "[": "]", "{": "}", "\"": "\""]
    private static let rules: [(NSRegularExpression, NSColor)] = [
        (#"\b(struct|func|let|var|for|in|where|if|return)\b"#, [155, 35, 147]),
        (#"\b[0-9]+\b"#, [28, 0, 207]),
        (#""[^"]*"?"#, [196, 26, 22]),
        (#"//.*"#, [93, 108, 121]),
    ].map { (try! NSRegularExpression(pattern: $0), Look.colour($1)) }

    let document: Document
    let view: NSScrollView
    private(set) var keys: [Key] = []
    /// Where text can be, from the top left of the view.
    let field: [Double]

    private let storage = NSTextStorage()       // the text; always ends with a line break of its own
    private let layout = NSLayoutManager()
    private let container: NSTextContainer
    private let text: NSTextView
    private let caret = NSBox()
    private let attributes: [NSAttributedString.Key: Any]
    private var at = 0                          // the caret, in characters

    init(_ document: Document, size: NSSize) throws {
        self.document = document
        let dark = document == .terminal
        attributes = [
            .font: document == .english ? NSFont.systemFont(ofSize: 16) : NSFont(name: "Menlo", size: 13)!,
            .foregroundColor: Look.colour(dark ? [220, 220, 220] : [30, 30, 30]),
        ]
        field = [Self.inset, 0, size.width - 2 * Self.inset, size.height]
        container = NSTextContainer(size: NSSize(width: size.width - 2 * Self.inset, height: .greatestFiniteMagnitude))
        container.lineFragmentPadding = 0
        storage.addLayoutManager(layout)
        layout.addTextContainer(container)
        text = NSTextView(frame: NSRect(origin: .zero, size: size), textContainer: container)
        text.textContainerInset = NSSize(width: Self.inset, height: Self.inset)
        text.isEditable = false
        text.isSelectable = false
        text.backgroundColor = Look.colour(dark ? [30, 30, 30] : [255, 255, 255])
        text.isVerticallyResizable = true
        text.minSize = size
        text.maxSize = NSSize(width: size.width, height: .greatestFiniteMagnitude)
        view = NSScrollView(frame: NSRect(origin: .zero, size: size))
        view.documentView = text
        caret.boxType = .custom
        caret.borderWidth = 0
        caret.fillColor = Look.colour(Look.caret)
        text.addSubview(caret)

        let url = Bundle.main.url(forResource: "typing", withExtension: "json")
        guard let url, let steps = try JSONDecoder().decode([String: [Step]].self, from: Data(contentsOf: url))[document.rawValue] else {
            throw Problem("typing.json 唔喺 app 入面。")
        }
        var random = Random(state: UInt64(document.rawValue.utf8.count))
        // A terminal is usually full, so that every new line moves all the others.
        var first = dark ? (1 ... 60).map { "[\($0)/60] Compiling Part\($0).swift\n" }.joined() : ""
        for step in steps {
            for character in step.type ?? "" {
                // 60 to 200 ms, longer after a line and now and then in between.
                var gap = 0.06 + 0.14 * random.next()
                if keys.last?.name == "Return" || random.next() < 0.03 { gap += 0.2 + 0.6 * random.next() }
                keys.append(Key(name: Self.names[character] ?? String(character), character: character, hidden: step.hidden ?? false, gap: gap))
            }
            let reply = (step.print ?? "") + (step.complete ?? "")
            if keys.isEmpty { first += reply } else { keys[keys.count - 1].reply += reply }
        }
        storage.setAttributedString(NSAttributedString(string: "\n", attributes: attributes))
        insert(first)
        settle()
    }

    /// Where the caret is: x, y and height from the top left of the view.
    var place: [Double] {
        let box = caretBox
        return [box.minX, box.minY - view.contentView.bounds.minY, box.height]
    }

    /// One key; returns the caret before and after it.
    func press(_ key: Key) -> (before: [Double], after: [Double]) {
        let before = place
        storage.beginEditing()
        if document == .code { edit(key.character) } else if !key.hidden { echo(key.character) }
        insert(key.reply)
        if document == .code { colourLine() }
        storage.endEditing()
        settle()
        return (before, place)
    }

    /// The caret blinks while nothing is typed.
    func blink() { caret.isHidden.toggle() }

    private var caretBox: NSRect {
        layout.ensureLayout(for: container)
        let glyph = layout.glyphIndexForCharacter(at: at)
        let line = layout.lineFragmentRect(forGlyphAt: glyph, effectiveRange: nil)
        let origin = text.textContainerOrigin
        return NSRect(x: origin.x + line.minX + layout.location(forGlyphAt: glyph).x, y: origin.y + line.minY,
                      width: Look.caretWidth, height: line.height)
    }

    /// Keeps the caret in view and puts its picture where it is.
    private func settle() {
        let box = caretBox
        text.sizeToFit()
        let clip = view.contentView
        let bottom = box.maxY + Self.inset
        if bottom > clip.bounds.maxY {
            clip.scroll(to: NSPoint(x: 0, y: bottom - clip.bounds.height))
            view.reflectScrolledClipView(clip)
        }
        caret.frame = box
        caret.isHidden = false
    }

    private func insert(_ new: String, caret: Int? = nil) {
        storage.insert(NSAttributedString(string: new, attributes: attributes), at: at)
        at += caret ?? new.utf16.count
    }

    private func delete(from start: Int, to end: Int) {
        storage.deleteCharacters(in: NSRange(location: start, length: end - start))
        at = start
    }

    private func character(_ i: Int) -> String {
        i < 0 || i >= storage.length ? "" : (storage.string as NSString).substring(with: NSRange(location: i, length: 1))
    }

    /// A plain text field, or a terminal.
    private func echo(_ c: Character) {
        switch c {
        case "\u{8}": delete(from: at - 1, to: at)
        case "\t": break                        // the reply completes the word
        default: insert(String(c))
        }
    }

    /// A code editor: closes brackets and quotes, and indents.
    private func edit(_ c: Character) {
        let before = character(at - 1)
        let after = character(at)
        let line = (storage.string as NSString).lineRange(for: NSRange(location: at, length: 0))
        let new = String(c)
        switch c {
        case "\n":
            let start = (storage.string as NSString).substring(with: line)
            let indent = String(start.prefix { $0 == " " })
            if before == "{" {
                let inner = "\n\(indent)    "
                insert(after == "}" ? "\(inner)\n\(indent)" : inner, caret: inner.count)
            } else {
                insert("\n\(indent)")
            }
        case "\u{8}":
            delete(from: at - 1, to: !after.isEmpty && Self.pairs[before] == after ? at + 1 : at)
        case "↓":
            let next = (storage.string as NSString).lineRange(for: NSRange(location: NSMaxRange(line), length: 0))
            at = NSMaxRange(next) - 1
        case _ where after == new && Self.pairs.values.contains(new):
            at += 1                             // over the one that is already there
        case _ where Self.pairs[new] != nil && !(new == "\"" && before.first?.isLetter == true):
            insert(new + Self.pairs[new]!, caret: 1)
        default:
            insert(new)
        }
    }

    private func colourLine() {
        let line = (storage.string as NSString).lineRange(for: NSRange(location: at, length: 0))
        storage.addAttribute(.foregroundColor, value: attributes[.foregroundColor]!, range: line)
        for (rule, colour) in Self.rules {
            rule.enumerateMatches(in: storage.string, range: line) { match, _, _ in
                if let range = match?.range { storage.addAttribute(.foregroundColor, value: colour, range: range) }
            }
        }
    }
}

/// The same numbers on every run (SplitMix64).
struct Random {
    var state: UInt64

    mutating func next() -> Double {            // 0 up to 1
        state &+= 0x9E37_79B9_7F4A_7C15
        var z = state
        z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
        z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
        return Double((z ^ (z >> 31)) >> 11) / Double(1 << 53)
    }
}
