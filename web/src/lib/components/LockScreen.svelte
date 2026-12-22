<script lang="ts">
	/* A full page, not a dialog: there is nothing behind it to come back to. */
	import KeyForm from "./KeyForm.svelte";
	import { app } from "$lib/state.svelte.ts";
</script>

<div class="fixed inset-0 z-50 flex items-center justify-center p-4">
	<div class="bg-card w-full max-w-sm rounded-xl p-6">
		<h2 class="text-xl font-semibold tracking-tight">This {app.noun} is locked</h2>
		<p class="text-muted-foreground mt-2 mb-5 text-sm">Press one of its buttons <b>5 times, about once a second</b> — the BOOT button on the board{app.noun === "node" ? " or a switch wired to it" : ", a wired switch or a paired remote"}. This page unlocks by itself.</p>
		<KeyForm label="Or enter a key" />
	</div>
</div>
