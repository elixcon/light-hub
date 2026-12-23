/* How long the page waits before it asks the coordinator again. Pure, so
 * `npm test` runs it without a browser; state.svelte.ts does the asking. */
import type { ThreadOtaStatus, ZbOtaStatus } from "./types.ts";

export const IDLE_POLL = 2000, PAIR_POLL = 1000, BUSY_POLL = 5000, UPDATE_POLL = 10_000;

/* A Thread device is downloading firmware that the coordinator fetches itself.
 * That takes the radio and most of the free memory for some minutes, and an open
 * page gets in its way, so the page stops asking and Banners.svelte says to reload
 * it. Only while the download runs: one that has stalled can stay so for ever. */
export const restsForThreadUpdate = (ota?: Pick<ThreadOtaStatus, "state" | "source"> | null): boolean =>
  ota?.state === "serving" && ota.source === "url";

/* While the coordinator sends a Zigbee device firmware it fetches itself, the
 * page asks less often. Wi-Fi and 802.15.4 share one antenna, and a device whose
 * request is lost waits some 10 s before it asks again: a Hue spot read 142 B/s
 * with a page polling every 2 s, and 341 B/s without one. For a Thread device it
 * does not ask at all, which is what null says.
 *
 * Not for a file from this computer (source "push"): its poll is what says
 * which part to send next, and a fast device reads what is left of the buffer
 * by then in about 4 s. And not while somebody waits for something: a remote's
 * press, a device to join, or a lamp to agree with the switch. */
export function pollGap(s: {
  pairing: boolean;
  capturing: boolean;
  pending: boolean;
  ota?: Pick<ZbOtaStatus, "state" | "source"> | null;
  threadOta?: Pick<ThreadOtaStatus, "state" | "source"> | null;
}): number | null {
  if (s.pairing || s.capturing) return PAIR_POLL;
  if (s.pending) return IDLE_POLL;
  if (restsForThreadUpdate(s.threadOta)) return null;
  if (s.ota?.state === "serving" && s.ota.source === "url") return UPDATE_POLL;
  return IDLE_POLL;
}
