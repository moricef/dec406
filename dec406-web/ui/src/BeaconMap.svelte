<script>
  import { onMount } from 'svelte'
  import L from 'leaflet'
  import 'leaflet/dist/leaflet.css'

  // beacons: the /api/v1/beacons list; label: alert status in plain words
  let { beacons, label, onselect } = $props()

  let el
  let map
  let layer = $state(null)
  let fitted = false

  // most important first: a group of nearby beacons takes the colour of
  // its most important member
  const rank = { eligible: 0, 'test protocol': 1, 'self-test': 2 }
  const rankOf = (b) => rank[b.alert_exclusion] ?? 3
  const colours = ['#d32f2f', '#ef8c00', '#1e88e5', '#757575']

  function card(b) {
    const when = b.last_seen ? new Date(b.last_seen).toLocaleString('fr-FR') : '—'
    const div = document.createElement('div')
    div.className = 'beacon-card'
    const rows = [
      ['Hex ID', b.hex_id],
      ['Type', `${b.generation ?? ''} ${b.country_name ?? ''}`],
      ['Statut', label(b.alert_exclusion)],
      ['Dernière', when],
      ['Trames', String(b.frames)],
      ['SNR', b.last_snr_db == null ? '—' : `${b.last_snr_db} dB`],
      ['Position', `${b.lat.toFixed(5)}, ${b.lon.toFixed(5)}`],
    ]
    for (const [k, v] of rows) {
      const line = document.createElement('div')
      const key = document.createElement('b')
      key.textContent = `${k} : `
      line.append(key, document.createTextNode(v))
      div.append(line)
    }
    const open = document.createElement('button')
    open.className = 'link'
    open.textContent = 'ouvrir la fiche'
    open.onclick = () => onselect?.(b.hex_id)
    div.append(open)
    return div
  }

  function popup(group) {
    const div = document.createElement('div')
    div.className = 'beacon-popup'
    if (group.length > 1) {
      const head = document.createElement('div')
      head.className = 'beacon-group'
      head.textContent = `${group.length} balises à moins d'environ 100 m`
      div.append(head)
    }
    for (const b of group) div.append(card(b))
    return div
  }

  // beacons closer than about 100 m share one marker, so none hides another
  function metres(a, b) {
    const k = Math.PI / 180
    const x = (b.lon - a.lon) * k * Math.cos(((a.lat + b.lat) / 2) * k)
    const y = (b.lat - a.lat) * k
    return Math.hypot(x, y) * 6371000
  }

  function groups(list) {
    const out = []
    for (const b of list) {
      const g = out.find((g) => metres(g[0], b) < 100)
      if (g) g.push(b)
      else out.push([b])
    }
    return out.map((g) => g.sort((a, b) => rankOf(a) - rankOf(b)))
  }

  onMount(() => {
    map = L.map(el, { worldCopyJump: true, fadeAnimation: false }).setView([46.5, 2.5], 5)
    L.tileLayer('https://tile.openstreetmap.org/{z}/{x}/{y}.png', {
      maxZoom: 19,
      attribution: '&copy; contributeurs OpenStreetMap',
    }).addTo(map)
    layer = L.layerGroup().addTo(map)
    return () => map.remove()
  })

  $effect(() => {
    if (!layer) return
    layer.clearLayers()
    const placed = beacons.filter((b) => b.lat != null && b.lon != null &&
      Math.abs(b.lat) <= 90 && Math.abs(b.lon) <= 180)
    for (const g of groups(placed)) {
      const c = colours[rankOf(g[0])]
      // a text node: a string would be inserted as HTML by Leaflet
      const tip = document.createTextNode(g.length > 1 ? `${g.length} balises` : g[0].hex_id)
      L.circleMarker([g[0].lat, g[0].lon], {
        radius: g.length > 1 ? 11 : 8, color: c, fillColor: c, fillOpacity: 0.7, weight: 2,
      }).bindPopup(popup(g), { maxHeight: 320 }).bindTooltip(tip).addTo(layer)
    }
    if (!fitted && placed.length) {
      map.fitBounds(L.latLngBounds(placed.map((b) => [b.lat, b.lon])).pad(0.5), { maxZoom: 12 })
      fitted = true
    }
  })
</script>

<div class="map" bind:this={el}></div>
<div class="legend">
  <span><i style="background:#d32f2f"></i>alertable</span>
  <span><i style="background:#ef8c00"></i>test</span>
  <span><i style="background:#1e88e5"></i>auto-test</span>
  <span><i style="background:#757575"></i>autre</span>
  <span class="note">{beacons.filter((b) => b.lat == null).length} balise(s) sans position</span>
</div>

<style>
  .map { height: calc(100vh - 170px); min-height: 320px; border: 1px solid var(--line); }
  .legend { display: flex; flex-wrap: wrap; gap: 6px 16px; padding: 6px 0; color: var(--muted); }
  .legend i { display: inline-block; width: 10px; height: 10px; border-radius: 50%; margin-right: 5px; }
  :global(.beacon-popup) { font-size: 13px; line-height: 1.5; }
  :global(.beacon-card + .beacon-card) { margin-top: 8px; padding-top: 8px; border-top: 1px solid #ccc; }
  :global(.beacon-group) { font-weight: 600; margin-bottom: 6px; }
</style>
