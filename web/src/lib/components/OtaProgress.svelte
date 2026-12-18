<script lang="ts">
	/* How an upload is getting on, for whichever page started it. */
	import TransferBar from "./TransferBar.svelte";
	import { ota } from "$lib/ota.svelte.ts";
</script>

{#if ota.shown}
	<TransferBar fraction={ota.fraction} />
	<div class="text-muted-foreground text-xs">{ota.message}</div>
{/if}
