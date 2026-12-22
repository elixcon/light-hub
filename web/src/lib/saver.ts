/* A save that waits a moment, so that a drag is stored once and not at every
 * step. Pure, so `npm test` runs it without a browser.
 *
 * What is saved, and for which light or room, is the caller's to fix when the
 * edit is made: by the time the wait is over the page may show another one. And
 * an edit must not be lost to leaving the page inside the wait, so whoever owns
 * a saver calls flush() then. */
export interface Saver {
  /** Runs `save` after the wait, instead of one still waiting for the same `of`. */
  put(of: string, save: () => unknown, delay?: number): void;
  /** Runs what is waiting, now. */
  flush(): void;
}

export function saver(wait: number): Saver {
  let timer: ReturnType<typeof setTimeout> | undefined;
  let waiting: { of: string; save: () => unknown } | null = null;
  const flush = () => {
    clearTimeout(timer);
    const w = waiting;
    waiting = null;
    w?.save();
  };
  return {
    flush,
    put(of, save, delay = wait) {
      if (waiting && waiting.of !== of) flush();
      clearTimeout(timer);
      waiting = { of, save };
      timer = setTimeout(flush, delay);
    },
  };
}
