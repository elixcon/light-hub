/* The page's commands to the coordinator: one on the wire at a time, and of a
 * slider only the newest value waiting behind it. Pure, so `npm test` runs it
 * without a browser; state.svelte.ts gives it the request to make.
 *
 * Two fetches issued close together can reach the coordinator in either order -
 * different sockets, and nothing promises the order they are serviced in. A
 * level arriving after an off turns the lamp straight back on, so the order the
 * user meant has to be the order the coordinator sees.
 *
 * A coordinator that takes a second to answer is still sent a value every 120 ms
 * by a drag. Queued one after the other, the lamp would go on following the
 * finger long after it was lifted, and an off would wait behind all of them. */
type Post = (path: string, payload: unknown) => Promise<unknown>;

interface Command {
  path: string;
  payload: unknown;
  slider: boolean;
  done: (answer: unknown) => void;
  failed: (err: any) => void;
}

export function commandQueue(post: Post) {
  let waiting: Command[] = [];
  let busy = false;
  /* One throttle per path: a shared timer would let a move on any slider cancel
   * the trailing send of every other, losing the value one finger stopped on. */
  const throttles = new Map<string, { at: number; timer?: ReturnType<typeof setTimeout> }>();

  async function run() {
    if (busy) return;
    busy = true;
    for (let c = waiting.shift(); c; c = waiting.shift()) {
      /* A failure is the caller's to report; the next command goes out all the same. */
      try { c.done(await post(c.path, c.payload)); } catch (err) { c.failed(err); }
    }
    busy = false;
  }
  function dropSlider(path?: string) {
    for (const [p, t] of throttles) {
      if (path !== undefined && p !== path) continue;
      clearTimeout(t.timer);
      t.timer = undefined;
    }
    waiting = waiting.filter((c) => !c.slider || (path !== undefined && c.path !== path));
  }
  /* Newer than whatever a slider of the same path has left, so that goes. A
   * slider's own next value queues at the end too, not in the old one's place: a
   * command given in between was meant to come first. */
  function queue(path: string, payload: unknown, slider: boolean): Promise<unknown> {
    dropSlider(path);
    return new Promise((done, failed) => {
      waiting.push({ path, payload, slider, done, failed });
      run();
    });
  }

  return {
    /** A command of its own. */
    send: (path: string, payload: unknown) => queue(path, payload, false),
    /** A slider's value: at most one every `every` ms, and always the one the finger stopped on. */
    slide(path: string, payload: unknown, every: number, failed: (err: any) => void) {
      const now = Date.now();
      const t = throttles.get(path) ?? { at: -Infinity };
      throttles.set(path, t);
      clearTimeout(t.timer);
      if (now - t.at > every) {
        t.at = now;
        queue(path, payload, true).catch(failed);
      } else {
        t.timer = setTimeout(() => {
          t.at = Date.now();
          queue(path, payload, true).catch(() => {});
        }, every);
      }
    },
    /** Whether a slider's value for this path is still to be sent. */
    sliding: (path: string) =>
      throttles.get(path)?.timer !== undefined || waiting.some((c) => c.slider && c.path === path),
    /** Drops every slider value not sent yet. */
    cancelSliders: () => dropSlider(),
  };
}
