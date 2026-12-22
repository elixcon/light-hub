<script lang="ts">
	/* Signing this browser in with a key somebody wrote down. */
	import { Button } from "$lib/components/ui/button";
	import { Input } from "$lib/components/ui/input";
	import { Label } from "$lib/components/ui/label";
	import { auth, signInWithKey } from "$lib/auth.svelte.ts";
	let { label, ondone }: { label: string; ondone?: () => void } = $props();
	let key = $state("");
	async function signIn() { if (await signInWithKey(key)) { key = ""; ondone?.(); } }
</script>

<form onsubmit={(e) => { e.preventDefault(); signIn(); }}>
	<Label for="signinKey" class="mb-2 block">{label}</Label>
	<Input id="signinKey" bind:value={key} autocomplete="off" autocapitalize="characters" spellcheck={false}
		placeholder="XXXXX-XXXXX-XXXXX-XXXXX" class="font-mono tracking-wider" />
	{#if auth.message}<div class="text-destructive mt-2 text-sm">{auth.message}</div>{/if}
	<div class="mt-4 flex justify-end"><Button type="submit" disabled={auth.signingIn}>Sign in</Button></div>
</form>
