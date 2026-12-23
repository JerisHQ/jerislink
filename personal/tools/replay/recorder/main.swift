import AppKit

umask(0o077)                                    // what this app writes is for its user only

if CommandLine.arguments.count == 3, CommandLine.arguments[1] == "--self-test" {
    NSApplication.shared.setActivationPolicy(.prohibited)
    do {
        let folder = URL(fileURLWithPath: CommandLine.arguments[2])
        let test = try SelfTest(folder: folder)
        try SafetyTest(room: folder.appendingPathComponent("safety")).run()
        try test.run()
        exit(0)
    } catch {
        FileHandle.standardError.write(Data("self-test: \(error.localizedDescription)\n".utf8))
        exit(1)
    }
}

let director = Director()
NSApplication.shared.delegate = director
NSApplication.shared.run()
