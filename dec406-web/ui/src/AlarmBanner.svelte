<script>
  // The 406 alarm: a banner per beacon in alarm until acknowledged, beeps
  // (every 10 s while one is not acknowledged), a browser notification and
  // a blinking tab title. It reads the API itself, so a host can show it on
  // every page. apiBase: the dec406 API; onopen(hex): show a beacon's card.
  import { onMount } from 'svelte'
  import * as alerts from './alerts.js'
  import './dec406.css'

  let { apiBase = 'api/v1', onopen = null } = $props()

  let beacons = $state([])
  let now = $state(Date.now())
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
  // numbers, so the effect below is not restarted by every refresh
  const realCount = $derived(realAlerts.length)
  const testCount = $derived(testAlerts.length)

  $effect(() => {
    if (!realCount && !testCount) return
    const base = document.title
    const alarm = realCount ? `⚠ ALERTE 406 (${realCount})` : `ESSAI 406 (${testCount})`
    document.title = alarm
    const blink = setInterval(() => {
      document.title = document.title === alarm ? base : alarm
    }, 1000)
    const ring = setInterval(() => alerts.beep(), 10000)
    return () => {
      clearInterval(blink)
      clearInterval(ring)
      document.title = base
    }
  })

  function age(iso) {
    if (!iso) return '—'
    const s = Math.round((now - Date.parse(iso)) / 1000)
    if (s < 60) return `${s} s`
    if (s < 3600) return `${Math.round(s / 60)} min`
    return `${Math.round(s / 3600)} h`
  }

  function mailLabel(b) {
    if (!b.mail_status) return 'pas de courriel du scanner'
    const t = new Date(b.mail_at).toLocaleTimeString('fr-FR')
    const test = b.mail_test ? ' (essai)' : ''
    return { requested: `courriel demandé${test}`,
             sending: `courriel en cours d'envoi${test}`,
             sent: `courriel envoyé à ${t}${test}`,
             failed: `ÉCHEC du courriel à ${t}${test}` }[b.mail_status] ?? b.mail_status
  }

  function acknowledge(b) {
    alerts.acknowledge(b.hex_id, alarmAt(b))
    ackTick++
  }

  // an acknowledgement made in another tab applies here too
  function syncTabs() {
    alerts.reload()
    ackTick++
  }

  async function load() {
    try {
      const r = await fetch(`${apiBase}/beacons`, { credentials: 'same-origin' })
      if (r.ok) beacons = await r.json()
    } catch {
      // the next event retries
    }
  }

  let timer
  function soon() {
    clearTimeout(timer)
    timer = setTimeout(load, 300)
  }

  onMount(() => {
    load()
    const src = new EventSource(`${apiBase}/stream`)
    src.onmessage = (m) => {
      let e
      try {
        e = JSON.parse(m.data)
      } catch {
        return
      }
      if (alerts.isAlertable(e) && !alerts.isAcknowledged(e.hex_id, e.received_at)) {
        alerts.beep()
        alerts.notify(e)
      }
      if (e.event === 'alert' && e.status === 'failed' && !e.test_mode) alerts.beep()
      if (e.event === 'alert' && e.status === 'sent' && e.test_mode) {
        alerts.beep()
        alerts.notify(e, true)
      }
      if (e.event === 'frame' || e.event === 'alert') soon()
    }
    const clock = setInterval(() => (now = Date.now()), 1000)
    return () => {
      src.close()
      clearInterval(clock)
      clearTimeout(timer)
    }
  })
</script>

<svelte:window onstorage={syncTabs} />

{#if activeAlerts.length}
<div class="dec406">
{#each [[realAlerts, false], [testAlerts, true]] as [list, test]}
{#if list.length}
  <section class="alerts" class:test role="alert">
    <strong>
      {#if test}Test alerte
      {:else}{list.length} balise(s) potentiellement en détresse{/if}
    </strong>
    {#each list as b (b.hex_id)}
      <div class="alert-line">
        {#if onopen}<button class="link" onclick={() => onopen(b.hex_id)}>{b.hex_id}</button>{:else}<span class="mono">{b.hex_id}</span>{/if}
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
</div>
{/if}
