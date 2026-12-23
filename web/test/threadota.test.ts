import { test } from "node:test";
import assert from "node:assert/strict";
import { MATTER_OTA_MAGIC, matterVersionText, parseMatterOtaFile, servingFrom } from "../src/lib/threadota.ts";
import type { StateUpdate, ThreadOtaStatus } from "../src/lib/types.ts";

function buildOta(opts: {
  vid?: number;
  pid?: number;
  ver?: number;
  verStr?: string;
  payloadSize?: number;
  min?: number;
  max?: number;
  notes?: string;
  digestType?: number;
  digestLen?: number;
  omitDigest?: boolean;
  extraTotal?: number;
} = {}): Uint8Array {
  const tlv: number[] = [0x15];
  const pushU16 = (tag: number, v: number) => tlv.push(0x25, tag, v & 0xff, (v >> 8) & 0xff);
  const pushU32 = (tag: number, v: number) => tlv.push(0x26, tag, v & 0xff, (v >>> 8) & 0xff, (v >>> 16) & 0xff, (v >>> 24) & 0xff);
  const pushU8 = (tag: number, v: number) => tlv.push(0x24, tag, v & 0xff);
  const pushStr = (tag: number, s: string) => {
    const b = new TextEncoder().encode(s);
    tlv.push(0x2c, tag, b.length, ...b);
  };
  const pushBytes = (tag: number, n: number) => {
    tlv.push(0x30, tag, n);
    for (let i = 0; i < n; i++) tlv.push(0xa5);
  };

  pushU16(0, opts.vid ?? 0x117c);
  pushU16(1, opts.pid ?? 0x4111);
  pushU32(2, opts.ver ?? 16777221);
  pushStr(3, opts.verStr ?? "1.0.5");
  const payloadSize = opts.payloadSize ?? 64;
  pushU32(4, payloadSize);
  if (opts.min !== undefined) pushU32(5, opts.min);
  if (opts.max !== undefined) pushU32(6, opts.max);
  if (opts.notes !== undefined) pushStr(7, opts.notes);
  pushU8(8, opts.digestType ?? 1);
  if (!opts.omitDigest) pushBytes(9, opts.digestLen ?? 32);
  tlv.push(0x18);

  const headerSize = 16 + tlv.length;
  const totalSize = headerSize + payloadSize + (opts.extraTotal ?? 0);
  const out = new Uint8Array(totalSize);
  const view = new DataView(out.buffer);
  view.setUint32(0, MATTER_OTA_MAGIC, true);
  view.setUint32(4, totalSize, true);
  view.setUint32(8, 0, true);
  view.setUint32(12, tlv.length, true);
  out.set(tlv, 16);
  return out;
}

test("parseMatterOtaFile accepts valid full and minimal images", () => {
  const full = buildOta({ min: 100, max: 200, notes: "https://example.com/rel" });
  const h = parseMatterOtaFile(full);
  assert.equal(h.vendorId, 0x117c);
  assert.equal(h.productId, 0x4111);
  assert.equal(h.softwareVersion, 16777221);
  assert.equal(h.softwareVersionString, "1.0.5");
  assert.equal(h.payloadSize, 64);
  assert.equal(h.minApplicable, 100);
  assert.equal(h.maxApplicable, 200);
  assert.equal(h.releaseNotesUrl, "https://example.com/rel");
  assert.equal(h.totalSize, full.byteLength);

  const min = buildOta();
  const hm = parseMatterOtaFile(min);
  assert.equal(hm.minApplicable, undefined);
  assert.equal(hm.releaseNotesUrl, undefined);
});

test("parseMatterOtaFile rejects malformed, truncated, or Zigbee files", () => {
  assert.throws(() => parseMatterOtaFile(new Uint8Array(10)), /too short/);

  const zb = buildOta();
  new DataView(zb.buffer).setUint32(0, 0x0beef11e, true);
  assert.throws(() => parseMatterOtaFile(zb), /0x1BEEF11E/);

  const truncated = buildOta().subarray(0, 40);
  assert.throws(() => parseMatterOtaFile(truncated), /length/);

  assert.throws(() => parseMatterOtaFile(buildOta({ omitDigest: true })), /missing required/);
  assert.throws(() => parseMatterOtaFile(buildOta({ vid: 0 })), /VendorId/);
  assert.throws(() => parseMatterOtaFile(buildOta({ min: 50, max: 10 })), /inverted/);
  assert.throws(() => parseMatterOtaFile(buildOta({ extraTotal: 1 })), /PayloadSize/);
  assert.throws(() => parseMatterOtaFile(buildOta({ verStr: "1.0\n2" })), /invalid character/);
});

test("matterVersionText formats numeric and string versions cleanly", () => {
  assert.equal(matterVersionText(16777221, "1.0.5"), "1.0.5 (16777221)");
  assert.equal(matterVersionText(42, "42"), "42");
  assert.equal(matterVersionText(42, null), "42");
  assert.equal(matterVersionText(null, "1.0.5"), "1.0.5");
  assert.equal(matterVersionText(null, null), "unknown");
});

test("servingFrom brings the last full status up to date with the short answer", () => {
  const image = { vendor_id: 1, product_id: 2, software_version: 9, software_version_string: "1.9", size: 1000, release_notes_url: null };
  const ready: ThreadOtaStatus = { state: "ready", source: "url", image, error: "old", target: "0A", transfer: null, check: null, queries: 1, refused: 0, last_query: null };
  const u: StateUpdate = { busy: "update", name: "Wheel", node_id: "0A", to_version: 9, to_version_string: "1.9", offset: 512, size: 1000 };

  const first = servingFrom(ready, u);
  assert.equal(first.state, "serving");
  assert.equal(first.error, null);
  assert.equal(first.image, image);
  assert.equal(first.transfer?.offset, 512);
  assert.equal(first.transfer?.size, 1000);
  assert.equal(ready.state, "ready");

  /* What is known of this transfer stays; another device's does not. */
  const known = { ...first, transfer: { ...first.transfer!, from_version: 7, status: 3 } };
  const next = servingFrom(known, { ...u, offset: 600 });
  assert.equal(next.transfer?.offset, 600);
  assert.equal(next.transfer?.from_version, 7);
  assert.equal(next.transfer?.status, null);
  assert.equal(servingFrom(known, { ...u, node_id: "0B" }).transfer?.from_version, 0);
});
