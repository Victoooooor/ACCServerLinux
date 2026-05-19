/**
 * Display helpers used across pages. Tiny, framework-agnostic.
 */

/** Format a unix-epoch seconds value as a locale date/time. */
export function formatEpochSec(sec: number | null | undefined): string {
  if (!sec) return '—'
  const d = new Date(sec * 1000)
  if (Number.isNaN(d.getTime())) return '—'
  return d.toLocaleString()
}

/** Format a unix-epoch milliseconds value as locale date/time. */
export function formatEpochMs(ms: number | null | undefined): string {
  if (!ms) return '—'
  const d = new Date(ms)
  if (Number.isNaN(d.getTime())) return '—'
  return d.toLocaleString()
}

/** Format duration in seconds as compact "1h 23m" / "45s". */
export function formatDuration(sec: number): string {
  if (sec < 60) return `${sec}s`
  if (sec < 3600) return `${Math.floor(sec / 60)}m ${sec % 60}s`
  const h = Math.floor(sec / 3600)
  const m = Math.floor((sec % 3600) / 60)
  return `${h}h ${m}m`
}

/** Truncate a string with ellipsis. Used for container ids. */
export function truncate(s: string, n: number): string {
  return s.length <= n ? s : s.slice(0, n) + '…'
}
