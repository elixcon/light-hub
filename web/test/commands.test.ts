import { test, mock } from "node:test";
import assert from "node:assert/strict";
import { commandQueue } from "../src/lib/commands.ts";

/* A coordinator that answers when told to. */
function slow() {
  const sent: [string, unknown][] = [];
  const open: { ok: (v?: unknown) => void; no: (e: Error) => void }[] = [];
  const q = commandQueue((path, payload) => new Promise((ok, no) => { sent.push([path, payload]); open.push({ ok, no }); }));
  const settle = async () => { for (let i = 0; i < 10; i++) await Promise.resolve(); };
  return { q, sent, answer: async () => { open.shift()!.ok(); await settle(); },
    refuse: async (why: string) => { open.shift()!.no(new Error(why)); await settle(); } };
}
const quiet = () => {};
const timed = (name: string, fn: () => Promise<void>) => test(name, async () => {
  mock.timers.enable({ apis: ["setTimeout", "Date"], now: 1_000_000 });
  try { await fn(); } finally { mock.timers.reset(); }
});

timed("one command is on the wire at a time, in the order given", async () => {
  const { q, sent, answer } = slow();
  q.send("/a", 1); q.send("/b", 2);
  assert.deepEqual(sent, [["/a", 1]]);
  await answer();
  assert.deepEqual(sent, [["/a", 1], ["/b", 2]]);
});

timed("behind a slow answer only the slider's newest value waits", async () => {
  const { q, sent, answer } = slow();
  for (let v = 1; v <= 20; v++) { q.slide("/level", v, 120, quiet); mock.timers.tick(130); }
  assert.deepEqual(sent, [["/level", 1]]);
  await answer();
  assert.deepEqual(sent, [["/level", 1], ["/level", 20]]);
  await answer();
  assert.equal(sent.length, 2);
});

timed("two sliders keep a value each", async () => {
  const { q, sent, answer } = slow();
  q.send("/x", 0);
  q.slide("/a", 1, 120, quiet); q.slide("/b", 1, 120, quiet);
  mock.timers.tick(130);
  q.slide("/a", 2, 120, quiet);
  await answer(); await answer(); await answer();
  assert.deepEqual(sent, [["/x", 0], ["/b", 1], ["/a", 2]]);
});

timed("switching off drops what a slider left, waiting or not yet due", async () => {
  const { q, sent, answer } = slow();
  q.slide("/level", 1, 120, quiet);
  mock.timers.tick(130);
  q.slide("/level", 2, 120, quiet);      /* behind the one on the wire */
  q.slide("/level", 3, 120, quiet);      /* its time not come yet */
  assert.ok(q.sliding("/level"));
  q.dropSlider("/level");
  assert.ok(!q.sliding("/level"));
  q.send("/onoff", "off");
  mock.timers.tick(1000);
  await answer(); await answer();
  assert.deepEqual(sent, [["/level", 1], ["/onoff", "off"]]);
});

timed("what another slider was left at goes out ahead of a switch", async () => {
  const { q, sent, answer } = slow();
  q.send("/scan", 0);
  q.slide("/a/level", 1, 120, quiet);
  q.slide("/a/level", 40, 120, quiet);        /* its time not come yet */
  q.slide("/a/color_temp", 2700, 120, quiet); /* waiting */
  q.slide("/b/level", 5, 120, quiet);
  q.dropSlider("/b/level");
  q.flushSliders();
  q.send("/b/onoff", "on");
  mock.timers.tick(1000);
  for (let i = 0; i < 5; i++) if (sent.length > i) await answer();
  assert.deepEqual(sent, [["/scan", 0], ["/a/color_temp", 2700], ["/a/level", 40], ["/b/onoff", "on"]]);
});

timed("a drag's refusal is told once, also when its first value was never sent", async () => {
  const { q, sent, answer, refuse } = slow();
  const told: boolean[] = [];
  const failed = (_: Error, quietly: boolean) => { told.push(!quietly); };
  q.send("/x", 0);
  q.slide("/level", 1, 120, failed);
  q.slide("/level", 2, 120, failed);
  mock.timers.tick(130);                      /* replaces the first, still waiting */
  await answer();
  await refuse("held off");
  assert.deepEqual(sent, [["/x", 0], ["/level", 2]]);
  assert.deepEqual(told, [true]);
  mock.timers.tick(1000);
  q.slide("/level", 3, 120, failed);          /* a new drag: the first is sent and refused */
  q.slide("/level", 4, 120, failed);
  await refuse("held off");
  mock.timers.tick(130);
  await refuse("held off");
  assert.deepEqual(told, [true, true, false]);
});

timed("a command by another method waits its turn like the rest", async () => {
  const { q, sent, answer } = slow();
  const patched: unknown[] = [];
  q.slide("/compare", 1, 200, quiet);
  q.slide("/compare", 2, 200, quiet);
  q.dropSlider("/compare");
  q.send("/light", { gain: 1 }, async (_, v) => { patched.push(v); });
  mock.timers.tick(1000);
  assert.deepEqual(patched, []);
  await answer();
  assert.deepEqual(patched, [{ gain: 1 }]);
  assert.deepEqual(sent, [["/compare", 1]]);
});

timed("a command of the slider's own path is the newer one", async () => {
  const { q, sent, answer } = slow();
  q.slide("/gradient", 1, 300, quiet);
  await answer();
  q.slide("/gradient", 2, 300, quiet);
  q.slide("/level", 5, 300, quiet);
  q.send("/gradient", 3);
  mock.timers.tick(1000);
  await answer(); await answer();
  assert.deepEqual(sent, [["/gradient", 1], ["/level", 5], ["/gradient", 3]]);
});

timed("a refusal reaches its caller and does not stop the rest", async () => {
  const { q, sent, refuse, answer } = slow();
  let why = "";
  q.send("/a", 1).catch((e) => { why = e.message; });
  const second = q.send("/b", 2);
  await refuse("no");
  assert.equal(why, "no");
  await answer();
  await second;
  assert.equal(sent.length, 2);
  let slid = "";
  q.slide("/c", 1, 120, (e) => { slid = e.message; });
  await refuse("busy");
  assert.equal(slid, "busy");
});
