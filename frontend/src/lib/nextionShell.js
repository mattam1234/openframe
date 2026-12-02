// Helpers for the ESP-drawn Nextion display type ("nextion_shell").

// Display type id (firmware: DisplayManager registerBuiltInDisplays).
export const SHELL_TYPE = 'nextion_shell'

// Font heights of the OpenFrame shell .tft, by font id (docs/nextion-shell.md).
// Mirrors kDefaultFonts in firmware/src/hardware/NextionShellDisplay.cpp.
export const DEFAULT_FONT_HEIGHTS = [16, 24, 32, 40, 48, 64]

/** "16, 24 32" → [16, 24, 32]. Ignores anything that isn't a height of 1–255 px. */
export function parseFontHeights(text) {
  return String(text ?? '')
    .split(/[\s,;]+/)
    .filter(Boolean)
    .map(Number)
    .filter((n) => Number.isInteger(n) && n > 0 && n < 256)
}

/** [16, 24] → "16, 24" (empty for a missing/empty list). */
export function formatFontHeights(list) {
  return Array.isArray(list) ? list.join(', ') : ''
}

/** Progress text for a panel-update status object from GET /api/panel-update. */
export function describePanelUpdate(st) {
  if (!st) return ''
  switch (st.state) {
    case 'queued':     return 'Queued…'
    case 'connecting': return 'Connecting to the panel…'
    case 'starting':   return 'Starting upload…'
    case 'uploading':  return `Uploading ${st.progress ?? 0}%${st.message && st.message !== 'uploading' ? ` — ${st.message}` : ''}`
    case 'restarting': return 'Panel restarting…'
    case 'done':       return 'Panel updated.'
    case 'error':      return `Failed: ${st.message || 'unknown error'}`
    default:           return ''
  }
}

/** True once a panel update has finished (successfully or not). */
export function panelUpdateFinished(st) {
  return !!st && (st.state === 'done' || st.state === 'error')
}
