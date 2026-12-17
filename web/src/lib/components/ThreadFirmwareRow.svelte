<script lang="ts">
	/* A local Thread Matter device's firmware: what it runs, whether the CSA
	 * MainNet DCL has something newer, and the update on its way. */
	import { Button } from "$lib/components/ui/button";
	import { Progress } from "$lib/components/ui/progress";
	import { app } from "$lib/state.svelte.ts";
	import { kb } from "$lib/zbota.ts";
	import { hex4 } from "$lib/format.ts";
	import { matterVersionText } from "$lib/threadota.ts";
	import { threadota, checkThreadUpdate, installThreadCandidate, installThreadFile, askThreadAgain,
		cancelThreadTarget, threadTransferText, type ThreadUpdateCheck } from "$lib/threadota.svelte.ts";
	import type { Device } from "$lib/types.ts";

	let { device }: { device: Device } = $props();

	const o = $derived(device.ota ?? null);
	const nodeId = $derived(device.node_id ?? "");
	const status = $derived(app.status?.thread?.ota ?? null);
	const known = $derived(!!o && o.software_version != null);
	const sleepy = $derived(!!device.icd);
	const remote = $derived(nodeId ? threadTransferText(nodeId, sleepy) : null);
	const waking = $derived(!!nodeId && threadota.asking === nodeId);
	const local = $derived(!!nodeId && threadota.nodeId === nodeId && threadota.message ? threadota : null);

	let check = $state<ThreadUpdateCheck | null>(null);
	let checking = $state(false);
	let checkError = $state("");
	let fileInput = $state<HTMLInputElement>();

	async function runCheck() {
		checking = true;
		checkError = "";
		try { check = await checkThreadUpdate(device); }
		catch (err: any) { checkError = err.message; check = null; }
		checking = false;
	}
	function pickFile() {
		const f = fileInput?.files?.[0];
		if (fileInput) fileInput.value = "";
		if (f) installThreadFile(device, f);
	}
</script>

{#snippet wake()}
	<div class="bg-muted h-2 w-full overflow-hidden rounded-full"><div class="bg-primary h-full w-1/3 animate-pulse rounded-full"></div></div>
	<p class="text-xs">Press one of its buttons now to wake it — it does whatever that button is set up to do.</p>
{/snippet}

{#if o && nodeId}
	<div class="flex flex-col gap-2 text-sm">
		<div>
			<span class="text-muted-foreground">Firmware</span>
			<span class="ml-2 font-mono text-xs">{matterVersionText(o.software_version, o.software_version_string)}</span>
			{#if device.vendor_id && device.product_id}
				<span class="text-muted-foreground ml-1 text-xs">· vendor {hex4(device.vendor_id)}, product {hex4(device.product_id)}</span>
			{/if}
		</div>

		{#if o.has_requestor === false || check?.kind === "unsupported"}
			<p class="text-muted-foreground text-xs">This device does not advertise the Matter OTA Software Update Requestor cluster.</p>
		{:else if !known}
			{#if waking}
				{@render wake()}
			{:else if check?.kind === "no_answer"}
				<p class="text-muted-foreground text-xs">It did not answer. Press <em>Ask it</em> and then one of its buttons again.</p>
			{:else if sleepy}
				<p class="text-muted-foreground text-xs">It has not reported its firmware version since the hub started. Press <em>Ask it</em>, then one of its buttons to wake it.</p>
			{:else if check?.kind === "unknown"}
				<p class="text-muted-foreground text-xs">It did not answer. Make sure the device is powered and reachable on Thread.</p>
			{:else}
				<p class="text-muted-foreground text-xs">It has not reported its firmware version yet.</p>
			{/if}
			{#if checkError}<p class="text-destructive text-xs">{checkError}</p>{/if}
			<div><Button variant="outline" size="sm" disabled={checking} onclick={runCheck}>{checking ? "Asking…" : sleepy ? "Ask it" : "Check for updates"}</Button></div>
		{:else}
			{#if remote && !(local && threadota.busy)}
				{#if remote.fraction === null}
					<div class="bg-muted h-2 w-full overflow-hidden rounded-full"><div class="bg-primary h-full w-1/3 animate-pulse rounded-full"></div></div>
				{:else if !remote.done}
					<Progress value={remote.fraction * 100} class="h-2" />
				{/if}
				<p class="text-muted-foreground text-xs">{remote.text}</p>
				{#if !remote.done}
					<div class="flex flex-wrap gap-2">
						{#if status?.state !== "serving" && status?.state !== "fetching" && status?.state !== "applying"}
							<Button variant="outline" size="sm" onclick={() => askThreadAgain(device)}>Ask again</Button>
						{/if}
						{#if status?.state !== "applying"}
							<Button variant="ghost" size="sm" onclick={cancelThreadTarget}>Cancel</Button>
						{/if}
					</div>
				{/if}
			{:else if local}
				{#if local.fraction === null}
					<div class="bg-muted h-2 w-full overflow-hidden rounded-full"><div class="bg-primary h-full w-1/3 animate-pulse rounded-full"></div></div>
				{:else if local.fraction > 0}
					<Progress value={local.fraction * 100} class="h-2" />
				{/if}
				<p class="text-muted-foreground text-xs">{local.message}</p>
			{/if}

			{#if !threadota.busy && !(remote && !remote.done)}
				{#if waking}
					{@render wake()}
				{:else if check?.kind === "available"}
					<p class="text-xs">
						{matterVersionText(check.candidate.software_version, check.candidate.software_version_string)} is available{check.candidate.file_size ? ` (${kb(check.candidate.file_size)})` : ""}.
						{#if check.candidate.release_notes_url?.startsWith("http")}
							<a class="text-primary underline" href={check.candidate.release_notes_url} target="_blank" rel="noreferrer">Release notes</a>
						{/if}
					</p>
				{:else if check?.kind === "current"}
					<p class="text-muted-foreground text-xs">No newer firmware in the CSA DCL.</p>
				{/if}
				{#if checkError}<p class="text-destructive text-xs">{checkError}</p>{/if}
				<div class="flex flex-wrap gap-2">
					{#if check?.kind === "available"}
						{@const cand = check.candidate}
						<Button size="sm" onclick={() => { const picked = cand; check = null; installThreadCandidate(device, picked); }}>
							Install {matterVersionText(cand.software_version, cand.software_version_string)}
						</Button>
					{:else}
						<Button variant="outline" size="sm" disabled={checking} onclick={runCheck}>{checking ? "Checking…" : "Check for updates"}</Button>
					{/if}
					<input type="file" accept=".ota,application/octet-stream" hidden bind:this={fileInput} onchange={pickFile} />
					<Button variant="ghost" size="sm" onclick={() => fileInput?.click()}>Install from a file…</Button>
				</div>
				{#if sleepy}
					<p class="text-muted-foreground text-xs">A sleepy remote only hears the offer when it is woken: after installing, press one of its buttons. It is offered again each time it wakes for ten minutes.</p>
				{/if}
			{/if}
		{/if}
	</div>
{/if}
