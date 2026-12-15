/* Updating a Zigbee device: find its image in the Zigbee2MQTT index and hand
 * the URL to the coordinator, which streams the file directly via HTTP/HTTPS
 * Range requests through a 32 KiB flash ring buffer and notifies the device
 * once the opening sectors are cached. The tab can close immediately, images
 * of any size work, and sleepy remotes download unattended whenever they wake.
 *
 * Local files picked from the user's computer are unwrapped here (trimOta) and
 * pushed in 4 KiB-aligned slices into the same flash ring buffer whenever the
 * coordinator's status asks for `need_offset` / `need_len`.
 *
 * Module state, so leaving the page and coming back keeps the status bar. */
import { toast } from "./toast.svelte.ts";
import { app, data, refresh, setStatusHook } from "./state.svelte.ts";
import { api, post, del } from "./api.ts";
import { INDEX_URL, askedSince, bytesToBase64, newestFor, trimOta, versionText, type IndexEntry } from "./zbota.ts";
import type { Device, ZbOtaStatus } from "./types.ts";

export const zbota = $state({
  busy: false,
  ieee: null as string | null,        /* the device the local progress bar belongs to */
  fraction: null as number | null,    /* null = indeterminate */
  message: "",
  asking: null as string | null,      /* a sleepy device being waited on to wake and answer */
});

let index: IndexEntry[] | null = null;
let indexLoading: Promise<IndexEntry[]> | null = null;

/* Local-file browser push session (kept in memory until finished or cancelled). */
let localStream: { file: Uint8Array; ieee: string; pushing: boolean } | null = null;

function onBeforeUnload(ev: BeforeUnloadEvent) {
  ev.preventDefault();
  ev.returnValue = "";
}

function clearLocalStream() {
  if (!localStream) return;
  localStream = null;
  if (typeof window !== "undefined") window.removeEventListener("beforeunload", onBeforeUnload);
}

async function pumpLocalStream(offset: number, length: number) {
  const s = localStream;
  if (!s || s.pushing) return;
  s.pushing = true;
  let off = offset;
  let len = length;
  try {
    while (localStream === s && len > 0 && off < s.file.byteLength) {
      const end = Math.min(off + len, s.file.byteLength);
      const chunk = s.file.subarray(off, end);
      const next = await api<ZbOtaStatus>(`/api/zigbee/ota/chunk?offset=${off}`, {
        method: "POST",
        headers: { "Content-Type": "application/octet-stream" },
        body: chunk as BodyInit,
      });
      if (app.status) app.status.zigbee.ota = next;
      if (next.source !== "push" || next.need_offset == null || !next.need_len || next.need_offset === off) {
        if (next.source !== "push" || next.state === "finished" || next.state === "failed" || next.state === "idle") {
          clearLocalStream();
        }
        break;
      }
      off = next.need_offset;
      len = next.need_len;
    }
  } catch (err: any) {
    /* Transient network hiccup: the next state poll will see need_offset and retry. */
    if (localStream === s && app.status?.zigbee.ota?.source !== "push") clearLocalStream();
    if (err?.message && !localStream) toast(err.message);
  } finally {
    s.pushing = false;
  }
}

/* Called by state.svelte.ts on every poll so a browser-pushed local file keeps
 * the coordinator's 32 KiB flash ring fed while the device downloads. */
export function syncZbOta(ota: ZbOtaStatus | undefined) {
  if (!localStream) return;
  if (!ota || ota.source !== "push" || ota.state === "idle" || ota.state === "finished" || ota.state === "failed") {
    clearLocalStream();
    return;
  }
  if (ota.need_offset != null && ota.need_len != null && ota.need_len > 0) {
    pumpLocalStream(ota.need_offset, ota.need_len);
  }
}

setStatusHook((s) => syncZbOta(s.zigbee?.ota));

