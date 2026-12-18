/* A firmware file from this computer on its way to a device, Zigbee or Thread:
 * kept in memory here and pushed into the coordinator's buffer in the slices its
 * status asks for with `need_offset` / `need_len`, until it is done or cancelled. */
import { toast } from "./toast.svelte.ts";
import { api } from "./api.ts";

interface PushStatus {
  state: string;
  source?: "url" | "push" | null;
  need_offset?: number | null;
  need_len?: number | null;
}

const over = (s: PushStatus) => s.source !== "push" || ["idle", "applying", "finished", "failed"].includes(s.state);

/* `chunkPath` takes the slices and answers with the status, which `get` and `set`
 * read and replace on the page. */
export function createPushStream<T extends PushStatus>(chunkPath: string, get: () => T | null | undefined, set: (next: T) => void) {
  let stream: { file: Uint8Array; pushing: boolean } | null = null;

  function onBeforeUnload(ev: BeforeUnloadEvent) {
    ev.preventDefault();
    ev.returnValue = "";
  }

  function clear() {
    if (!stream) return;
    stream = null;
    window.removeEventListener("beforeunload", onBeforeUnload);
  }

  /* `file` is sent from now on, whenever a status asks for a piece of it. */
  function start(file: Uint8Array) {
    stream = { file, pushing: false };
    window.addEventListener("beforeunload", onBeforeUnload);
  }

  async function pump(off: number, len: number) {
    const s = stream;
    if (!s || s.pushing) return;
    s.pushing = true;
    try {
      while (stream === s && len > 0 && off < s.file.byteLength) {
        const next = await api<T>(`${chunkPath}?offset=${off}`, {
          method: "POST",
          headers: { "Content-Type": "application/octet-stream" },
          body: s.file.subarray(off, Math.min(off + len, s.file.byteLength)) as BodyInit,
        });
        set(next);
        if (over(next)) { clear(); break; }
        if (next.need_offset == null || !next.need_len || next.need_offset === off) break;
        off = next.need_offset;
        len = next.need_len;
      }
    } catch (err: any) {
      /* Transient network hiccup: the next state poll will see need_offset and retry. */
      if (stream === s && get()?.source !== "push") clear();
      if (err?.message && !stream) toast(err.message);
    } finally {
      s.pushing = false;
    }
  }

  /* On every poll, so the buffer stays fed while the device downloads. */
  function sync(s: T | null | undefined) {
    if (!stream) return;
    if (!s || over(s)) { clear(); return; }
    if (s.need_offset != null && s.need_len) pump(s.need_offset, s.need_len);
  }

  return { start, clear, pump, sync };
}
