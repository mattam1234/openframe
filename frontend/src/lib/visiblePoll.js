// Interval polling that is kind to the device's small web server.
//
// A plain setInterval keeps hitting the ESP32 while the tab sits in the
// background, and fires a new request even when the previous one has not come
// back yet, so a slow device builds a queue. This helper:
//   - skips ticks while the page is hidden, and runs once right away when it
//     becomes visible again so the view is fresh;
//   - skips a tick while the previous call is still in flight.
//
// Returns a stop() function; call it from onUnmounted.

export function startVisiblePoll(fn, intervalMs, doc = globalThis.document) {
  let busy = false
  const isHidden = () => !!doc?.hidden

  async function tick() {
    if (busy || isHidden()) return
    busy = true
    try {
      await fn()
    } catch { /* the caller handles its own errors; the next tick retries */ } finally {
      busy = false
    }
  }

  const timer = setInterval(tick, intervalMs)
  const onVisibility = () => { if (!isHidden()) tick() }
  doc?.addEventListener?.('visibilitychange', onVisibility)

  return function stop() {
    clearInterval(timer)
    doc?.removeEventListener?.('visibilitychange', onVisibility)
  }
}
