/* Updating a local Matter-over-Thread device: query CSA MainNet DCL via the
 * hub and hand the image URL (or a local .ota file pushed in slices) to the
 * coordinator, which serves it over Matter OTA Provider + BDX through the
 * shared 16 KiB RAM ring buffer. */
import { toast } from "./toast.svelte.ts";
import { app, data, refresh, setStatusHook } from "./state.svelte.ts";
import { post, del } from "./api.ts";
import { createPushStream } from "./pushstream.ts";
import { restsForThreadUpdate } from "./poll.ts";
import { sleep } from "./utils.ts";
import { WAKE_WAIT_MS, askedSince, bytesToBase64 } from "./zbota.ts";
import { matterVersionText, parseMatterOtaFile } from "./threadota.ts";
import type { Device, ThreadOtaCandidate, ThreadOtaStatus } from "./types.ts";

export const threadota = $state({
  busy: false,
  nodeId: null as string | null,
  fraction: null as number | null,
  message: "",
  asking: null as string | null,
});

const setOta = (next: ThreadOtaStatus) => { if (app.status?.thread) app.status.thread.ota = next; };

const push = createPushStream<ThreadOtaStatus>("/api/thread/ota/chunk", () => app.status?.thread?.ota, setOta);

setStatusHook((s) => push.sync(s.thread?.ota));

export type ThreadUpdateCheck =
  | { kind: "unknown" }
  | { kind: "no_answer" }
  | { kind: "unsupported" }
  | { kind: "current" }
  | { kind: "available"; candidate: ThreadOtaCandidate };

export async function askThreadDevice(d: Device): Promise<{ device: Device; answered: boolean }> {
  const nodeId = d.node_id;
  if (!nodeId) throw new Error("missing Matter node id");
  const askedAt = Date.now();
  await post("/api/thread/ota/ask", { node_id: nodeId });
  const sleepy = !!d.icd;
  if (sleepy) threadota.asking = nodeId;
  try {
    const until = askedAt + (sleepy ? WAKE_WAIT_MS : 15_000);
    while (Date.now() < until) {
      await sleep(1500);
      await refresh();
      const now = data.devices.find((x) => x.node_id === nodeId);
      if (now && askedSince(now.ota?.read_s_ago, askedAt, Date.now())) {
        return { device: now, answered: true };
      }
    }
  } finally {
    if (threadota.asking === nodeId) threadota.asking = null;
  }
  return { device: data.devices.find((x) => x.node_id === nodeId) ?? d, answered: false };
}

export async function checkThreadUpdate(device: Device): Promise<ThreadUpdateCheck> {
  const nodeId = device.node_id;
  if (!nodeId) throw new Error("missing Matter node id");
  /* Always refresh a mains-powered Thread device before checking DCL; for a
   * sleepy ICD, only wait on a button press when its version is not yet known. */
  let d = device;
  let answered = false;
  if (!device.icd || device.ota?.software_version == null) {
    const res = await askThreadDevice(device);
    d = res.device;
    answered = res.answered;
  }
  const o = d.ota;
  if (o?.has_requestor === false) return { kind: "unsupported" };
  if (!o || o.software_version == null) {
    return { kind: !answered && d.icd ? "no_answer" : "unknown" };
  }

  setOta(await post<ThreadOtaStatus>("/api/thread/ota/check", { node_id: nodeId }));

  const until = Date.now() + 30_000;
  while (Date.now() < until) {
    const chk = app.status?.thread?.ota?.check;
    if (chk && chk.node_id === nodeId && chk.state !== "checking") {
      if (chk.state === "error") throw new Error(chk.error || "CSA DCL check failed");
      if (chk.available && chk.candidate) return { kind: "available", candidate: chk.candidate };
      return { kind: "current" };
    }
    await sleep(1000);
    await refresh();
  }
  throw new Error("CSA DCL check timed out");
}

const show = (nodeId: string, fraction: number | null, message: string) => {
  threadota.nodeId = nodeId;
  threadota.fraction = fraction;
  threadota.message = message;
};

function alreadyStreamingUrl(c: { vendor_id: number; product_id: number; software_version: number }): boolean {
  const s = app.status?.thread?.ota;
  const img = s?.image;
  return s?.source === "url" && !!img && img.vendor_id === c.vendor_id &&
    img.product_id === c.product_id && img.software_version >>> 0 === c.software_version >>> 0;
}

export async function installThreadCandidate(d: Device, cand: ThreadOtaCandidate) {
  const nodeId = d.node_id;
  if (!nodeId) return;
  if (threadota.busy) { toast("Another Thread firmware update is starting already"); return; }
  threadota.busy = true;
  push.clear();
  try {
    if (alreadyStreamingUrl(cand)) {
      show(nodeId, null, `Asking ${d.name} to fetch it…`);
      setOta(await post<ThreadOtaStatus>("/api/thread/ota/notify", { node_id: nodeId }));
    } else {
      show(nodeId, null, `Starting stream of ${matterVersionText(cand.software_version, cand.software_version_string)}…`);
      setOta(await post<ThreadOtaStatus>("/api/thread/ota/url", {
        node_id: nodeId,
        url: cand.ota_url,
        vendor_id: cand.vendor_id,
        product_id: cand.product_id,
        software_version: cand.software_version,
        file_size: cand.file_size,
      }));
    }
    threadota.nodeId = null;
    threadota.message = "";
    toast(`Firmware stream started for ${d.name}`);
  } catch (err: any) {
    show(nodeId, 0, `Not installed: ${err.message}`);
    toast(`Not installed: ${err.message}`);
  } finally {
    threadota.busy = false;
    refresh();
  }
}

