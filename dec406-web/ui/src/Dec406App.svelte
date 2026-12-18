<script>
  import { onMount } from 'svelte'
  import BeaconDetail from './BeaconDetail.svelte'
  import * as alerts from './alerts.js'
  import './dec406.css'
  import { exclusionLabel } from './labels.js'

  // apiBase: where the dec406 API is served ('api/v1' standalone,
  // '/api/dec406' in graywolf). useHash: keep the tab and the open beacon
  // in the URL fragment; off when embedded in a page that routes by hash.
  // initialHex: open this beacon's card first (graywolf links to it).
  // onmap(hex|null): the host shows its own map instead of the map tab
  // (graywolf's Live Map), centred on hex when given.
  let { apiBase = 'api/v1', useHash = true, initialHex = null, onmap = null } = $props()

  const MAX_EVENTS = 300
  let events = $state([])
  let beacons = $state([])
  let stations = $state([])
  const tabs = { '#balises': 'beacons', '#carte': 'map' }
  const hashHex = () =>
    useHash && location.hash.startsWith('#balise/') ? decodeURIComponent(location.hash.slice(8)) : null
  let detailHex = $state(initialHex || hashHex())
  let detailRefresh = $state(0)
  let tab = $state((useHash && tabs[location.hash]) || 'receptions')
  let live = $state(false)
  let now = $state(Date.now())
  let sound = $state(alerts.settings.sound)
  let notif = $state(alerts.notificationState())
  let audioOk = $state(false)
  function unlock() {
    alerts.unlockAudio()
    setTimeout(() => (audioOk = alerts.audioReady()), 100)
  }
  let ackTick = $state(0)
  // What an acknowledgement covers. An alertable beacon: its last frame and
  // mail, so a newer one raises the alarm again. A beacon in alarm only
  // because of a mail: that mail, its later frames do not raise it again.
  const alarmAt = (b) =>
    b.alert_exclusion !== 'eligible' ? b.mail_at
      : b.mail_at && b.mail_at > (b.last_seen ?? '') ? b.mail_at : b.last_seen
  // Alarm: an alertable frame, or a mail the scanner sent (or failed to send).
  // A mail sent in test mode (DEC406_ALERT_TEST) is shown apart, in orange.
  const isTestAlarm = (b) => b.alert_exclusion !== 'eligible' && !!b.mail_test
  const activeAlerts = $derived.by(() => {
    ackTick
    return beacons.filter((b) => (b.alert_exclusion === 'eligible' || b.mail_status) &&
                                 !alerts.isAcknowledged(b.hex_id, alarmAt(b)))
  })
  const realAlerts = $derived(activeAlerts.filter((b) => !isTestAlarm(b)))
  const testAlerts = $derived(activeAlerts.filter(isTestAlarm))
  // numbers, so the effect below is not restarted by every table refresh
  const realCount = $derived(realAlerts.length)
  const testCount = $derived(testAlerts.length)

  // While a real alert is not acknowledged: the tab title blinks and the
  // beeps repeat every 10 s, so it is noticed even without watching the page.
  $effect(() => {
    if (!realCount && !testCount) {
      document.title = 'dec406'
      return
    }
    const alarm = realCount ? `⚠ ALERTE 406 (${realCount})` : `ESSAI 406 (${testCount})`
    document.title = alarm
    const blink = setInterval(() => {
      document.title = document.title === alarm ? 'dec406' : alarm
    }, 1000)
    const ring = setInterval(() => alerts.beep(), 10000)
    return () => {
      clearInterval(blink)
      clearInterval(ring)
      document.title = 'dec406'
    }
  })

  function mailLabel(b) {
    if (!b.mail_status) return 'pas de courriel du scanner'
    const t = new Date(b.mail_at).toLocaleTimeString('fr-FR')
    const test = b.mail_test ? ' (essai)' : ''
    return { sending: `courriel en cours d'envoi${test}`,
             sent: `courriel envoyé à ${t}${test}`,
             failed: `ÉCHEC du courriel à ${t}${test}` }[b.mail_status] ?? b.mail_status
  }

  // an acknowledgement or sound setting made in another tab applies here too
  function syncTabs() {
    alerts.reload()
    sound = alerts.settings.sound
    ackTick++
  }

  function acknowledge(b) {
    alerts.acknowledge(b.hex_id, alarmAt(b))
    ackTick++
  }

  function toggleSound() {
    sound = !sound
    alerts.setSound(sound)
    if (sound) alerts.beep()
  }

  async function askNotifications() {
    notif = await alerts.enableNotifications()
  }


  async function getJSON(url) {
    const r = await fetch(url)
    if (!r.ok) throw new Error(`${url}: ${r.status}`)
    return r.json()
  }

  async function refreshTables() {
    try {
      ;[beacons, stations] = await Promise.all([
        getJSON(`${apiBase}/beacons`),
        getJSON(`${apiBase}/stations`),
      ])
    } catch (e) {
      console.error(e)
    }
  }

  function isReception(e) {
    return e.event === 'frame' || e.event === 'rejected'
  }

  // newest reception first: an SGB decodes slower and may arrive after a
  // later FGB, so order by reception time rather than arrival
  function byReception(a, b) {
    return (b.received_at ?? '').localeCompare(a.received_at ?? '') || b.id - a.id
  }

  function openBeacon(hex) {
    detailHex = hex
    if (useHash) history.pushState(null, '', `#balise/${encodeURIComponent(hex)}`)
    window.scrollTo(0, 0)
  }

  function closeBeacon() {
    detailHex = null
    showTab(tab)
  }

  function showTab(name) {
    detailHex = null
    tab = name
    const hash = { beacons: '#balises', map: '#carte' }[name] ?? '#receptions'
    if (useHash) history.replaceState(null, '', hash)
  }

  onMount(() => {
    getJSON(`${apiBase}/events?event=frame,rejected&limit=${MAX_EVENTS}`)
      .then((list) => (events = list.sort(byReception)))
      .catch(console.error)
    refreshTables()

    const src = new EventSource(`${apiBase}/stream`)
    src.onopen = () => (live = true)
    src.onerror = () => (live = false)
    src.onmessage = (m) => {
      const e = JSON.parse(m.data)
      if (alerts.isAlertable(e) && !alerts.isAcknowledged(e.hex_id, e.received_at)) {
        alerts.beep()
        alerts.notify(e)
      }
      if (e.event === 'alert' && e.status === 'failed' && !e.test_mode) alerts.beep()
      if (e.event === 'alert' && e.status === 'sent' && e.test_mode) {
        alerts.beep()
        alerts.notify(e, true)
      }
      if (isReception(e)) {
        events = [e, ...events].sort(byReception).slice(0, MAX_EVENTS)
      }
      if (detailHex && e.hex_id === detailHex) detailRefresh++
      refreshTables()
    }
    const clock = setInterval(() => (now = Date.now()), 1000)
    const onPop = () => {
      detailHex = hashHex()
      if (!detailHex) tab = tabs[location.hash] ?? 'receptions'
    }
    if (useHash) window.addEventListener('popstate', onPop)
    return () => {
      if (useHash) window.removeEventListener('popstate', onPop)
      src.close()
      clearInterval(clock)
    }
  })

  function localTime(iso) {
    if (!iso) return '—'
    return new Date(iso).toLocaleTimeString('fr-FR')
  }

  function localDateTime(iso) {
    if (!iso) return '—'
    return new Date(iso).toLocaleString('fr-FR')
  }

  function age(iso) {
    if (!iso) return '—'
    const s = Math.round((now - Date.parse(iso)) / 1000)
    if (s < 60) return `${s} s`
    if (s < 3600) return `${Math.round(s / 60)} min`
    return `${Math.round(s / 3600)} h`
  }

  function mhz(hz) {
    return hz == null ? '—' : (hz / 1e6).toFixed(4)
  }

  function position(p) {
    if (!p) return '—'
    return `${p.lat.toFixed(5)}, ${p.lon.toFixed(5)}`
  }

  function status(e) {
    if (e.event === 'rejected') return `rejetée (${e.reject})`
    return exclusionLabel[e.alert_exclusion] ?? e.alert_exclusion ?? ''
  }

  function stale(st) {
    const t = st.last_status?.time
    return !t || now - Date.parse(t) > 60000
  }
