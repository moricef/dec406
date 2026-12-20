<script>
  // One beacon: everything its latest frame says, and its reception history.
  // hex: the Hex ID; label: alert status in plain words; refresh: changes
  // when a new frame of this beacon arrives; onclose: back to the list.
  let { apiBase = 'api/v1', hex, label, refresh, onclose, onmap = null } = $props()

  let detail = $state(null)
  let error = $state('')

  $effect(() => {
    refresh
    fetch(`${apiBase}/beacons/${encodeURIComponent(hex)}`)
      .then((r) => (r.ok ? r.json() : Promise.reject(new Error(`${r.status}`))))
      .then((d) => {
        detail = d
        error = ''
      })
      .catch((e) => (error = `fiche indisponible (${e.message})`))
  })

  const f = $derived(detail?.latest ?? {})
  const sgb = $derived(f.generation === 'SGB')
  const history = $derived(detail ? [...detail.receptions].reverse() : [])

  // One row per alert: its outcome once known, else the sending event.
  // alert_id restarts with each scanner session.
  const mails = $derived.by(() => {
    const byAlert = new Map()
    for (const m of detail?.mails ?? []) {
      // graywolf records the outcome in a session "mail-<boot>-<decoder session>"
      const session = (m.session_id ?? '').replace(/^mail-\d+-/, '')
      const k = `${m.station_id}/${session}/${m.alert_id}`
      const prev = byAlert.get(k)
      const pending = (s) => s === 'sending' || s === 'requested'
      if (!prev || pending(prev.status)) byAlert.set(k, { ...m, sentAt: prev?.time ?? m.time })
      else if (pending(m.status)) prev.sentAt = m.time
    }
    return [...byAlert.values()]
  })

  const mailStatus = { requested: 'demandé', sending: "en cours d'envoi", sent: 'envoyé', failed: 'échec' }
  const yesNo = (v) => (v == null ? '—' : v ? 'oui' : 'non')
  const when = (iso) => (iso ? new Date(iso).toLocaleString('fr-FR') : '—')
  const coord = (lat, lon) => (lat == null ? '—' : `${lat.toFixed(5)}, ${lon.toFixed(5)}`)
  const dsss = { validated: 'validée', doubtful: 'douteuse (5-6 corrections)',
                 fallback: 'repli non validé', recovered: 'reconstruite (BCH exact)', none: '—' }

  // Small line chart of one value over time, as SVG.
  function chart(points, value) {
    const pts = points.filter((p) => value(p) != null && p.received_at)
    if (pts.length < 2) return null
    const t = pts.map((p) => Date.parse(p.received_at))
    const v = pts.map(value)
    const t0 = Math.min(...t), t1 = Math.max(...t)
    let v0 = Math.min(...v), v1 = Math.max(...v)
    if (v1 - v0 < 1e-9) { v0 -= 1; v1 += 1 }
    const W = 600, H = 120, P = 6
    const x = (ti) => P + ((ti - t0) / (t1 - t0 || 1)) * (W - 2 * P)
    const y = (vi) => H - P - ((vi - v0) / (v1 - v0)) * (H - 2 * P)
    return {
      W, H,
      path: pts.map((p, i) => `${i ? 'L' : 'M'}${x(t[i]).toFixed(1)},${y(v[i]).toFixed(1)}`).join(' '),
      min: v0, max: v1, from: pts[0].received_at, to: pts[pts.length - 1].received_at,
    }
  }

  const snrChart = $derived(chart(history, (p) => p.snr_db))
  const freqChart = $derived(chart(history, (p) => (p.frequency_hz == null ? null : p.frequency_hz / 1e3)))
</script>

