// The 406 beacons as a layer of any MapLibre map: the standalone page
// (BeaconMap.svelte) and the graywolf map use the same code.
//
// createBeaconLayer(maplibregl, map, { label, onselect }) adds a GeoJSON
// source and a circle layer; update(beacons) redraws them from the
// /beacons list; destroy() removes them. Text from the beacons is always
// inserted as text, never as HTML.

import './dec406.css'

const SOURCE = 'dec406-beacons'
const LAYER = 'dec406-beacons'

// most important first: a group of nearby beacons takes the colour of
// its most important member
const rank = { eligible: 0, 'test protocol': 1, 'self-test': 2 }
const rankOf = (b) => rank[b.alert_exclusion] ?? 3
export const colours = ['#d32f2f', '#ef8c00', '#1e88e5', '#757575']

export function placed(beacons) {
  return beacons.filter((b) => b.lat != null && b.lon != null &&
    Math.abs(b.lat) <= 90 && Math.abs(b.lon) <= 180)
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

// fitOnFirst: zoom to the beacons the first time some have a position (the
// standalone map); graywolf's map keeps its own view.
export function createBeaconLayer(maplibregl, map, { label, onselect, fitOnFirst = true }) {
  let current = []
  let fitted = false
  let visible = true
  const hover = new maplibregl.Popup({ closeButton: false, closeOnClick: false, offset: 10, className: 'dec406-popup' })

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

  function details(group) {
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

  function geojson() {
    return {
      type: 'FeatureCollection',
      features: current.map((g, i) => ({
        type: 'Feature',
        id: i,
        geometry: { type: 'Point', coordinates: [g[0].lon, g[0].lat] },
        properties: { i, colour: colours[rankOf(g[0])], count: g.length },
      })),
    }
  }

  function install() {
    if (map.getSource(SOURCE)) return
    map.addSource(SOURCE, { type: 'geojson', data: geojson() })
    map.addLayer({
      id: LAYER,
      type: 'circle',
      source: SOURCE,
      paint: {
        'circle-color': ['get', 'colour'],
        'circle-opacity': 0.7,
        'circle-radius': ['case', ['>', ['get', 'count'], 1], 11, 8],
        'circle-stroke-color': ['get', 'colour'],
        'circle-stroke-width': 2,
      },
      layout: { visibility: visible ? 'visible' : 'none' },
    })
  }

  const groupAt = (e) => current[e.features?.[0]?.properties?.i]

  function onClick(e) {
    const g = groupAt(e)
    if (!g) return
    hover.remove()
    new maplibregl.Popup({ maxWidth: '320px', className: 'dec406-popup' })
      .setLngLat([g[0].lon, g[0].lat])
      .setDOMContent(details(g))
      .addTo(map)
  }

  function onEnter(e) {
    const g = groupAt(e)
    if (!g) return
    map.getCanvas().style.cursor = 'pointer'
    hover.setLngLat([g[0].lon, g[0].lat])
      .setText(g.length > 1 ? `${g.length} balises` : g[0].hex_id)
      .addTo(map)
  }

  function onLeave() {
    map.getCanvas().style.cursor = ''
    hover.remove()
  }

  // A style change (another basemap) drops custom sources and layers.
  const onStyle = () => install()

  if (map.isStyleLoaded()) install()
  map.on('load', install)
  map.on('styledata', onStyle)
  map.on('click', LAYER, onClick)
  map.on('mouseenter', LAYER, onEnter)
  map.on('mouseleave', LAYER, onLeave)

  return {
    setVisible(v) {
      visible = v
      if (map.style && map.getLayer(LAYER)) map.setLayoutProperty(LAYER, 'visibility', v ? 'visible' : 'none')
      if (!v) hover.remove()
    },
    update(beacons) {
      const list = placed(beacons)
      current = groups(list)
      map.getSource(SOURCE)?.setData(geojson())
      if (!fitted && list.length && fitOnFirst) {
        const b = new maplibregl.LngLatBounds()
        for (const x of list) b.extend([x.lon, x.lat])
        map.fitBounds(b, { padding: 60, maxZoom: 12, duration: 0 })
        fitted = true
      }
    },
    // centre the map on a beacon and open its details
    focus(hex) {
      const g = current.find((g) => g.some((b) => b.hex_id === hex))
      if (!g) return false
      map.jumpTo({ center: [g[0].lon, g[0].lat], zoom: Math.max(map.getZoom(), 13) })
      new maplibregl.Popup({ maxWidth: '320px', className: 'dec406-popup' })
        .setLngLat([g[0].lon, g[0].lat])
        .setDOMContent(details(g))
        .addTo(map)
      return true
    },
    destroy() {
      hover.remove()
      map.off('load', install)
      map.off('styledata', onStyle)
      map.off('click', LAYER, onClick)
      map.off('mouseenter', LAYER, onEnter)
      map.off('mouseleave', LAYER, onLeave)
      // the host may have removed the map already (its style is then gone)
      if (!map.style) return
      if (map.getLayer(LAYER)) map.removeLayer(LAYER)
      if (map.getSource(SOURCE)) map.removeSource(SOURCE)
    },
  }
}
