<script lang="ts">
	/* An effect the light runs by itself over its colours: a rainbow round a
	 * ring, a candle, an aurora. One tap starts it, None ends it, and the speed
	 * goes to the light as it moves. The light is the record: what it reports
	 * comes back in the poll, and the page's own choice is shown until then. */
	import * as Card from "$lib/components/ui/card";
	import { Button } from "$lib/components/ui/button";
	import { patch } from "$lib/api.ts";
	import { sendThrottled, sendCommand, schedule, refresh } from "$lib/state.svelte.ts";
	import { toast } from "$lib/toast.svelte.ts";
	import { effectLabel, EFFECT_SPEED_DEFAULT } from "$lib/effects.ts";
	import type { EffectName, Endpoint } from "$lib/types.ts";

	/* `bare`: no card of its own, inside the node page's "Try it". `strip`: a strip
	 * wired to this board, whose rainbow can show a part of the wheel at a time. */
	let { ieee, ep, e, bare = false, strip = null }:
		{ ieee: string; ep: number; e: Endpoint; bare?: boolean; strip?: { id: number; rainbow: number } | null } = $props();

	const path = $derived(`/api/devices/${ieee}/ep/${ep}/effect`);
	const offered = $derived(e.effects ?? []);
	const local = $state({ chosen: null as EffectName | "none" | null, speed: null as number | null });
	const reported = $derived(e.effect ?? null);
	const active = $derived(local.chosen ?? reported?.name ?? "none");
	const speed = $derived(local.speed ?? (reported && reported.name !== "none" ? reported.speed : EFFECT_SPEED_DEFAULT));
	const taken = $derived(local.chosen ? null : reported?.state ?? null);

	let release: ReturnType<typeof setTimeout> | undefined;
	/* From the next polls on, the light's word counts again. A speed picked while
	 * nothing runs is kept for the effect started next. */
	function settle() {
		schedule(900);
		clearTimeout(release);
		release = setTimeout(() => {
			local.chosen = null;
			if (active !== "none") local.speed = null;
		}, 3000);
	}
	function choose(name: EffectName | "none") {
		local.chosen = name;
		const body = name === "none" ? { effect: "none" } : { effect: name, speed };
		sendCommand(path, body).catch((err) => toast(err.message)).finally(settle);
	}
	function move(v: number) {
		local.speed = v;
		if (active !== "none") sendThrottled(path, { effect: active, speed: v }, 300);
	}

	/* A setting of the strip and stored with it, so sent once, when the slider is let go. */
	let part = $state<number | null>(null);
	const shownPart = $derived(part ?? strip?.rainbow ?? 100);
	async function savePart(v: number) {
		if (!strip) return;
		part = v;
		try {
			await sendCommand(`/api/lights/${strip.id}`, { rainbow_pct: v }, patch);
			await refresh();
		} catch (err: any) { toast(err.message); }
		if (part === v) part = null;
	}
</script>

{#snippet body()}
	<div class="flex flex-wrap gap-2" role="group" aria-label="Effect">
		<Button variant={active === "none" ? "secondary" : "outline"} size="sm" aria-pressed={active === "none"} onclick={() => choose("none")}>None</Button>
		{#each offered as fx (fx)}
			<Button variant={active === fx ? "secondary" : "outline"} size="sm" aria-pressed={active === fx} onclick={() => choose(fx)}>{effectLabel(fx, offered)}</Button>
		{/each}
	</div>
	<div>
		<input type="range" min="0" max="255" step="1" value={speed} class="accent-curve w-full" aria-label="Speed of the effect"
			oninput={(ev) => move(Number(ev.currentTarget.value))} onchange={settle} />
		<div class="text-muted-foreground flex justify-between text-xs"><span>Slow</span><span>Speed</span><span>Fast</span></div>
	</div>
	{#if strip && active === "rainbow"}
		<div>
			<div class="mb-1 flex justify-between text-sm"><span>Rainbow shown at once</span><span class="text-muted-foreground tabular-nums">{shownPart} %</span></div>
			<input type="range" min="1" max="100" step="1" value={shownPart} class="accent-curve w-full" aria-label="How much of the rainbow shows at once, per cent"
				oninput={(ev) => (part = Number(ev.currentTarget.value))} onchange={(ev) => savePart(Number(ev.currentTarget.value))} />
			<p class="text-muted-foreground text-xs">Lower it where the LEDs sit so close that their colours blend to white. All colours still come round.</p>
		</div>
	{/if}
	{#if taken === "not_taken" && reported?.name === "none"}
		<p class="text-destructive text-xs">This lamp was told to end its effect and still reports one.</p>
	{:else if taken === "not_taken" && reported}
		<p class="text-destructive text-xs">This lamp was sent {effectLabel(reported.name, offered)} and reports another effect or none: it does not run that one.</p>
	{:else if taken === "pending"}
		<p class="text-muted-foreground text-xs">{reported?.name === "none" ? "Ending the effect" : "Sent"} - waiting for the lamp to say it has.</p>
	{/if}
{/snippet}

{#if bare}
	<div class="mt-4 flex flex-col gap-3">
		<span class="text-sm font-medium">Effect</span>
		{@render body()}
	</div>
{:else}
	<Card.Root class="mt-4">
		<Card.Header>
			<Card.Title>Effect</Card.Title>
			<Card.Description>Runs by itself over the light's colours and brightness, which go on as before: a colour or warmth sent while it runs becomes its colour. Switching off pauses it.</Card.Description>
		</Card.Header>
		<Card.Content class="flex flex-col gap-4">
			{@render body()}
		</Card.Content>
	</Card.Root>
{/if}
