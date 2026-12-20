<script lang="ts">
	/* "Same on all channels" for a wheel with channels (IKEA BILRESA), which are
	 * easily switched by accident: the firmware then takes what any of them sends
	 * as channel 1's, so its buttons are the only ones needed. `unused` is how many
	 * are set up on the other channels, which do nothing meanwhile. */
	import { Label } from "$lib/components/ui/label";
	import { Switch } from "$lib/components/ui/switch";
	import { patch } from "$lib/api.ts";
	import { refresh } from "$lib/state.svelte.ts";
	import { toast } from "$lib/toast.svelte.ts";
	import { plural } from "$lib/format.ts";

	let { ieee, on, unused }: { ieee: string; on: boolean; unused: number } = $props();

	/* What the switch shows from the click until the poll agrees. */
	let shown = $state<boolean | null>(null);
	$effect(() => { if (shown !== null && shown === on) shown = null; });
	const id = $derived(`channels-${ieee}`);

	async function save(want: boolean) {
		shown = want;
		try {
			await patch(`/api/devices/${ieee}`, { all_channels: want });
			toast(want ? "Every channel does what channel 1 does" : "Each channel has its own buttons");
		} catch (err: any) {
			shown = null;
			toast(err.message);
		}
		refresh();
	}
</script>

<div class="flex flex-col gap-2">
	<div class="flex items-center justify-between gap-4">
		<Label for={id}>Same on all channels</Label>
		<Switch {id} checked={shown ?? on} aria-label="Same on all channels" onCheckedChange={save} />
	</div>
	<div class="text-muted-foreground text-xs">
		With this on, channels 2 and 3 do what channel 1 does, so switching channels by accident changes nothing.
		{#if unused}{plural(unused, "button")} set up on channel 2 or 3 {unused === 1 ? "does" : "do"} nothing while this is on.{/if}
	</div>
</div>
