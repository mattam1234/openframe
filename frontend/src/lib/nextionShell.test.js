import { describe, expect, it } from 'vitest'
import {
  describePanelUpdate,
  formatFontHeights,
  panelUpdateFinished,
  parseFontHeights,
} from './nextionShell'

describe('parseFontHeights', () => {
  it('accepts commas, spaces and semicolons', () => {
    expect(parseFontHeights('16, 24 32;40')).toEqual([16, 24, 32, 40])
  })
  it('drops out-of-range and non-numeric entries', () => {
    expect(parseFontHeights('0, 14, 300, abc, 20.5, 28')).toEqual([14, 28])
  })
  it('returns an empty list for empty input', () => {
    expect(parseFontHeights('')).toEqual([])
    expect(parseFontHeights(undefined)).toEqual([])
  })
})

describe('formatFontHeights', () => {
  it('round-trips with parseFontHeights', () => {
    expect(parseFontHeights(formatFontHeights([14, 16, 20]))).toEqual([14, 16, 20])
  })
  it('is empty for a missing list', () => {
    expect(formatFontHeights(undefined)).toBe('')
  })
})

describe('panel update status', () => {
  it('describes progress and errors', () => {
    expect(describePanelUpdate({ state: 'uploading', progress: 42, message: 'uploading' })).toBe('Uploading 42%')
    expect(describePanelUpdate({ state: 'error', message: 'no ack' })).toBe('Failed: no ack')
  })
  it('knows when it is finished', () => {
    expect(panelUpdateFinished({ state: 'done' })).toBe(true)
    expect(panelUpdateFinished({ state: 'error' })).toBe(true)
    expect(panelUpdateFinished({ state: 'uploading' })).toBe(false)
    expect(panelUpdateFinished(null)).toBe(false)
  })
})