export async function installThreadFile(d: Device, picked: File) {
  const nodeId = d.node_id;
  if (!nodeId) return;
  if (threadota.busy) { toast("Another Thread firmware update is starting already"); return; }
  threadota.busy = true;
  push.clear();
  try {
    show(nodeId, null, `Reading ${picked.name}…`);
    const file = new Uint8Array(await picked.arrayBuffer());
    const header = parseMatterOtaFile(file);
    if (d.vendor_id != null && d.vendor_id !== 0 && d.vendor_id !== header.vendorId) {
      throw new Error(`the file is for vendor 0x${header.vendorId.toString(16)}, the device is 0x${d.vendor_id.toString(16)}`);
    }
    if (d.product_id != null && d.product_id !== 0 && d.product_id !== header.productId) {
      throw new Error(`the file is for product 0x${header.productId.toString(16)}, the device is 0x${d.product_id.toString(16)}`);
    }
    const cur = d.ota?.software_version;
    if (cur != null && header.softwareVersion >>> 0 <= cur >>> 0) {
      throw new Error(`the file (${matterVersionText(header.softwareVersion, header.softwareVersionString)}) is not newer than what the device runs`);
    }
    show(nodeId, null, "Starting local firmware stream…");
    const header_b64 = bytesToBase64(file.subarray(0, header.headerSize));
    const st = await post<ThreadOtaStatus>("/api/thread/ota/stream", { node_id: nodeId, header_b64 });
    setOta(st);
    push.start(file);

    if (st.need_offset != null && st.need_len) {
      show(nodeId, 0.5, "Sending the start of the file…");
      await push.pump(st.need_offset, st.need_len);
    }

    show(nodeId, 1, `Asking ${d.name} to fetch it…`);
    setOta(await post<ThreadOtaStatus>("/api/thread/ota/notify", { node_id: nodeId }));
    threadota.nodeId = null;
    threadota.message = "";
    toast(`Streaming ${picked.name} to ${d.name} — keep this tab open`);
  } catch (err: any) {
    push.clear();
    show(nodeId, 0, `Not installed: ${err.message}`);
    toast(`Not installed: ${err.message}`);
  } finally {
    threadota.busy = false;
    refresh();
  }
}

export async function askThreadAgain(d: Device) {
  if (!d.node_id) return;
  try {
    await post("/api/thread/ota/notify", { node_id: d.node_id });
    toast(d.icd ? `Asked ${d.name} again — press one of its buttons to wake it` : `Asked ${d.name} again`);
  } catch (err: any) {
    toast(err.message);
  }
  refresh();
}

export async function cancelThreadTarget() {
  const s = app.status?.thread?.ota;
  if (s?.state === "fetching" || s?.source === "push") {
    await removeThreadImage();
    return;
  }
  try {
    await post("/api/thread/ota/target", { node_id: null });
    toast("No Thread device will be given the image");
  } catch (err: any) {
    toast(err.message);
  }
  threadota.nodeId = null;
  refresh();
}

export async function removeThreadImage() {
  push.clear();
  try {
    await del("/api/thread/ota/image");
    toast("Thread firmware stream cleared");
  } catch (err: any) {
    toast(err.message);
  }
  threadota.nodeId = null;
  refresh();
}

export function threadTransferText(nodeId: string, sleepy = false): { fraction: number | null; text: string; done: boolean } | null {
  const s = app.status?.thread?.ota;
  if (!s) return null;
  if (s.state === "fetching" && s.target === nodeId) {
    return { fraction: null, done: false, text: "Fetching the start of the firmware from the server…" };
  }
  if (s.target === nodeId && s.error && !s.image) {
    return { fraction: 0, done: true, text: `Download failed: ${s.error}` };
  }
  const t = s.transfer;
  if (t && t.node_id === nodeId) {
    const pct = t.size ? Math.floor((100 * t.offset) / t.size) : 0;
    const ver = matterVersionText(t.to_version, t.to_version_string);
    const pushNote = s.source === "push" ? " Keep this tab open until the download finishes." : "";
    if (s.state === "serving") {
      const errNote = s.error ? ` (retrying fetch: ${s.error})` : "";
      const restNote = restsForThreadUpdate(s) ? " Reload the page to see how far it is." : "";
      return { fraction: t.size ? t.offset / t.size : null, text: `Sending ${ver} over Thread… ${pct} %.${pushNote}${restNote}${errNote}`, done: false };
    }
    if (s.state === "stalled") {
      return { fraction: t.size ? t.offset / t.size : null, text: `Stalled at ${pct} % — the device has not asked for more in ${Math.floor(t.progress_s_ago / 60)} min.${pushNote}`, done: false };
    }
    if (s.state === "applying") {
      return { fraction: null, text: `Downloaded ${ver} — the device is verifying and restarting onto it.`, done: false };
    }
    if (s.state === "finished" || t.status === 0) {
      return { fraction: 1, text: `Updated: the device now runs ${ver}.`, done: true };
    }
    if (s.state === "failed" || t.status !== null) {
      return { fraction: 0, text: s.error ? `Update stopped: ${s.error}. Its old firmware keeps running.` : "The device stopped the update. Its old firmware keeps running.", done: true };
    }
  }
  if (s.target === nodeId && s.image) {
    const ver = matterVersionText(s.image.software_version, s.image.software_version_string);
    const pushNote = s.source === "push" ? " Keep this tab open until the download finishes." : "";
    return {
      fraction: null,
      done: false,
      text: sleepy
        ? `Waiting for the remote to ask for ${ver} — press one of its buttons to wake it. The offer is repeated each time it wakes for ten minutes.${pushNote}`
        : `Waiting for the device to ask for ${ver}…${pushNote}`,
    };
  }
  return null;
}
