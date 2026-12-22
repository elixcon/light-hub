import { test, mock } from "node:test";
import assert from "node:assert/strict";
import { saver } from "../src/lib/saver.ts";

const timed = (name: string, fn: () => void) => test(name, () => {
  mock.timers.enable({ apis: ["setTimeout"] });
  try { fn(); } finally { mock.timers.reset(); }
});

timed("a drag is saved once, as it ended", () => {
  const s = saver(400), saved: number[] = [];
  for (const v of [1, 2, 3]) { s.put("a", () => saved.push(v)); mock.timers.tick(100); }
  assert.deepEqual(saved, []);
  mock.timers.tick(300);
  assert.deepEqual(saved, [3]);
  mock.timers.tick(1000);
  assert.deepEqual(saved, [3]);
});

timed("leaving the page saves at once, and only once", () => {
  const s = saver(400), saved: string[] = [];
  s.put("a", () => saved.push("a"));
  s.flush();
  assert.deepEqual(saved, ["a"]);
  mock.timers.tick(1000);
  s.flush();
  assert.deepEqual(saved, ["a"]);
});

timed("an edit of another light does not take the place of the first one's", () => {
  const s = saver(400), saved: string[] = [];
  s.put("a", () => saved.push("a"));
  s.put("b", () => saved.push("b"));
  assert.deepEqual(saved, ["a"]);
  mock.timers.tick(400);
  assert.deepEqual(saved, ["a", "b"]);
});

timed("a save can ask for no wait", () => {
  const s = saver(400), saved: string[] = [];
  s.put("a", () => saved.push("a"), 0);
  mock.timers.tick(1);
  assert.deepEqual(saved, ["a"]);
});