</script>

<svelte:window onpointerdown={unlock} onkeydown={unlock} onstorage={syncTabs} />

<div class="dec406">
<header>
  <h1>dec406</h1>
  <span class="live" class:on={live}>{live ? 'en direct' : 'déconnecté'}</span>
  <div class="stations">
    {#each stations as st (st.station_id)}
      {@const s = st.last_status}
      <div class="station" class:stale={stale(st)}>
        <strong>{st.station_id}</strong>
        <span>{s?.receiver ?? '?'}</span>
        <span>dernier état il y a {age(s?.time)}</span>
        <span>{st.frames} trames, {st.rejected} rejets</span>
        {#if s && (s.ring_overruns || s.fgb_drops || s.sgb_drops || s.json_drops)}
          <span class="warn">
            pertes : anneau {s.ring_overruns}, FGB {s.fgb_drops}, SGB {s.sgb_drops}, JSON {s.json_drops}
          </span>
        {/if}
        {#if st.missing_sequences}
          <span class="warn">{st.missing_sequences} événements manquants</span>
        {/if}
      </div>
    {:else}
      <div class="station">aucune station pour l'instant</div>
    {/each}
  </div>
  <div class="alert-controls">
    <label><input type="checkbox" checked={sound} onchange={toggleSound} /> son</label>
    {#if sound && !audioOk}
      <span class="mail-failed">cliquer dans la page pour autoriser le son</span>
    {/if}
    {#if notif === 'default'}
      <button class="small" onclick={askNotifications}>activer les notifications</button>
    {:else if notif === 'denied'}
      <span class="muted">notifications refusées par le navigateur</span>
    {:else if notif === 'granted'}
      <span class="muted">notifications actives</span>
    {/if}
  </div>
</header>

{#each [[realAlerts, false], [testAlerts, true]] as [list, test]}
{#if list.length}
  <section class="alerts" class:test role="alert">
    <strong>
      {#if test}Test alerte
      {:else}{list.length} balise(s) potentiellement en détresse{/if}
    </strong>
    {#each list as b (b.hex_id)}
      <div class="alert-line">
        <button class="link" onclick={() => openBeacon(b.hex_id)}>{b.hex_id}</button>
        <span>{b.generation ?? ''} {b.country_name ?? ''}</span>
        <span>{b.last_frequency_hz == null ? '' : `${(b.last_frequency_hz / 1e6).toFixed(4)} MHz`}</span>
        <span>{b.lat == null ? 'sans position' : `${b.lat.toFixed(5)}, ${b.lon.toFixed(5)}`}</span>
        <span>dernière réception il y a {age(b.last_seen)}, {b.frames} trame(s)</span>
        <span class={b.mail_status === 'failed' ? 'mail-failed' : ''}>{mailLabel(b)}</span>
        <button class="small" onclick={() => acknowledge(b)}>acquitter</button>
      </div>
    {/each}
  </section>
{/if}
{/each}

<nav>
  <button class:active={tab === 'receptions'} onclick={() => showTab('receptions')}>
    Réceptions
  </button>
  <button class:active={tab === 'beacons'} onclick={() => showTab('beacons')}>
    Balises ({beacons.length})
  </button>
  <button class:active={tab === 'map'} onclick={() => (onmap ? onmap(null) : showTab('map'))}>
    Carte
  </button>
</nav>

<main>
  {#if detailHex}
    <BeaconDetail {apiBase} {onmap} hex={detailHex} refresh={detailRefresh} onclose={closeBeacon}
                  label={(x) => exclusionLabel[x] ?? x ?? ''} />
  {:else if tab === 'receptions'}
    <table>
      <thead>
        <tr>
          <th>Heure</th><th>Station</th><th>Type</th><th>Hex ID</th><th>Pays</th>
          <th class="num">MHz</th><th class="num">SNR</th><th>Statut</th><th>Position</th>
        </tr>
      </thead>
      <tbody>
        {#each events as e (e.id)}
          <tr class:rejected={e.event === 'rejected'}
              class:alertable={e.alert_exclusion === 'eligible'}>
            <td>{localTime(e.received_at)}</td>
            <td>{e.station_id ?? ''}</td>
            <td>{e.generation ?? ''}</td>
            <td class="mono">
              {#if e.hex_id}<button class="link" onclick={() => openBeacon(e.hex_id)}>{e.hex_id}</button>{/if}
            </td>
            <td>{e.country_name ?? ''}</td>
            <td class="num">{mhz(e.frequency_hz)}</td>
            <td class="num">{e.snr_db ?? ''}</td>
            <td>{status(e)}</td>
            <td class="mono">{position(e.position)}</td>
          </tr>
        {:else}
          <tr><td colspan="9">aucune réception pour l'instant</td></tr>
        {/each}
      </tbody>
    </table>
  {:else if tab === 'map'}
    <!-- MapLibre is large: loaded only when the map tab opens -->
    {#await import('./BeaconMap.svelte')}
      <p>chargement de la carte…</p>
    {:then { default: BeaconMap }}
      <BeaconMap {beacons} label={(x) => exclusionLabel[x] ?? x ?? ''} onselect={openBeacon} />
    {:catch e}
      <p class="mail-failed">carte indisponible : {e.message}</p>
    {/await}
  {:else}
    <table>
      <thead>
        <tr>
          <th>Hex ID</th><th>Type</th><th>Pays</th><th class="num">Trames</th><th class="num">Stations</th>
          <th>Première</th><th>Dernière</th><th class="num">MHz</th><th class="num">SNR</th><th>Statut</th><th>Position</th>
        </tr>
      </thead>
      <tbody>
        {#each beacons as b (b.hex_id)}
          <tr class:alertable={b.alert_exclusion === 'eligible'}>
            <td class="mono"><button class="link" onclick={() => openBeacon(b.hex_id)}>{b.hex_id}</button></td>
            <td>{b.generation ?? ''}</td>
            <td>{b.country_name ?? ''}</td>
            <td class="num">{b.frames}</td>
            <td class="num">{b.stations}</td>
            <td>{localDateTime(b.first_seen)}</td>
            <td>{localDateTime(b.last_seen)}</td>
            <td class="num">{mhz(b.last_frequency_hz)}</td>
            <td class="num">{b.last_snr_db ?? ''}</td>
            <td>{exclusionLabel[b.alert_exclusion] ?? b.alert_exclusion ?? ''}</td>
            <td class="mono">{b.lat == null ? '—' : `${b.lat.toFixed(5)}, ${b.lon.toFixed(5)}`}</td>
          </tr>
        {:else}
          <tr><td colspan="11">aucune balise pour l'instant</td></tr>
        {/each}
      </tbody>
    </table>
  {/if}
</main>
</div>
