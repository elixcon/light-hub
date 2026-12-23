import { test } from "node:test";
import assert from "node:assert/strict";
import { pollGap, restsForThreadUpdate, IDLE_POLL, PAIR_POLL, UPDATE_POLL } from "../src/lib/poll.ts";

const quiet = { pairing: false, capturing: false, pending: false };

test("a page with nothing going on, or a node without Zigbee updates, polls as ever", () => {
  assert.equal(pollGap(quiet), IDLE_POLL);
  assert.equal(pollGap({ ...quiet, ota: { state: "idle", source: null } }), IDLE_POLL);
});

test("only a device being sent firmware slows the poll", () => {
  assert.equal(pollGap({ ...quiet, ota: { state: "serving", source: "url" } }), UPDATE_POLL);
  for (const state of ["fetching", "ready", "stalled", "finished", "failed"] as const) {
    assert.equal(pollGap({ ...quiet, ota: { state, source: "url" } }), IDLE_POLL, state);
  }
});

test("a file sent from the browser keeps the poll that feeds it", () => {
  assert.equal(pollGap({ ...quiet, ota: { state: "serving", source: "push" } }), IDLE_POLL);
  assert.equal(pollGap({ ...quiet, threadOta: { state: "serving", source: "push" } }), IDLE_POLL);
});

test("a Thread device downloading from a URL stops the poll", () => {
  const threadOta = { state: "serving", source: "url" } as const;
  assert.equal(pollGap({ ...quiet, threadOta }), null);
  assert.equal(restsForThreadUpdate(threadOta), true);
  /* Before and after it, and once it has stalled, which can last for ever. */
  for (const state of ["fetching", "ready", "stalled", "applying", "finished", "failed"] as const) {
    assert.equal(pollGap({ ...quiet, threadOta: { state, source: "url" } }), IDLE_POLL, state);
    assert.equal(restsForThreadUpdate({ state, source: "url" }), false, state);
  }
  assert.equal(restsForThreadUpdate({ state: "serving", source: "push" }), false);
  assert.equal(restsForThreadUpdate(null), false);
  assert.equal(restsForThreadUpdate(undefined), false);
});

test("somebody waiting for an answer gets it while a Thread device downloads", () => {
  const threadOta = { state: "serving", source: "url" } as const;
  assert.equal(pollGap({ ...quiet, pending: true, threadOta }), IDLE_POLL);
  assert.equal(pollGap({ ...quiet, pairing: true, threadOta }), PAIR_POLL);
  assert.equal(pollGap({ ...quiet, capturing: true, threadOta }), PAIR_POLL);
});

test("somebody waiting for an answer gets it as quickly during an update", () => {
  const ota = { state: "serving", source: "url" } as const;
  assert.equal(pollGap({ ...quiet, pending: true, ota }), IDLE_POLL);
  assert.equal(pollGap({ ...quiet, pairing: true, ota }), PAIR_POLL);
  assert.equal(pollGap({ ...quiet, capturing: true, ota }), PAIR_POLL);
});
