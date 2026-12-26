import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { startVisiblePoll } from './visiblePoll'

// Minimal stand-in for `document`: a hidden flag plus visibilitychange events.
function fakeDoc() {
  const listeners = new Set()
  return {
    hidden: false,
    addEventListener: (_, cb) => listeners.add(cb),
    removeEventListener: (_, cb) => listeners.delete(cb),
    setHidden(v) { this.hidden = v; listeners.forEach((cb) => cb()) },
    listeners,
  }
}

describe('startVisiblePoll', () => {
  beforeEach(() => vi.useFakeTimers())
  afterEach(() => vi.useRealTimers())

  it('polls on every interval while visible', async () => {
    const fn = vi.fn().mockResolvedValue()
    const stop = startVisiblePoll(fn, 1000, fakeDoc())
    await vi.advanceTimersByTimeAsync(5000)
    expect(fn).toHaveBeenCalledTimes(5)
    stop()
  })

  it('sends no requests while hidden and refreshes once on return', async () => {
    const doc = fakeDoc()
    const fn = vi.fn().mockResolvedValue()
    const stop = startVisiblePoll(fn, 1000, doc)
    doc.setHidden(true)
    await vi.advanceTimersByTimeAsync(60_000)
    expect(fn).toHaveBeenCalledTimes(0)
    doc.setHidden(false)
    await vi.advanceTimersByTimeAsync(0)
    expect(fn).toHaveBeenCalledTimes(1)
    stop()
  })

  it('does not stack requests when the device is slower than the interval', async () => {
    let resolve
    const fn = vi.fn(() => new Promise((r) => { resolve = r }))
    const stop = startVisiblePoll(fn, 300, fakeDoc())
    await vi.advanceTimersByTimeAsync(3000)
    expect(fn).toHaveBeenCalledTimes(1)
    resolve()
    await vi.advanceTimersByTimeAsync(300)
    expect(fn).toHaveBeenCalledTimes(2)
    stop()
  })

  it('stop() clears the timer and the listener', async () => {
    const doc = fakeDoc()
    const fn = vi.fn().mockResolvedValue()
    const stop = startVisiblePoll(fn, 1000, doc)
    stop()
    expect(doc.listeners.size).toBe(0)
    await vi.advanceTimersByTimeAsync(5000)
    expect(fn).not.toHaveBeenCalled()
  })
})
