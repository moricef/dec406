<script>
  import { onMount } from 'svelte'
  import maplibregl from 'maplibre-gl'
  import 'maplibre-gl/dist/maplibre-gl.css'
  import { createBeaconLayer, colours } from './beaconLayer.js'

  // beacons: the /api/v1/beacons list; label: alert status in plain words
  let { beacons, label, onselect } = $props()

  let el
  let layer = $state(null)

  // OpenStreetMap raster tiles, as before; graywolf brings its own basemap.
  const style = {
    version: 8,
    sources: {
      osm: {
        type: 'raster',
        tiles: ['https://tile.openstreetmap.org/{z}/{x}/{y}.png'],
        tileSize: 256,
        maxzoom: 19,
        attribution: '&copy; contributeurs OpenStreetMap',
      },
    },
    layers: [{ id: 'osm', type: 'raster', source: 'osm' }],
  }

  onMount(() => {
    const map = new maplibregl.Map({ container: el, style, center: [2.5, 46.5], zoom: 4.5 })
    map.addControl(new maplibregl.NavigationControl({ showCompass: false }))
    layer = createBeaconLayer(maplibregl, map, { label, onselect })
    return () => {
      layer.destroy()
      map.remove()
    }
  })

  $effect(() => {
    layer?.update(beacons)
  })
</script>

<div class="map" bind:this={el}></div>
<div class="legend">
  <span><i style="background:{colours[0]}"></i>alertable</span>
  <span><i style="background:{colours[1]}"></i>test</span>
  <span><i style="background:{colours[2]}"></i>auto-test</span>
  <span><i style="background:{colours[3]}"></i>autre</span>
  <span class="note">{beacons.filter((b) => b.lat == null).length} balise(s) sans position</span>
</div>

<style>
  .map { height: calc(100vh - 170px); min-height: 320px; border: 1px solid var(--line); }
  .legend { display: flex; flex-wrap: wrap; gap: 6px 16px; padding: 6px 0; color: var(--muted); }
  .legend i { display: inline-block; width: 10px; height: 10px; border-radius: 50%; margin-right: 5px; }
  :global(.beacon-popup) { font-size: 13px; line-height: 1.5; max-height: 320px; overflow-y: auto; }
  :global(.maplibregl-popup-content) { color: #1b232b; }
  :global(.beacon-card + .beacon-card) { margin-top: 8px; padding-top: 8px; border-top: 1px solid #ccc; }
  :global(.beacon-group) { font-weight: 600; margin-bottom: 6px; }
</style>
