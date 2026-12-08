/**
 * Lightweight REST client.
 * All methods return parsed JSON or throw on HTTP error.
 */
const BASE = ''  // relative — proxied by Vite in dev, served from same origin in production

// Optional device API token (#75). Stored per-browser; when set, it's sent as a
// Bearer header on every request. Empty/unset → no header, so the LAN-trusted
// default (no token configured on the device) is unaffected.
const TOKEN_KEY = 'of_api_token'

// The device never sends secrets back: a configured password/token/key arrives
// as this mask, and posting the mask back means "keep the stored value" (see
// ConfigManager::SECRET_MASK in the firmware). An empty string clears a secret.
export const SECRET_MASK = '********'

/**
 * GET /api/displays/pages may return the page files as stored on the device
 * ({format: 'stored'}: snake_case fields, defaults omitted) — the device streams
 * them verbatim to save RAM. Map one to the designer's shape (camelCase).
 */
export function fromStoredPage(p) {
  const has = (o, k) => o[k] !== undefined && o[k] !== null
  return {
    id: p.id,
    title: p.title ?? p.id,
    displayId: p.display_id ?? '',
    ...(has(p, 'bg') ? { bg: p.bg } : {}),
    widgets: (p.widgets || []).map((w) => ({
      id: w.id ?? '',
      type: w.type ?? 'text',
      x: w.x ?? 0,
      y: w.y ?? 0,
      textSize: w.text_size ?? 1,
      text: w.text ?? '',
      variableId: w.variable ?? '',
      prefix: w.prefix ?? '',
      suffix: w.suffix ?? '',
      decimals: w.decimals ?? 1,
      maxChars: w.max_chars ?? 0,
      ...(has(w, 'action') ? { action: w.action } : {}),
      ...(has(w, 'target') ? { target: w.target } : {}),
      ...(has(w, 'step') ? { step: w.step } : {}),
      ...(has(w, 'w') ? { w: w.w } : {}),
      ...(has(w, 'h') ? { h: w.h } : {}),
      ...(has(w, 'align') ? { align: w.align } : {}),
      ...(has(w, 'color') ? { color: w.color } : {}),
      ...(has(w, 'bg') ? { bg: w.bg } : {}),
      ...(has(w, 'filled') ? { filled: w.filled } : {}),
      ...(has(w, 'min') ? { min: w.min } : {}),
      ...(has(w, 'max') ? { max: w.max } : {}),
    })),
  }
}

/** Pages from a GET /api/displays/pages reply, in the designer's shape. */
export function pagesFromReply(data) {
  const pages = data?.pages || []
  return data?.format === 'stored' ? pages.map(fromStoredPage) : pages
}

// Focus handler for secret inputs: select the whole value so typing replaces the
// mask instead of appending to it (which would save "********abc" as the secret).
export function selectSecretOnFocus(event) {
  const input = event?.target
  if (input && typeof input.select === 'function' && input.value === SECRET_MASK) input.select()
}
export function getApiToken() {
  try { return localStorage.getItem(TOKEN_KEY) || '' } catch { return '' }
}
export function setApiToken(token) {
  try { token ? localStorage.setItem(TOKEN_KEY, token) : localStorage.removeItem(TOKEN_KEY) } catch { /* ignore */ }
}
function authHeaders(extra = {}) {
  const t = getApiToken()
  return t ? { ...extra, Authorization: `Bearer ${t}` } : { ...extra }
}

async function request(method, path, body) {
  const opts = {
    method,
    headers: authHeaders({ 'Content-Type': 'application/json' }),
  }
  if (body !== undefined) opts.body = JSON.stringify(body)

  const res = await fetch(BASE + path, opts)
  if (!res.ok) {
    const text = await res.text()
    throw new Error(`${method} ${path} → ${res.status}: ${text}`)
  }
  const ct = res.headers.get('content-type') || ''
  if (ct.includes('application/json')) return res.json()
  return res.text()
}

/**
 * Filesystem-browser helpers. These talk to the device's /api/fs/* endpoints,
 * which exchange raw file bytes (not the JSON envelope used elsewhere).
 */