/* 567 KB, fetched once per page load and only when somebody asks. */
export function loadIndex(): Promise<IndexEntry[]> {
  if (index) return Promise.resolve(index);
  indexLoading ??= fetch(INDEX_URL, { cache: "no-cache" })
    .then(async (r) => {
      if (!r.ok) throw new Error(`the firmware index answered ${r.status}`);
      index = (await r.json()) as IndexEntry[];
      return index;
    })
    .catch((err) => {
      indexLoading = null;
      throw new Error(err instanceof TypeError ? "could not reach GitHub for the firmware index" : err.message);
    });
  return indexLoading;
}

export type UpdateCheck =
  | { kind: "unknown" }                       /* the device has not said what it runs */
  | { kind: "no_answer" }                     /* a remote was asked and did not wake up to answer */
  | { kind: "current" }
  | { kind: "available"; entry: IndexEntry; fits: boolean };

const sleep = (ms: number) => new Promise((resolve) => setTimeout(resolve, ms));

/* How long a remote is given to be woken. The coordinator holds the question
 * for ten minutes, but somebody looking at a spinner is not. */
const WAKE_WAIT_MS = 90_000;

/* Makes a device say what it runs now, and waits for the answer: what is on
 * record can be missing, or stale - a device that has just updated need not
 * rejoin. A lamp answers in seconds. A sleepy remote hears the question only
 * once it is woken, which is what `zbota.asking` tells the page to ask for.
 * Resolves with the device as the poll now has it, and whether it answered. */
export async function askDevice(d: Device): Promise<{ device: Device; answered: boolean }> {
  const askedAt = Date.now();
  await post("/api/zigbee/ota/ask", { ieee: d.ieee });
  const sleepy = isSleepy(d);
  if (sleepy) zbota.asking = d.ieee;
  try {
    const until = askedAt + (sleepy ? WAKE_WAIT_MS : 12_000);
    while (Date.now() < until) {
      await sleep(1500);
      await refresh();
      const now = data.devices.find((x) => x.ieee === d.ieee);
      if (now && askedSince(now.ota?.queried_s_ago, askedAt, Date.now())) return { device: now, answered: true };
    }
  } finally {
    if (zbota.asking === d.ieee) zbota.asking = null;
  }
  return { device: data.devices.find((x) => x.ieee === d.ieee) ?? d, answered: false };
}

export async function checkForUpdate(device: Device): Promise<UpdateCheck> {
  /* Ask first, or the version compared is whatever was on record. */
  const [{ device: d, answered }] = await Promise.all([askDevice(device), loadIndex()]);
  const o = d.ota;
  if (!o || o.manufacturer_code == null || o.image_type == null || o.file_version == null) {
    return { kind: !answered && isSleepy(d) ? "no_answer" : "unknown" };
  }
  const entry = newestFor(await loadIndex(), {
    ota: { manufacturer_code: o.manufacturer_code, image_type: o.image_type, file_version: o.file_version, hw_version: o.hw_version },
    manufacturer: d.manufacturer,
    model: d.model,
  });
  if (!entry) return { kind: "current" };
  /* Images of any size stream through the flash ring buffer whenever zb_ota exists. */
  const room = app.status?.zigbee.ota?.room ?? 0;
  return { kind: "available", entry, fits: room > 0 };
}

const show = (ieee: string, fraction: number | null, message: string) => {
  zbota.ieee = ieee;
  zbota.fraction = fraction;
  zbota.message = message;
};

/* The active URL stream is already this exact image: just notify the device. */
function alreadyStreamingUrl(entry: { manufacturerCode: number; imageType: number; fileVersion: number }): boolean {
  const s = app.status?.zigbee.ota;
  const img = s?.image;
  return s?.source === "url" && !!img && img.manufacturer_code === entry.manufacturerCode &&
    img.image_type === entry.imageType && img.file_version >>> 0 === entry.fileVersion >>> 0;
}

