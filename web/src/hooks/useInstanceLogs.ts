/**
 * WebSocket hook for live instance logs / parsed events.
 *
 * Backend wire shape: `{type: string, ts: number, data: object}`.
 * Auth is the session cookie attached on the upgrade request.
 *
 * Reconnect strategy:
 *   * On clean close (1000) — do NOT reconnect (intentional disconnect
 *     from caller, e.g. unmount).
 *   * On any other close — exponential backoff: 1s, 2s, 4s, 8s, capped
 *     at 30s. Resets on a successful connect.
 *
 * Buffer cap: we retain at most BUFFER_CAP events in memory; older
 * ones drop off the back. A consuming view that needs more history
 * should use the backend's `replay` command (sent via `send()`).
 */

import { useCallback, useEffect, useRef, useState } from 'react'

export type WsStatus = 'connecting' | 'open' | 'closed' | 'paused'

export type LogEvent = {
  type: string
  ts: number
  data: Record<string, unknown>
}

const BUFFER_CAP = 2000

type Options = {
  /** Cap on retained events. Defaults to 2000. */
  bufferCap?: number
  /** Set false to skip auto-reconnect entirely. */
  reconnect?: boolean
}

export function useInstanceLogs(
  instanceId: string | undefined,
  options: Options = {},
): {
  events: LogEvent[]
  status: WsStatus
  send: (msg: object) => void
  clear: () => void
  pause: () => void
  resume: () => void
} {
  const { bufferCap = BUFFER_CAP, reconnect = true } = options
  const [events, setEvents] = useState<LogEvent[]>([])
  const [status, setStatus] = useState<WsStatus>('connecting')
  const wsRef = useRef<WebSocket | null>(null)
  const reconnectAttemptRef = useRef(0)
  const reconnectTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null)
  const pausedRef = useRef(false)
  // Reconnect logic uses mutually-recursive refs to break the
  // declaration cycle that would otherwise pin both functions in their
  // declarations. The "ref → assign-after-declare" indirection is the
  // standard React pattern for this; see facebook/react#14790.
  const connectRef = useRef<() => void>(() => {})
  const scheduleReconnectRef = useRef<() => void>(() => {})

  const connect = useCallback(() => {
    if (!instanceId) return
    // Compute ws:// or wss:// based on the page protocol so the dev
    // proxy and the prod same-origin TLS hop both work.
    const proto = location.protocol === 'https:' ? 'wss:' : 'ws:'
    const url = `${proto}//${location.host}/ws/instance/${encodeURIComponent(instanceId)}/logs`

    setStatus('connecting')
    let ws: WebSocket
    try {
      ws = new WebSocket(url)
    } catch (err) {
      console.warn('useInstanceLogs: ws construction failed', err)
      setStatus('closed')
      scheduleReconnectRef.current()
      return
    }
    wsRef.current = ws

    ws.onopen = () => {
      reconnectAttemptRef.current = 0
      setStatus('open')
    }
    ws.onmessage = (ev) => {
      if (pausedRef.current) return
      if (typeof ev.data !== 'string') return
      let parsed: unknown
      try {
        parsed = JSON.parse(ev.data)
      } catch {
        return
      }
      if (
        !parsed ||
        typeof parsed !== 'object' ||
        !('type' in parsed) ||
        typeof (parsed as { type: unknown }).type !== 'string'
      ) {
        return
      }
      const evt = parsed as LogEvent
      setEvents((prev) => {
        const next = prev.length >= bufferCap ? prev.slice(prev.length - bufferCap + 1) : prev
        return [...next, evt]
      })
    }
    ws.onerror = () => {
      // onclose fires next; nothing to do here.
    }
    ws.onclose = (closeEv) => {
      wsRef.current = null
      setStatus('closed')
      if (closeEv.code === 1000 || !reconnect) return
      scheduleReconnectRef.current()
    }
  }, [instanceId, bufferCap, reconnect])

  const scheduleReconnect = useCallback(() => {
    if (reconnectTimerRef.current) return
    const attempt = reconnectAttemptRef.current
    reconnectAttemptRef.current = attempt + 1
    const delay = Math.min(1000 * 2 ** attempt, 30_000)
    reconnectTimerRef.current = setTimeout(() => {
      reconnectTimerRef.current = null
      connectRef.current()
    }, delay)
  }, [])

  // Keep refs in sync with the latest callbacks so the close-handler
  // closure (captured at WebSocket creation time) always calls the
  // up-to-date version. Done in an effect rather than in render so we
  // don't touch refs while React is computing the output.
  useEffect(() => {
    connectRef.current = connect
    scheduleReconnectRef.current = scheduleReconnect
  }, [connect, scheduleReconnect])

  useEffect(() => {
    if (!instanceId) return
    connectRef.current()
    return () => {
      if (reconnectTimerRef.current) {
        clearTimeout(reconnectTimerRef.current)
        reconnectTimerRef.current = null
      }
      const ws = wsRef.current
      if (ws) {
        wsRef.current = null
        try {
          ws.close(1000, 'unmount')
        } catch {
          // ignore
        }
      }
    }
  }, [instanceId])

  const send = useCallback((msg: object) => {
    const ws = wsRef.current
    if (!ws || ws.readyState !== WebSocket.OPEN) return
    try {
      ws.send(JSON.stringify(msg))
    } catch {
      // ignore
    }
  }, [])

  const clear = useCallback(() => setEvents([]), [])
  const pause = useCallback(() => {
    pausedRef.current = true
    setStatus('paused')
  }, [])
  const resume = useCallback(() => {
    pausedRef.current = false
    setStatus(wsRef.current?.readyState === WebSocket.OPEN ? 'open' : 'connecting')
  }, [])

  return { events, status, send, clear, pause, resume }
}
