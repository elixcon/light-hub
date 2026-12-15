<script lang="ts">
	/* Pairing a Matter lamp from a code another app gives out. The box finds the
	 * device on the network, pairs it and reads which of its endpoints are lamps;
	 * the steps are polled from /api/matter while it runs, which takes a few
	 * seconds for a Wi-Fi lamp and can take longer for one on Thread. */
	import * as Dialog from "$lib/components/ui/dialog";
	import { Button } from "$lib/components/ui/button";
	import { Input } from "$lib/components/ui/input";
	import { api, post } from "$lib/api.ts";
	import { refresh } from "$lib/state.svelte.ts";
	import { toast } from "$lib/toast.svelte.ts";
	import { plural } from "$lib/format.ts";
	import type { MatterStatus } from "$lib/types.ts";

	let { open = $bindable(false) }: { open?: boolean } = $props();

	let code = $state("");
	let busy = $state(false);
	let step = $state("");
	let error = $state("");

	/* What each step is, in words - `step` is the firmware's name for it. */
	const STEPS: Record<string, string> = {
		find: "Looking for the device on the network",
		ble: "Looking for the device over Bluetooth",
		pase: "Connecting with the code",
		arm: "Connecting with the code",
		csr: "Handing over this box's certificate",
		root: "Handing over this box's certificate",
		noc: "Handing over this box's certificate",
		thread: "Joining this box's Thread network",
		case: "Connecting on this box's own network",
		complete: "Finishing the pairing",
		read: "Finding the lights and switches on it",
	};

	let timer: ReturnType<typeof setTimeout> | undefined;
	function stop() { clearTimeout(timer); timer = undefined; }

	async function poll() {
		try {
			const m = await api<MatterStatus>("/api/matter");
			const p = m.controller?.pairing;
			if (!p || p.state === "running") {
				step = p ? STEPS[p.step] ?? "" : "";
				timer = setTimeout(poll, 1000);
				return;
			}
			busy = false;
			if (p.state === "done") {
				const parts: string[] = [];
				if (p.lamps) parts.push(plural(p.lamps, "lamp"));
				if (p.remotes) parts.push(plural(p.remotes, "remote"));
				toast(`Paired: ${parts.join(", ") || "device"}`);
				code = "";
				open = false;
				refresh();
			} else {
				error = p.error || "Pairing failed";
			}
		} catch (err: any) {
			/* One failed poll is not the pairing failing: keep asking. */
			timer = setTimeout(poll, 2000);
		}
	}

	async function pair() {
		const c = code.trim();
		if (!c || busy) return;
		error = "";
		step = STEPS.find;
		busy = true;
		try {
			await post("/api/matter/lamps/pair", { code: c });
			stop();
			timer = setTimeout(poll, 1000);
		} catch (err: any) {
			busy = false;
			error = err.message;
		}
	}

	$effect(() => { if (!open) stop(); });
</script>

<Dialog.Root {open} onOpenChange={(o) => { if (!busy) open = o; }}>
	<Dialog.Content class="max-h-[90vh] overflow-y-auto">
		<Dialog.Header>
			<Dialog.Title>Add a Matter device</Dialog.Title>
			<Dialog.Description>A factory-new Thread light or remote (such as IKEA KAJPLATS or BILRESA), or a Matter device already in another app.</Dialog.Description>
		</Dialog.Header>
		<ol class="text-muted-foreground list-decimal space-y-1.5 pl-5 text-sm">
			<li><b>Factory-new Thread device:</b> power it on or put it into pairing mode and enter the 11-digit code or <span class="font-mono">MT:…</span> QR code printed on it. Bluetooth is enabled automatically during pairing.</li>
			<li><b>Already in another app:</b> choose <b>Turn On Pairing Mode</b> (or sharing) in that app and enter the temporary code below.</li>
		</ol>
		<form class="flex gap-2" onsubmit={(ev) => { ev.preventDefault(); pair(); }}>
			<Input bind:value={code} placeholder="1234-567-8901 or MT:…" autocomplete="off" disabled={busy} class="font-mono" />
			<Button type="submit" disabled={busy || !code.trim()}>{busy ? "Pairing…" : "Pair"}</Button>
		</form>
		{#if busy}
			<p class="text-sm">{step || "Pairing…"}</p>
		{/if}
		{#if error}
			<p class="text-destructive text-sm">{error}</p>
		{/if}
		<p class="text-muted-foreground text-xs">
			Lights appear on the Lights page for rooms, curves and buttons; switches appear on Remotes.
			Its certificate is not checked.
		</p>
		<Dialog.Footer>
			<Button variant="ghost" disabled={busy} onclick={() => (open = false)}>Close</Button>
		</Dialog.Footer>
	</Dialog.Content>
</Dialog.Root>
