import { test } from "node:test";
import assert from "node:assert/strict";
import { pollGap, IDLE_POLL, PAIR_POLL, UPDATE_POLL } from "../src/lib/poll.ts";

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

test("a Thread device downloading from a URL also slows the poll", () => {
  assert.equal(pollGap({ ...quiet, threadOta: { state: "serving", source: "url" } }), UPDATE_POLL);
  for (const state of ["fetching", "ready", "stalled", "applying", "finished", "failed"] as const) {
    assert.equal(pollGap({ ...quiet, threadOta: { state, source: "url" } }), IDLE_POLL, state);
  }
  assert.equal(pollGap({ ...quiet, pending: true, threadOta: { state: "serving", source: "url" } }), IDLE_POLL);
});

test("somebody waiting for an answer gets it as quickly during an update", () => {
  const ota = { state: "serving", source: "url" } as const;
  assert.equal(pollGap({ ...quiet, pending: true, ota }), IDLE_POLL);
  assert.equal(pollGap({ ...quiet, pairing: true, ota }), PAIR_POLL);
  assert.equal(pollGap({ ...quiet, capturing: true, ota }), PAIR_POLL);
});
