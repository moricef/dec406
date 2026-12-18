// Alerting in the page: a frame that is valid and not excluded by dec406's
// alert policy (alert_exclusion "eligible") may be a real distress beacon.
// It raises a banner, and optionally a browser notification and a sound.
// Settings and acknowledged Hex IDs are kept per browser (localStorage).

const KEY = 'dec406-alerts'

function load() {
  try {
    return JSON.parse(localStorage.getItem(KEY)) ?? {}
  } catch {
    return {}
  }
}

function save(s) {
  try {
    localStorage.setItem(KEY, JSON.stringify(s))
  } catch {
    // private mode or storage blocked: settings last for this page only
  }
}

export const settings = load()
settings.sound ??= true
settings.acked ??= {} // hex_id -> time of the acknowledged frame

// Another tab changed the settings (localStorage 'storage' event).
export function reload() {
  const s = load()
  settings.sound = s.sound ?? settings.sound
  settings.acked = s.acked ?? {}
}

export function setSound(on) {
  settings.sound = on
  save(settings)
}

// An acknowledged beacon raises the banner again only for a newer frame.
export function acknowledge(hex, at) {
  settings.acked[hex] = at
  save(settings)
}

export function isAcknowledged(hex, at) {
  const a = settings.acked[hex]
  return a != null && (at ?? '') <= a
}

export function isAlertable(e) {
  return e.event === 'frame' && e.alert_exclusion === 'eligible'
}

// Browsers start audio only after a click or key press in the page:
// unlockAudio() is called on the first one.
let audio
export function unlockAudio() {
  try {
    audio ??= new AudioContext()
    if (audio.state === 'suspended') audio.resume()
  } catch {
    // no audio output
  }
  return audioReady()
}

export function audioReady() {
  return audio?.state === 'running'
}

export function beep() {
  if (!settings.sound) return
  try {
    audio ??= new AudioContext()
    if (audio.state === 'suspended') audio.resume()
    const t = audio.currentTime
    for (let i = 0; i < 3; i++) {
      const o = audio.createOscillator()
      const g = audio.createGain()
      o.frequency.value = 880
      g.gain.setValueAtTime(0.25, t + i * 0.35)
      g.gain.exponentialRampToValueAtTime(0.001, t + i * 0.35 + 0.25)
      o.connect(g).connect(audio.destination)
      o.start(t + i * 0.35)
      o.stop(t + i * 0.35 + 0.3)
    }
  } catch {
    // no audio output: the banner remains
  }
}

export function notificationState() {
  return typeof Notification === 'undefined' ? 'unsupported' : Notification.permission
}

export async function enableNotifications() {
  if (typeof Notification === 'undefined') return 'unsupported'
  return Notification.requestPermission()
}

export function notify(e, test = false) {
  if (notificationState() !== 'granted') return
  const where = e.position ? ` — ${e.position.lat.toFixed(4)}, ${e.position.lon.toFixed(4)}` : ''
  try {
    new Notification(`${test ? 'ESSAI — ' : ''}Balise ${e.generation ?? ''} ${e.hex_id}`, {
      body: test
        ? `courriel d'essai envoyé — ${(e.frequency_hz / 1e6).toFixed(4)} MHz`
        : `${e.country_name ?? ''}${where} — ${(e.frequency_hz / 1e6).toFixed(4)} MHz`,
      tag: e.hex_id,
      renotify: true, // a new notification for the same beacon is shown again
      requireInteraction: true,
    })
  } catch {
    // some browsers only allow notifications from a service worker
  }
}
