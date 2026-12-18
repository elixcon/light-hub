<script lang="ts">
	/* How far a download or upload is; a null fraction is one that cannot say. */
	import { Progress } from "$lib/components/ui/progress";

	let { fraction }: { fraction: number | null } = $props();
</script>

{#if fraction === null}
	<div class="bg-muted h-2 w-full overflow-hidden rounded-full"><div class="bg-primary h-full w-1/3 animate-pulse rounded-full"></div></div>
{:else}
	<Progress value={fraction * 100} class="h-2" />
{/if}
