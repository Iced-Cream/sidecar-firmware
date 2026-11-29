// pi/engine/tests/page_boxes.test.mjs - S8: the status page shows both boxes alike (/status "boxes", bridge.cpp
// boxes_json): each slot's card (boxTile) and the MIDI bridge's box words (boxWord: the type, or the UID when two boxes of
// one type are attached). node --test pi/engine/tests/page_boxes.test.mjs
import test from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";

const HERE = dirname(fileURLToPath(import.meta.url));
const page = readFileSync(join(HERE, "..", "www", "index.html"), "utf8");
const a = page.indexOf("function boxWord("), b = page.indexOf("function boxesRender(");
assert.ok(a > 0 && b > a, "boxWord .. boxesRender in index.html");
const F = new Function(page.slice(a, b) + "; return { boxWord, boxTile, boxRows };")();

const rytm = { slot: 0, box: "Rytm", name: "Analog Rytm MKII", uid: "c0ffee01", folder: "/.rytm/c0ffee01", stream: "Analog Rytm MKII",
  transport: 0, midibridge: true, clock: { tracks: 13, transport: 1, bpm10: 1200, ticks: 10, pattern: 0 },
  screen: { open: true, client: "SIDECAR", hellos: 1 }, kv: { project: 3, name: "LIVE", records: 2 }, locks: { sets: 1 },
  route: { open: 1 }, dsp: { used: 0 }, proc: { used: 0 } };
const a4 = { ...rytm, slot: 1, box: "A4", name: "Analog Four MKII", uid: "c0ffee02", folder: "/.a4/c0ffee02", transport: 1,
  midibridge: false, screen: { open: false, hellos: 1 } };

test("each slot's card says the same things whichever slot", () => {
  const [v0, d0, c0] = F.boxTile(rytm), [v1, d1, c1] = F.boxTile({ ...rytm, slot: 1, transport: 1 });
  assert.equal(v0, v1);
  assert.equal(c0, "good");
  assert.equal(c1, "good");
  assert.match(d0, /Overbridge · host link · 120\.0 BPM playing · screen: SIDECAR · MIDI bridge/);
  assert.match(d1, /link1/);
  assert.deepEqual(F.boxTile(null), ["free", "no box", ""]);
  assert.deepEqual(F.boxTile({ slot: 1, box: null }), ["free", "no box", ""]);
});

test("the bridge's words: the type, the UID for two of one type", () => {
  assert.equal(F.boxWord(rytm, [rytm, a4]), "rytm");
  assert.equal(F.boxWord(a4, [rytm, a4]), "a4");
  const r2 = { ...rytm, slot: 1, uid: "9f003fa2", folder: "/.rytm/9f003fa2" };
  assert.equal(F.boxWord(rytm, [rytm, r2]), "c0ffee01");
  assert.equal(F.boxWord(r2, [rytm, r2]), "9f003fa2");
  assert.equal(F.boxWord({ box: null }, []), "");
});

test("the Boxes section's rows", () => {
  const rows = Object.fromEntries(F.boxRows(a4));
  assert.match(rows.Folder, /\/\.a4\/c0ffee02/);
  assert.match(rows.Screen, /closed/);
  assert.match(rows.Audio, /1 route points · 0 DSP slots · 0 processor slots/);
});
