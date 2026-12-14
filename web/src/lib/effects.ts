/* Effects (main/gradient.h): their names on the page, and the speed steps a
 * button rule keeps. */
import type { EffectName } from "./types.ts";

export const EFFECT_LABEL: Record<EffectName, string> = {
  rainbow: "Rainbow", aurora: "Aurora", candle: "Candle", fireplace: "Fireplace", sparkle: "Sparkle",
  opal: "Opal", glisten: "Glisten", underwater: "Underwater", cosmos: "Cosmos", sunbeam: "Sunbeam", enchant: "Enchant",
};
export const EFFECTS = Object.keys(EFFECT_LABEL) as EffectName[];

/* ZBC_EFFECT_SPEED_DEFAULT. */
export const EFFECT_SPEED_DEFAULT = 128;

/* A Hue lamp calls the rainbow Prism; one that offers Hue's own effects is one. */
export const effectLabel = (name: EffectName | "none", offered: EffectName[] = []) =>
  name === "none" ? "None" : name === "rainbow" && offered.includes("opal") ? "Prism" : EFFECT_LABEL[name] ?? name;

/* A rule's speed as the hub keeps it: sixteen steps of 17, rounded down
 * (button_db.h, zbc_act_effect_arg). */
export const ruleSpeed = (speed: number) => Math.max(0, Math.min(255, Math.floor(speed / 17) * 17));

/* The effects any of these endpoints offers, in the hub's order. */
export function effectsOffered(lists: (EffectName[] | undefined)[]): EffectName[] {
  const any = new Set(lists.flatMap((l) => l ?? []));
  return EFFECTS.filter((e) => any.has(e));
}