/* A device whose endpoints are all remote keys or motion sensors sleeps. The
 * coordinator sends it the notify again whenever it is heard from in the next
 * ten minutes, so a press or a motion is what delivers it. The same test as
 * device_listens in zb_coordinator.c. */
export const isSleepy = (d: Device) =>
  d.endpoints.length > 0 && d.endpoints.every((e) => e.features.includes("switch") || e.features.includes("motion"));

/* Hands the index entry's URL straight to the coordinator, which fetches the
 * opening sectors via HTTP/HTTPS Range requests and notifies the device itself. */
export async function installEntry(d: Device, entry: IndexEntry) {
  if (zbota.busy) { toast("Another firmware update is starting already"); return; }
  zbota.busy = true;
  clearLocalStream();
  try {
    if (alreadyStreamingUrl(entry)) {
      show(d.ieee, null, `Asking ${d.name} to fetch it…`);
      const st = await post<ZbOtaStatus>("/api/zigbee/ota/notify", { ieee: d.ieee });
      if (app.status) app.status.zigbee.ota = st;
    } else {
      show(d.ieee, null, `Starting stream of ${entry.fileName}…`);
      const st = await post<ZbOtaStatus>("/api/zigbee/ota/url", {
        url: entry.url,
        ieee: d.ieee,
        manufacturer_code: entry.manufacturerCode,
        image_type: entry.imageType,
        file_version: entry.fileVersion,
        file_size: entry.fileSize,
      });
      if (app.status) app.status.zigbee.ota = st;
    }
    zbota.ieee = null;
    zbota.message = "";
    toast(`Firmware stream started for ${d.name}`);
  } catch (err: any) {
    show(d.ieee, 0, `Not installed: ${err.message}`);
    toast(`Not installed: ${err.message}`);
  } finally {
    zbota.busy = false;
    refresh();
  }
}

/* A file from this computer: unwrapped locally, header sent to /api/zigbee/ota/stream,
 * and 4 KiB-aligned windows pushed on demand into the coordinator's flash ring. */
export async function installFile(d: Device, picked: File) {
  if (zbota.busy) { toast("Another firmware update is starting already"); return; }
  zbota.busy = true;
  clearLocalStream();
  try {
    show(d.ieee, null, `Reading ${picked.name}…`);
    const { file, header } = trimOta(new Uint8Array(await picked.arrayBuffer()));
    const o = d.ota;
    if (o && o.manufacturer_code != null && o.manufacturer_code !== header.manufacturerCode) {
      throw new Error(`the file is for manufacturer 0x${header.manufacturerCode.toString(16)}, the device is 0x${o.manufacturer_code.toString(16)}`);
    }
    if (o && o.image_type != null && o.image_type !== header.imageType) {
      throw new Error(`the file is image type 0x${header.imageType.toString(16)}, the device wants 0x${o.image_type.toString(16)}`);
    }
    show(d.ieee, null, "Starting local firmware stream…");
    const header_b64 = bytesToBase64(file.subarray(0, header.headerLength));
    const st = await post<ZbOtaStatus>("/api/zigbee/ota/stream", { ieee: d.ieee, header_b64 });
    if (app.status) app.status.zigbee.ota = st;

    localStream = { file, ieee: d.ieee, pushing: false };
    if (typeof window !== "undefined") window.addEventListener("beforeunload", onBeforeUnload);

    if (st.need_offset != null && st.need_len != null && st.need_len > 0) {
      show(d.ieee, 0.5, "Buffering opening sectors…");
      await pumpLocalStream(st.need_offset, st.need_len);
    }

    show(d.ieee, 1, `Asking ${d.name} to fetch it…`);
    const notified = await post<ZbOtaStatus>("/api/zigbee/ota/notify", { ieee: d.ieee });
    if (app.status) app.status.zigbee.ota = notified;
    zbota.ieee = null;
    zbota.message = "";
    toast(`Streaming ${picked.name} to ${d.name} — keep this tab open`);
  } catch (err: any) {
    clearLocalStream();
    show(d.ieee, 0, `Not installed: ${err.message}`);
    toast(`Not installed: ${err.message}`);
  } finally {
    zbota.busy = false;
    refresh();
  }
}

