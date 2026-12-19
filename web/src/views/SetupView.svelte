<script lang="ts">
	/* The provisioning portal: the same page, opened by the captive portal on
	 * the coordinator's own hotspot, with nothing to do but pick a network - and, on
	 * a board with an antenna switch, to set it, since joining may need the signal. */
	import * as Card from "$lib/components/ui/card";
	import AntennaCard from "$lib/components/AntennaCard.svelte";
	import ListHeading from "$lib/components/ListHeading.svelte";
	import WifiForm from "$lib/components/WifiForm.svelte";
</script>

<ListHeading title="Connect to Wi-Fi" />
<div class="text-muted-foreground mt-1 text-sm">The coordinator is running its own setup network. Pick your Wi-Fi: it checks the password first, and restarts onto the network only once it has got on.</div>
<Card.Root class="mt-4"><Card.Content><WifiForm /></Card.Content></Card.Root>
<AntennaCard />
