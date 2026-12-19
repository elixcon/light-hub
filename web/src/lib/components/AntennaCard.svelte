<script lang="ts">
	/* The antenna switch of a board that has one, on the hub's Wi-Fi page, in its
	 * setup portal and on a node's page. It takes effect at once and is kept, so
	 * the one firmware does for every board. Nothing from firmware without it.
	 *
	 * The card is there from the start, locked until the value is known: the answer
	 * waits behind the page's Wi-Fi scan, and a card that came with it moved the
	 * buttons below. Locked too while a choice is saved, or a request that was held
	 * up would overtake a later choice and undo it. */
	import * as Card from "$lib/components/ui/card";
	import { Label } from "$lib/components/ui/label";
	import { api, post } from "$lib/api.ts";
	import { toast } from "$lib/toast.svelte.ts";
	import type { Antenna, Settings } from "$lib/types.ts";

	let antenna = $state<Antenna | null>(null);
	let absent = $state(false);
	let saving = $state(false);
	let timer: ReturnType<typeof setTimeout> | undefined;
	let closed = false;

	function load() {
		api<Settings>("/api/settings")
			.then((cfg) => { antenna = cfg.antenna ?? null; absent = !cfg.antenna; })
			.catch(() => { if (!closed) timer = setTimeout(load, 3000); });
	}
	$effect(() => { load(); return () => { closed = true; clearTimeout(timer); }; });

	async function save(next: Antenna) {
		saving = true;
		try {
			await post("/api/settings", { antenna: next });
			antenna = next;
			toast(next === "none" ? "The antenna switch is left alone" : "The antenna switch is on");
		} catch (err: any) {
			/* Refused, or the answer was lost and it may be stored: ask. */
			toast(err.message);
			antenna = null;
			load();
		} finally { saving = false; }
	}
</script>

{#if !absent}
	<Card.Root class="mt-4">
		<Card.Header>
			<Card.Title>Antenna switch</Card.Title>
			<Card.Description>For a Seeed XIAO ESP32-C6. Its antennas are behind a switch that has no power until it is set here, and Wi-Fi and Zigbee are much weaker without it. Leave other boards at None.</Card.Description>
		</Card.Header>
		<Card.Content>
			<Label for="antenna" class="mb-2 block">Board</Label>
			<select id="antenna" class="sel w-full disabled:opacity-60" value={antenna ?? ""} disabled={saving || !antenna} onchange={(e) => save(e.currentTarget.value as Antenna)}>
				{#if !antenna}<option value="">Reading…</option>{/if}
				<option value="none">None</option>
				<option value="xiao">Seeed XIAO ESP32-C6, the antenna on the board</option>
				<option value="xiao_external">Seeed XIAO ESP32-C6, an antenna on its socket</option>
			</select>
			<div class="text-muted-foreground mt-2 text-xs">It uses GPIO 3 and 14, which then cannot be a light, a button or the overheat sensor. Choose the socket only with an antenna plugged in.</div>
		</Card.Content>
	</Card.Root>
{/if}