export async function askAgain(d: Device) {
  try {
    await post("/api/zigbee/ota/notify", { ieee: d.ieee });
    toast(isSleepy(d) ? `Asked ${d.name} again — press one of its buttons to wake it` : `Asked ${d.name} again`);
  }
  catch (err: any) { toast(err.message); }
  refresh();
}

export async function cancelTarget() {
  const s = app.status?.zigbee.ota;
  if (s?.state === "fetching" || s?.source === "push") {
    await removeImage();
    return;
  }
  try { await post("/api/zigbee/ota/target", { ieee: null }); toast("No device will be given the image"); }
  catch (err: any) { toast(err.message); }
  zbota.ieee = null;
  refresh();
}

export async function askEveryone() {
  try { await post("/api/zigbee/ota/notify", {}); toast("Asked every listening device to check for firmware"); }
  catch (err: any) { toast(err.message); }
  refresh();
}

export async function removeImage() {
  clearLocalStream();
  try { await del("/api/zigbee/ota/image"); toast("Firmware stream cleared"); }
  catch (err: any) { toast(err.message); }
  zbota.ieee = null;
  refresh();
}

/* What status.zigbee.ota says about one device, in words, or null when the
 * active stream has nothing to do with it. */
export function transferText(ieee: string, sleepy = false): { fraction: number | null; text: string; done: boolean } | null {
  const s = app.status?.zigbee.ota;
  if (!s) return null;
  if (s.state === "fetching" && s.target === ieee) {
    return { fraction: null, done: false, text: "Fetching firmware header and opening sectors from server…" };
  }
  if (s.target === ieee && s.error && !s.image) {
    return { fraction: 0, done: true, text: `Download failed: ${s.error}` };
  }
  const t = s.transfer;
  if (t && t.ieee === ieee) {
    const pct = t.size ? Math.floor((100 * t.offset) / t.size) : 0;
    const pushNote = s.source === "push" ? " Keep this tab open until it finishes." : "";
    if (s.state === "serving") {
      const errNote = s.error ? ` (retrying fetch: ${s.error})` : "";
      return { fraction: t.size ? t.offset / t.size : null, text: `Sending ${versionText(t.to_version)} over Zigbee… ${pct} %.${pushNote}${errNote}`, done: false };
    }
    if (s.state === "stalled") return { fraction: t.size ? t.offset / t.size : null, text: `Stalled at ${pct} % — the device has not asked for more in ${Math.floor(t.progress_s_ago / 60)} min.${pushNote}`, done: false };
    if (t.status === 0) {
      if (t.device_version != null && t.device_version >>> 0 === t.to_version >>> 0) {
        return { fraction: 1, text: `Updated: the device now runs ${versionText(t.to_version)}.`, done: true };
      }
      return { fraction: 1, text: `The device has ${versionText(t.to_version)} and restarts onto it. The coordinator asks it again over the next few minutes to confirm.`, done: true };
    }
    if (t.status !== null) return { fraction: 0, text: `The device stopped the update (status 0x${t.status.toString(16).padStart(2, "0")}). Its old firmware keeps running.`, done: true };
  }
  if (s.target === ieee && s.image) {
    const pushNote = s.source === "push" ? " Keep this tab open until the transfer finishes." : "";
    return { fraction: null, done: false, text: sleepy
      ? `Waiting for the remote to ask for ${versionText(s.image.file_version)} — press one of its buttons to wake it. The offer is repeated each time it wakes for ten minutes.${pushNote}`
      : `Waiting for the device to ask for ${versionText(s.image.file_version)}…${pushNote}` };
  }
  return null;
}
