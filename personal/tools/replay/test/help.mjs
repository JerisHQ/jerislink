import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import test from 'node:test';
import assert from 'node:assert/strict';
import { closeScene, openScene, readMeta } from '../analyze/recording.mjs';
import { Maker } from './synth.mjs';

// One new folder for each made-up recording; all removed at the end.
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'replay-test-'));
test.after(() => fs.rmSync(root, { recursive: true, force: true }));
let folders = 0;
export const maker = (meta) => new Maker(path.join(root, String(folders++)), { stream: [640, 360], ...meta });

export function run(m, name, analyzeScene) {
  const meta = readMeta(m.dir);
  const scene = openScene(m.dir, meta, name);
  try { return analyzeScene(scene, meta); } finally { closeScene(scene); }
}

export const near = (value, want, by, what) => assert.ok(Math.abs(value - want) <= by, `${what}: ${value}, expected ${want} ± ${by}`);

// 500 keys to type.
export const text = 'the quick brown fox jumps over it\n'.repeat(15).slice(0, 500);
