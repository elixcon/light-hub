<script lang="ts">
	/* Matching an RGBW strip's red, green and blue to its white LED, by eye. While
	 * comparing, the first half of the strip shows the white LED alone and the
	 * rest the same white made of red, green and blue; the sliders move the
	 * second half until the two look alike. The white mixes and every colour are
	 * worked out from the result. The strip ends a comparison by itself after five
	 * minutes, or on any command to the light; leaving the page ends it too. */
	import { onDestroy } from "svelte";
	import * as Card from "$lib/components/ui/card";
	import { Button } from "$lib/components/ui/button";
	import { patch } from "$lib/api.ts";
	import { sendCommand, sendThrottled, dropThrottled, refresh } from "$lib/state.svelte.ts";
	import { toast } from "$lib/toast.svelte.ts";

	type Gains = { red: number; green: number; blue: number };
	let { id, cal }: { id: number; cal: Gains | undefined } = $props();

	const CHANNELS: [keyof Gains, string][] = [["red", "Red"], ["green", "Green"], ["blue", "Blue"]];
	/* The page's own values from the first move until they are saved or dropped;
	 * the stored ones before that, as each poll brings them. */
	let edit = $state<Gains | null>(null);
	let comparing = $state(false);
	let saving = $state(false);
	const shown = $derived<Gains>(edit ?? { red: cal?.red ?? 100, green: cal?.green ?? 100, blue: cal?.blue ?? 100 });
	const path = $derived(`/api/lights/${id}/compare`);

	/* Everything here goes through the page's one queue: a slider's value still
	 * waiting would otherwise start the comparison again after it was ended. */
	async function start() {
		const g = { ...shown };
		try { await sendCommand(path, g); edit = g; comparing = true; }
		catch (err: any) { toast(err.message); }
	}
	function move(ch: keyof Gains, v: number) {
		edit = { ...shown, [ch]: v };
		if (comparing && !saving) sendThrottled(path, edit, 200);
	}
	function reset() {
		edit = { red: 100, green: 100, blue: 100 };
		if (comparing && !saving) sendThrottled(path, edit, 0);
	}
	/* Storing the calibration reloads the strip, which ends the comparison. */
	async function save() {
		saving = true;
		dropThrottled(path);
		try {
			await sendCommand(`/api/lights/${id}`, { calibration: shown }, patch);
			comparing = false;
			await refresh();
			edit = null;
		} catch (err: any) { toast(err.message); }
		finally { saving = false; }
	}
	async function cancel() {
		comparing = false;
		edit = null;
		try { await sendCommand(path, { off: true }); } catch (err: any) { toast(err.message); }
	}
	onDestroy(() => { if (comparing) sendCommand(path, { off: true }).catch(() => {}); });
</script>

<Card.Root class="mt-4">
	<Card.Header>
		<Card.Title>Calibration</Card.Title>
		<Card.Description>How strong the strip's red, green and blue are against its white LED. LEDs vary from batch to batch, and every white this strip mixes, and every colour, is worked out from these.</Card.Description>
	</Card.Header>
	<Card.Content class="flex flex-col gap-4">
		{#each CHANNELS as [ch, label] (ch)}
			<div>
				<div class="mb-1 flex justify-between text-sm"><span>{label}</span><span class="text-muted-foreground tabular-nums">{shown[ch]} %</span></div>
				<input type="range" min="50" max="200" step="1" value={shown[ch]} class="accent-curve w-full" aria-label="{label}, per cent"
					oninput={(ev) => move(ch, Number(ev.currentTarget.value))} />
			</div>
		{/each}
		<div class="flex flex-wrap gap-2">
			{#if comparing}
				<Button size="sm" disabled={saving} onclick={save}>Save</Button>
				<Button variant="outline" size="sm" disabled={saving} onclick={cancel}>Cancel</Button>
			{:else}
				<Button variant="secondary" size="sm" onclick={start}>Compare</Button>
				{#if edit}
					<Button variant="outline" size="sm" disabled={saving} onclick={save}>Save</Button>
					<Button variant="ghost" size="sm" onclick={() => (edit = null)}>Undo</Button>
				{/if}
			{/if}
			<Button variant="ghost" size="sm" class="ml-auto" onclick={reset}>Reset to 100 %</Button>
		</div>
		<div class="text-muted-foreground text-xs">
			{#if comparing}
				The first half of the strip is its white LED, the rest the same white from red, green and blue. Move the sliders until the two halves look alike: where the second half looks too pink, lower Red or raise Green, and the same for the others. If it looks dimmer, raise all three. Ends by itself after five minutes.
			{:else}
				Compare shows the strip's white LED beside the same white made of red, green and blue, whatever the strip shows now.
			{/if}
		</div>
	</Card.Content>
</Card.Root>
