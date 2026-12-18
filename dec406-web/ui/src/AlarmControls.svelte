<script>
  // Sound and notification switches of the 406 alarm (settings per browser).
  import * as alerts from './alerts.js'

  let sound = $state(alerts.settings.sound)
  let notif = $state(alerts.notificationState())
  let audioOk = $state(alerts.audioReady())

  // browsers start audio only after a click or key press in the page
  function unlock() {
    alerts.unlockAudio()
    setTimeout(() => (audioOk = alerts.audioReady()), 100)
  }

  function syncTabs() {
    alerts.reload()
    sound = alerts.settings.sound
  }

  function toggleSound() {
    sound = !sound
    alerts.setSound(sound)
    if (sound) alerts.beep()
  }

  async function askNotifications() {
    notif = await alerts.enableNotifications()
  }
</script>

<svelte:window onpointerdown={unlock} onkeydown={unlock} onstorage={syncTabs} />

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
