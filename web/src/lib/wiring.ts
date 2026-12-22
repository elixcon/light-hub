import type { Device } from "./types.ts";

/* The pins a wired light's type uses, as "GPIO 4 + 5", or null while one of them is
 * still to be chosen. By the type, since a light that was another keeps its old pins. */
export function lightPins(d: Pick<Device, "kind" | "gpio" | "gpio_warm" | "gpio_neutral">): string | null {
  const pins = d.kind === "cwnwww" ? [d.gpio, d.gpio_neutral, d.gpio_warm] : d.kind === "cwww" ? [d.gpio, d.gpio_warm] : [d.gpio];
  return pins.every((p) => p != null) ? `GPIO ${pins.join(" + ")}` : null;
}
export const noPins = (d: Pick<Device, "kind">) => (d.kind === "cwww" || d.kind === "cwnwww" ? "pins not chosen yet" : "no pin yet");
