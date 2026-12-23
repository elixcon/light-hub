/* Matter OTA file (.ota) header parser and formatting helpers for local
 * Thread device updates. Mirrors main/matter_ota_file.c byte-for-byte.
 *
 * Pure functions only, so `npm test` runs them without a browser. */
import type { StateUpdate, ThreadOtaStatus } from "./types.ts";

export const MATTER_OTA_MAGIC = 0x1beef11e;
export const MATTER_OTA_FIXED_LEN = 16;
export const MATTER_OTA_TLV_MAX = 1024;

export interface MatterOtaHeader {
  headerSize: number;
  totalSize: number;
  vendorId: number;
  productId: number;
  softwareVersion: number;
  softwareVersionString: string;
  payloadSize: number;
  minApplicable?: number;
  maxApplicable?: number;
  releaseNotesUrl?: string;
  digestType: number;
}

const REQ_TAGS = (1 << 0) | (1 << 1) | (1 << 2) | (1 << 3) | (1 << 4) | (1 << 8) | (1 << 9);

function readUint(buf: Uint8Array, view: DataView, end: number, pos: number, type: number): [number, number] {
  const n = type === 0x04 ? 1 : type === 0x05 ? 2 : type === 0x06 ? 4 : type === 0x07 ? 8 : 0;
  if (!n || pos + n > end) throw new Error("invalid unsigned integer in Matter OTA header");
  let v: number;
  if (n === 1) v = buf[pos];
  else if (n === 2) v = view.getUint16(pos, true);
  else if (n === 4) v = view.getUint32(pos, true);
  else {
    const lo = view.getUint32(pos, true);
    const hi = view.getUint32(pos + 4, true);
    if (hi > 0x1fffff) throw new Error("integer overflow in Matter OTA header");
    v = hi * 0x100000000 + lo;
  }
  return [v, pos + n];
}

function readSlice(buf: Uint8Array, view: DataView, end: number, pos: number, type: number, utf8: boolean): [Uint8Array, number] {
  const base = utf8 ? 0x0c : 0x10;
  if (type < base || type > base + 3) throw new Error("invalid string in Matter OTA header");
  const lbytes = 1 << (type - base);
  if (pos + lbytes > end) throw new Error("truncated string length in Matter OTA header");
  let len: number;
  if (lbytes === 1) len = buf[pos];
  else if (lbytes === 2) len = view.getUint16(pos, true);
  else if (lbytes === 4) len = view.getUint32(pos, true);
  else {
    const lo = view.getUint32(pos, true);
    const hi = view.getUint32(pos + 4, true);
    if (hi !== 0) throw new Error("string too long in Matter OTA header");
    len = lo;
  }
  const start = pos + lbytes;
  if (start + len > end) throw new Error("truncated string in Matter OTA header");
  return [buf.subarray(start, start + len), start + len];
}

function decodeCleanString(bytes: Uint8Array, maxLen: number): string {
  if (bytes.byteLength > maxLen) throw new Error("string too long in Matter OTA header");
  for (let i = 0; i < bytes.byteLength; i++) {
    const c = bytes[i];
    if (c === 0 || c < 0x20 || c === 0x7f) throw new Error("invalid character in Matter OTA header");
  }
  return new TextDecoder("utf-8", { fatal: true }).decode(bytes);
}

/* Parses and validates a complete Matter .ota image (Matter Core Spec §11.20.2.2).
 * Throws with a plain-English reason when invalid. */
