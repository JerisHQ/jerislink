// node mk.mjs <Sources/JerisLinkHost>: adds the loop to two test files, in place. No file of the product is touched
import { readFileSync, writeFileSync } from 'node:fs';
const d = process.argv[2], once = (s, a, b) => { if (s.split(a).length !== 2) throw new Error(`${s.split(a).length - 1} places: ${a.slice(0, 60)}`); return s.replace(a, () => b); };
let t = readFileSync(`${d}/StopSharingSelfTest.swift`, 'utf8');
t = once(t, '\n    /// A viewer that asks for another codec or bitrate restarts the video service.\n', readFileSync(new URL('./loop.swift.txt', import.meta.url), 'utf8') + '\n    /// A viewer that asks for another codec or bitrate restarts the video service.\n');
writeFileSync(`${d}/StopSharingSelfTest.swift`, t);
const f = `${d}/RetransmitSelfTest.swift`; const c = readFileSync(f, 'utf8');
writeFileSync(f, once(c, 'static func run() -> Int32 {\n', 'static func run() -> Int32 {\n        if let spec = ProcessInfo.processInfo.environment["JERISLINK_LOOP"] { StopSharingSelfTest.loop(spec) }      // TEMPORARY\n'));