const fs = {
  stat: () => request('GET', '/api/fs/stat'),
  selftest: () => request('GET', '/api/fs/selftest'),
  list: (path = '/') => request('GET', `/api/fs/list?path=${encodeURIComponent(path)}`),

  // Fetch a file with the auth header and trigger a browser download via a blob
  // URL. Avoids putting the token in the URL (query strings leak via logs /
  // history / Referer) and works whether or not a token is configured.
  async download(path) {
    const res = await fetch(`${BASE}/api/fs/download?path=${encodeURIComponent(path)}`, { headers: authHeaders() })
    if (!res.ok) throw new Error(`download ${path} → ${res.status}: ${await res.text()}`)
    const blob = await res.blob()
    const url = URL.createObjectURL(blob)
    const a = document.createElement('a')
    a.href = url
    a.download = path.split('/').pop() || 'download'
    document.body.appendChild(a)
    a.click()
    a.remove()
    URL.revokeObjectURL(url)
  },

  async read(path) {
    const res = await fetch(`${BASE}/api/fs/download?path=${encodeURIComponent(path)}`, { headers: authHeaders() })
    if (!res.ok) throw new Error(`read ${path} → ${res.status}: ${await res.text()}`)
    return res.text()
  },

  async upload(path, content) {
    const res = await fetch(`${BASE}/api/fs?path=${encodeURIComponent(path)}`, {
      method: 'POST',
      headers: authHeaders({ 'Content-Type': 'application/octet-stream' }),
      body: content,
    })
    if (!res.ok) throw new Error(`upload ${path} → ${res.status}: ${await res.text()}`)
    return res.json()
  },

  async remove(path) {
    const res = await fetch(`${BASE}/api/fs?path=${encodeURIComponent(path)}`, { method: 'DELETE', headers: authHeaders() })
    if (!res.ok) throw new Error(`delete ${path} → ${res.status}: ${await res.text()}`)
    return res.json()
  },

  async mkdir(path) {
    const res = await fetch(`${BASE}/api/fs/mkdir?path=${encodeURIComponent(path)}`, { method: 'POST', headers: authHeaders() })
    if (!res.ok) throw new Error(`mkdir ${path} → ${res.status}: ${await res.text()}`)
    return res.json()
  },

  rename: (from, to) => request('POST', '/api/fs/rename', { from, to }),
}

/**
 * Display image helpers — upload/list/delete pre-converted OFIM images used by
 * image/background widgets. Uploads send raw bytes (streamed to a file device-side).
 */
const images = {
  list: () => request('GET', '/api/images'),

  async upload(name, bytes) {
    const res = await fetch(`${BASE}/api/images?name=${encodeURIComponent(name)}`, {
      method: 'POST',
      headers: authHeaders({ 'Content-Type': 'application/octet-stream' }),
      body: bytes,
    })
    if (!res.ok) throw new Error(`upload ${name} → ${res.status}: ${await res.text()}`)
    return res.json()
  },

  async remove(name) {
    const res = await fetch(`${BASE}/api/images?name=${encodeURIComponent(name)}`, { method: 'DELETE', headers: authHeaders() })
    if (!res.ok) throw new Error(`delete ${name} → ${res.status}: ${await res.text()}`)
    return res.json()
  },
}

/**
 * Display panel update (Nextion shell .tft). The upload streams the raw file to the
 * device's filesystem; the device then flashes the panel itself — poll status().
 */
const panelUpdate = {
  status: (displayId) => request('GET', `/api/panel-update?display=${encodeURIComponent(displayId)}`),

  async upload(displayId, bytes) {
    const res = await fetch(`${BASE}/api/panel-update?display=${encodeURIComponent(displayId)}`, {
      method: 'POST',
      headers: authHeaders({ 'Content-Type': 'application/octet-stream' }),
      body: bytes,
    })
    if (!res.ok) {
      let msg = await res.text()
      try { msg = JSON.parse(msg).error || msg } catch { /* plain text */ }
      throw new Error(`panel update → ${res.status}: ${msg}`)
    }
    return res.json()
  },
}

export default {
  get:    (path)         => request('GET',    path),
  post:   (path, body)   => request('POST',   path, body),
  put:    (path, body)   => request('PUT',    path, body),
  delete: (path)         => request('DELETE', path),
  patch:  (path, body)   => request('PATCH',  path, body),
  fs,
  images,
  panelUpdate,
}