export function parseMatterOtaFile(buf: Uint8Array): MatterOtaHeader {
  if (buf.byteLength < MATTER_OTA_FIXED_LEN) {
    throw new Error("too short to be a Matter OTA file");
  }
  const view = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  if (view.getUint32(0, true) !== MATTER_OTA_MAGIC) {
    throw new Error("not a Matter OTA file (no 0x1BEEF11E header)");
  }
  const totalLo = view.getUint32(4, true);
  const totalHi = view.getUint32(8, true);
  const tlvSize = view.getUint32(12, true);
  if (tlvSize < 2 || tlvSize > MATTER_OTA_TLV_MAX) {
    throw new Error("invalid Matter OTA header size");
  }
  const headerSize = MATTER_OTA_FIXED_LEN + tlvSize;
  if (totalHi !== 0 || totalLo < headerSize) {
    throw new Error("invalid Matter OTA total file size");
  }
  if (totalLo !== buf.byteLength) {
    throw new Error(`the file is not the length its Matter OTA header says (${buf.byteLength} of ${totalLo} bytes)`);
  }

  let pos = MATTER_OTA_FIXED_LEN;
  const end = headerSize;
  if (buf[pos++] !== 0x15) {
    throw new Error("invalid Matter OTA TLV header (expected anonymous struct)");
  }

  let seen = 0;
  let closed = false;
  let vendorId = 0, productId = 0, softwareVersion = 0, payloadSize = 0, digestType = 0;
  let softwareVersionString = "";
  let minApplicable: number | undefined;
  let maxApplicable: number | undefined;
  let releaseNotesUrl: string | undefined;

  while (pos < end) {
    const ctrl = buf[pos++];
    if (ctrl === 0x18) { closed = true; break; }
    if ((ctrl & 0xe0) !== 0x20 || pos >= end) throw new Error("invalid Matter OTA TLV element");
    const tag = buf[pos++];
    const type = ctrl & 0x1f;
    if (tag > 9) throw new Error("unknown tag in Matter OTA header");
    const bit = 1 << tag;
    if (seen & bit) throw new Error("duplicate tag in Matter OTA header");
    seen |= bit;

    let v: number;
    let slice: Uint8Array;
    switch (tag) {
      case 0:
        [v, pos] = readUint(buf, view, end, pos, type);
        if (v > 0xffff) throw new Error("invalid VendorId in Matter OTA header");
        vendorId = v;
        break;
      case 1:
        [v, pos] = readUint(buf, view, end, pos, type);
        if (v > 0xffff) throw new Error("invalid ProductId in Matter OTA header");
        productId = v;
        break;
      case 2:
        [v, pos] = readUint(buf, view, end, pos, type);
        if (v > 0xffffffff) throw new Error("invalid SoftwareVersion in Matter OTA header");
        softwareVersion = v >>> 0;
        break;
      case 3:
        [slice, pos] = readSlice(buf, view, end, pos, type, true);
        if (slice.byteLength === 0) throw new Error("empty SoftwareVersionString in Matter OTA header");
        softwareVersionString = decodeCleanString(slice, 64);
        break;
      case 4:
        [v, pos] = readUint(buf, view, end, pos, type);
        if (v > 0xffffffff) throw new Error("invalid PayloadSize in Matter OTA header");
        payloadSize = v >>> 0;
        break;
      case 5:
        [v, pos] = readUint(buf, view, end, pos, type);
        if (v > 0xffffffff) throw new Error("invalid MinApplicableSoftwareVersion in Matter OTA header");
        minApplicable = v >>> 0;
        break;
      case 6:
        [v, pos] = readUint(buf, view, end, pos, type);
        if (v > 0xffffffff) throw new Error("invalid MaxApplicableSoftwareVersion in Matter OTA header");
        maxApplicable = v >>> 0;
        break;
      case 7:
        [slice, pos] = readSlice(buf, view, end, pos, type, true);
        releaseNotesUrl = decodeCleanString(slice, 256);
        break;
      case 8:
        [v, pos] = readUint(buf, view, end, pos, type);
        if (v < 1 || v > 12) throw new Error("invalid ImageDigestType in Matter OTA header");
        digestType = v;
        break;
      case 9:
        [slice, pos] = readSlice(buf, view, end, pos, type, false);
        if (slice.byteLength === 0 || slice.byteLength > 64) throw new Error("invalid ImageDigest in Matter OTA header");
        break;
    }
  }

  if (!closed || pos !== end) throw new Error("unterminated or malformed Matter OTA TLV header");
  if ((seen & REQ_TAGS) !== REQ_TAGS) throw new Error("Matter OTA header is missing required fields");
  if (vendorId === 0 || vendorId === 0xffff) throw new Error("Matter OTA header has no valid VendorId");
  if (payloadSize === 0 || headerSize + payloadSize !== totalLo) {
    throw new Error("Matter OTA PayloadSize does not match TotalSize");
  }
  if (minApplicable !== undefined && maxApplicable !== undefined && minApplicable > maxApplicable) {
    throw new Error("Matter OTA header has inverted applicable version range");
  }

  return {
    headerSize,
    totalSize: totalLo,
    vendorId,
    productId,
    softwareVersion,
    softwareVersionString,
    payloadSize,
    minApplicable,
    maxApplicable,
    releaseNotesUrl,
    digestType,
  };
}

export function matterVersionText(ver: number | null | undefined, str?: string | null): string {
  const s = str?.trim() || "";
  if (s && ver != null) {
    const n = String(ver >>> 0);
    return s === n ? s : `${s} (${n})`;
  }
  if (s) return s;
  if (ver != null) return String(ver >>> 0);
  return "unknown";
}

/* The last status the page got, brought up to date with the little the
 * coordinator says while a device downloads. */
export const servingFrom = (last: ThreadOtaStatus, u: StateUpdate): ThreadOtaStatus => ({
  ...last,
  state: "serving", source: "url", target: u.node_id, error: null,
  transfer: {
    from_version: 0, device_version: null, device_version_string: null,
    block_size: 0, started_s_ago: 0,
    ...(last.transfer?.node_id === u.node_id ? last.transfer : {}),
    node_id: u.node_id, to_version: u.to_version, to_version_string: u.to_version_string,
    offset: u.offset, size: u.size, progress_s_ago: 0, status: null,
  },
});