<section class="detail">
  <button class="back" onclick={onclose}>← retour</button>
  <h2 class="mono">{hex}</h2>

  {#if error}
    <p class="warn">{error}</p>
  {:else if !detail}
    <p>chargement…</p>
  {:else}
    <div class="cards">
      <div class="card">
        <h3>Identité</h3>
        <dl>
          <dt>Génération</dt><dd>{f.generation ?? '—'}</dd>
          <dt>Pays</dt><dd>{f.country_name ?? '—'} ({f.country ?? '—'})</dd>
          {#if sgb}
            <dt>Type</dt><dd>{f.beacon_type_name ?? '—'}</dd>
            <dt>TAC</dt><dd>{f.tac ?? '—'}</dd>
            <dt>Numéro de série</dt><dd>{f.serial ?? '—'}</dd>
          {:else}
            <dt>Protocole</dt><dd>{f.protocol ?? '—'} ({f.protocol_name ?? '—'})</dd>
          {/if}
          <dt>Identification</dt><dd>{f.identification || '—'}</dd>
          <dt>Statut d'alerte</dt><dd>{label(f.alert_exclusion)}</dd>
          <dt>Auto-test</dt><dd>{yesNo(f.self_test)}</dd>
          <dt>Protocole de test</dt><dd>{yesNo(f.test_protocol)}</dd>
          {#if !sgb}
            <dt>Orbitographie</dt><dd>{yesNo(f.orbitography)}</dd>
          {/if}
        </dl>
      </div>

      <div class="card">
        <h3>Position</h3>
        <dl>
          <dt>Position</dt><dd class="mono">{coord(f.position?.lat, f.position?.lon)}</dd>
          {#if !sgb && f.position?.base_lat != null}
            <dt>Base PDF-1</dt><dd class="mono">{coord(f.position.base_lat, f.position.base_lon)}</dd>
          {/if}
          <dt>Position par défaut</dt><dd>{yesNo(f.position_default)}</dd>
          {#if sgb}
            <dt>Radioralliement</dt><dd>{yesNo(f.homing)}</dd>
            <dt>RLS</dt><dd>{yesNo(f.rls)}</dd>
            <dt>Champ tournant</dt><dd>{f.rotating_field ?? '—'}</dd>
          {/if}
          {#if f.position && onmap}
            <dt></dt><dd><button class="link" onclick={() => onmap(hex)}>voir sur la carte</button></dd>
          {/if}
          {#if f.position}
            <dt>Carte</dt>
            <dd><a target="_blank" rel="noopener noreferrer"
                   href={`https://www.openstreetmap.org/?mlat=${f.position.lat}&mlon=${f.position.lon}#map=14/${f.position.lat}/${f.position.lon}`}>OpenStreetMap</a></dd>
          {/if}
        </dl>
      </div>

      <div class="card">
        <h3>Dernier décodage</h3>
        <dl>
          <dt>Reçue</dt><dd>{when(f.received_at)} — {f.station_id ?? '(unnamed)'}</dd>
          <dt>Fréquence</dt><dd>{f.frequency_hz == null ? '—' : `${(f.frequency_hz / 1e6).toFixed(4)} MHz`}</dd>
          <dt>SNR</dt><dd>{f.snr_db ?? '—'} dB</dd>
          <dt>Bits corrigés</dt><dd>{f.bch?.corrected_bits ?? '—'} ({f.bch?.confidence === 'doubtful' ? 'douteuse' : 'propre'})</dd>
          {#if !sgb}
            <dt>BCH-1 / BCH-2</dt><dd>{f.bch?.bch1_corrected ?? '—'} / {f.bch?.bch2_corrected ?? 'sans'}</dd>
            {#if f.frame_sync}
              <dt>Synchro de trame</dt>
              <dd>écart normal {f.frame_sync.dist_normal}, auto-test {f.frame_sync.dist_self_test}</dd>
            {/if}
            <dt>Polarité inversée</dt><dd>{yesNo(f.demodulation?.polarity_flipped)}</dd>
          {:else}
            <dt>Démodulation</dt><dd>{dsss[f.demodulation?.status] ?? '—'}, z = {f.demodulation?.z_score ?? '—'}</dd>
            <dt>Boucle large</dt><dd>{yesNo(f.demodulation?.wide_loop)}</dd>
          {/if}
          <dt>Trame corrigée</dt><dd class="mono hexdump">{f.corrected_hex ?? '—'}</dd>
          <dt>Trame reçue</dt><dd class="mono hexdump">{f.received_hex ?? '—'}</dd>
          {#if sgb && f.self_test && f.corrected_hex?.[0] !== f.received_hex?.[0]}
            <dt></dt><dd class="muted">le premier chiffre ({f.corrected_hex[0]} au lieu de {f.received_hex[0]}) marque l'auto-test dans les bits de bourrage de la notation T.018, hors de la trame</dd>
          {/if}
        </dl>
      </div>
    </div>

    <div class="charts">
      {#each [['SNR (dB)', snrChart, 1], ['Fréquence (kHz)', freqChart, 3]] as [title, c, dec]}
        <div class="card">
          <h3>{title}</h3>
          {#if c}
            <svg viewBox={`0 0 ${c.W} ${c.H}`} preserveAspectRatio="none">
              <path d={c.path} />
            </svg>
            <div class="axis">
              <span>{when(c.from)}</span>
              <span>{c.min.toFixed(dec)} – {c.max.toFixed(dec)}</span>
              <span>{when(c.to)}</span>
            </div>
          {:else}
            <p class="muted">pas assez de réceptions</p>
          {/if}
        </div>
      {/each}
    </div>

    <h3>Courriels d'alerte du scanner ({mails.length})</h3>
    {#if mails.length === 0}
      <p class="muted">aucun courriel envoyé pour cette balise</p>
    {:else}
      <table>
        <thead><tr><th>Heure</th><th>Station</th><th class="num">Alerte</th><th>État</th><th class="num">Code</th><th>Essai</th></tr></thead>
        <tbody>
          {#each mails as m}
            <tr class={m.status === 'failed' ? 'mail-failed' : ''}>
              <td>{when(m.sentAt)}</td>
              <td>{m.station_id ?? '(unnamed)'}</td>
              <td class="num">{m.alert_id}</td>
              <td>{mailStatus[m.status] ?? m.status}{m.error ? ` : ${m.error}` : ''}</td>
              <td class="num">{m.exit_code ?? '—'}</td>
              <td>{yesNo(m.test_mode)}</td>
            </tr>
          {/each}
        </tbody>
      </table>
    {/if}

    <h3>Réceptions ({detail.receptions.length})</h3>
    <table>
      <thead><tr><th>Heure</th><th>Station</th><th class="num">MHz</th><th class="num">SNR</th><th>Statut</th></tr></thead>
      <tbody>
        {#each detail.receptions as x (x.id)}
          <tr>
            <td>{when(x.received_at)}</td>
            <td>{x.station_id}</td>
            <td class="num">{x.frequency_hz == null ? '—' : (x.frequency_hz / 1e6).toFixed(4)}</td>
            <td class="num">{x.snr_db ?? '—'}</td>
            <td>{label(x.alert_exclusion)}</td>
          </tr>
        {/each}
      </tbody>
    </table>
  {/if}
</section>

<style>
  .detail { padding-top: 12px; }
  .back { font: inherit; color: var(--fg); background: none; border: 1px solid var(--line);
          border-radius: 6px; padding: 4px 10px; cursor: pointer; }
  h2 { margin: 10px 0; font-size: 18px; }
  h3 { margin: 0 0 6px; font-size: 14px; }
  .cards, .charts { display: grid; gap: 12px; margin-bottom: 12px; }
  .cards { grid-template-columns: repeat(auto-fit, minmax(300px, 1fr)); }
  .charts { grid-template-columns: repeat(auto-fit, minmax(300px, 1fr)); }
  .card { border: 1px solid var(--line); border-radius: 6px; padding: 10px; min-width: 0; }
  dl { display: grid; grid-template-columns: max-content 1fr; gap: 3px 12px; margin: 0; }
  dt { color: var(--muted); }
  dd { margin: 0; min-width: 0; }
  .hexdump { word-break: break-all; font-size: 12px; }
  svg { width: 100%; height: 120px; background: var(--head); border-radius: 4px; }
  path { fill: none; stroke: #1e88e5; stroke-width: 1.5; vector-effect: non-scaling-stroke; }
  .axis { display: flex; justify-content: space-between; color: var(--muted); font-size: 12px; }
  .muted { color: var(--muted); }
</style>
