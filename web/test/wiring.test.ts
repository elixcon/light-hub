import { test } from "node:test";
import assert from "node:assert/strict";
import { lightPins, noPins } from "../src/lib/wiring.ts";

test("a light's pins are those its type uses", () => {
  const kept = { gpio: 4, gpio_warm: 5, gpio_neutral: 6 };
  assert.equal(lightPins({ kind: "onoff", ...kept }), "GPIO 4");
  assert.equal(lightPins({ kind: "strip", ...kept }), "GPIO 4");
  assert.equal(lightPins({ kind: "cwww", ...kept }), "GPIO 4 + 5");
  assert.equal(lightPins({ kind: "cwnwww", ...kept }), "GPIO 4 + 6 + 5");
});

test("a light missing one of them is not shown as finished", () => {
  assert.equal(lightPins({ kind: "cwww", gpio: 0, gpio_warm: null }), null);
  assert.equal(noPins({ kind: "cwww" }), "pins not chosen yet");
  assert.equal(lightPins({ kind: "dim", gpio: null }), null);
  assert.equal(lightPins({ kind: "dim", gpio: 0 }), "GPIO 0");
});
