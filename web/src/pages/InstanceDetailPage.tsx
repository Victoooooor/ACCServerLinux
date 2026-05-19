/**
 * Instance detail — tabs for Overview / Config / Logs / Events.
 *
 * Logs and Events both consume the same WebSocket; Logs renders raw
 * envelopes in a monospace console, Events parses the structured
 * payload for high-value rows (lap completed, weather, session change,
 * chat, dead connection).
 *
 * Config tab toggles between read-only (formatted JSON-ish display) and
 * editable form (reuses InstanceConfigForm in lockMetadata mode).
 * Editing is only allowed when status ∈ {stopped, paused, created}.
 */

import { useEffect, useMemo, useRef, useState } from 'react'
import { useNavigate, useParams } from 'react-router-dom'
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query'
import {
  Pause,
  Play,
  PowerOff,
  RotateCw,
  Trash2,
  ArrowLeft,
  Pencil,
  StopCircle,
  PlayCircle,
  Eraser,
} from 'lucide-react'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { Input } from '@/components/ui/input'
import { Badge } from '@/components/ui/badge'
import StatusBadge from '@/components/StatusBadge'
import ConfirmDialog from '@/components/ConfirmDialog'
import {
  deleteInstance,
  getInstance,
  pauseInstance,
  startInstance,
  stopInstance,
  updateInstanceConfig,
  wakeInstance,
  type InstanceDetail,
} from '@/api/instances'
import { ApiError } from '@/api/client'
import { useInstanceLogs, type LogEvent } from '@/hooks/useInstanceLogs'
import { useAuthStore, roleAtLeast } from '@/stores/authStore'
import { toast } from 'sonner'
import { formatEpochMs, formatEpochSec, truncate } from '@/lib/format'
import { InstanceSchema } from '@/schemas'
import InstanceConfigForm, { type InstanceFormValues } from '@/components/InstanceConfigForm'

const EDITABLE_STATUSES = new Set(['created', 'stopped', 'paused'])

export default function InstanceDetailPage(): React.ReactElement {
  const { id = '' } = useParams<{ id: string }>()
  const navigate = useNavigate()
  const qc = useQueryClient()
  const user = useAuthStore((s) => s.user)
  const canManage = roleAtLeast(user?.role, 'mod')
  const canDelete = roleAtLeast(user?.role, 'admin')

  const detailQ = useQuery({
    queryKey: ['instance', id] as const,
    queryFn: () => getInstance(id),
    enabled: !!id,
    refetchInterval: 15_000,
  })

  const lifecycleFn = (verb: 'start' | 'pause' | 'wake' | 'stop') => async () => {
    const fn = verb === 'start' ? startInstance : verb === 'pause' ? pauseInstance : verb === 'wake' ? wakeInstance : stopInstance
    await fn(id)
  }

  const lifecycle = useMutation({
    mutationFn: ({ verb }: { verb: 'start' | 'pause' | 'wake' | 'stop' }) => lifecycleFn(verb)(),
    onSuccess: (_void, vars) => {
      toast.success(`Instance ${vars.verb} sent`)
      qc.invalidateQueries({ queryKey: ['instance', id] })
      qc.invalidateQueries({ queryKey: ['instances'] })
    },
    onError: (err, vars) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`${vars.verb} failed: ${msg}`)
    },
  })

  const removal = useMutation({
    mutationFn: () => deleteInstance(id),
    onSuccess: () => {
      toast.success('Instance deleted')
      qc.invalidateQueries({ queryKey: ['instances'] })
      navigate('/', { replace: true })
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`Delete failed: ${msg}`)
    },
  })

  const [confirmStop, setConfirmStop] = useState(false)
  const [confirmDelete, setConfirmDelete] = useState(false)

  if (!id) {
    return (
      <div className="p-6">
        <p className="text-destructive text-sm">Missing instance id.</p>
      </div>
    )
  }

  const errorMsg = detailQ.error
    ? detailQ.error instanceof ApiError
      ? (detailQ.error.serverMessage() ?? detailQ.error.message)
      : String(detailQ.error)
    : null

  const detail = detailQ.data

  return (
    <div className="space-y-6 p-6">
      <div className="flex items-start justify-between gap-4">
        <div className="space-y-1">
          <Button
            type="button"
            variant="ghost"
            size="sm"
            onClick={() => navigate('/')}
            className="-ml-2"
          >
            <ArrowLeft className="size-4" />
            Back
          </Button>
          <h1 className="font-heading text-2xl font-semibold tracking-tight">
            {detail?.name ?? id}
          </h1>
          {detail && (
            <div className="text-muted-foreground flex items-center gap-2 text-xs">
              <StatusBadge status={detail.status} />
              <span className="font-mono">
                UDP {detail.udpPort} · TCP {detail.tcpPort}
              </span>
              {detail.ownerUsername && <span>· owner {detail.ownerUsername}</span>}
            </div>
          )}
        </div>
        {detail && canManage && (
          <div className="flex flex-wrap justify-end gap-2">
            <Button
              type="button"
              size="sm"
              onClick={() => lifecycle.mutate({ verb: 'start' })}
              disabled={lifecycle.isPending || detail.status === 'running'}
            >
              <Play className="size-3.5" />
              Start
            </Button>
            <Button
              type="button"
              size="sm"
              variant="outline"
              onClick={() => lifecycle.mutate({ verb: 'pause' })}
              disabled={lifecycle.isPending || detail.status !== 'running'}
            >
              <Pause className="size-3.5" />
              Pause
            </Button>
            <Button
              type="button"
              size="sm"
              variant="outline"
              onClick={() => lifecycle.mutate({ verb: 'wake' })}
              disabled={lifecycle.isPending || detail.status !== 'paused'}
            >
              <RotateCw className="size-3.5" />
              Wake
            </Button>
            <Button
              type="button"
              size="sm"
              variant="destructive"
              onClick={() => setConfirmStop(true)}
              disabled={
                lifecycle.isPending ||
                detail.status === 'stopped' ||
                detail.status === 'created'
              }
            >
              <PowerOff className="size-3.5" />
              Stop
            </Button>
            {canDelete && (
              <Button
                type="button"
                size="sm"
                variant="destructive"
                onClick={() => setConfirmDelete(true)}
                disabled={removal.isPending}
              >
                <Trash2 className="size-3.5" />
                Delete
              </Button>
            )}
          </div>
        )}
      </div>

      {errorMsg && (
        <Card>
          <CardContent className="text-destructive py-4 text-sm">{errorMsg}</CardContent>
        </Card>
      )}

      {detail && (
        <Tabs defaultValue="overview" className="w-full">
          <TabsList>
            <TabsTrigger value="overview">Overview</TabsTrigger>
            <TabsTrigger value="config">Config</TabsTrigger>
            <TabsTrigger value="logs">Logs</TabsTrigger>
            <TabsTrigger value="events">Events</TabsTrigger>
          </TabsList>
          <TabsContent value="overview">
            <OverviewPanel detail={detail} />
          </TabsContent>
          <TabsContent value="config">
            <ConfigPanel detail={detail} canEdit={canManage} />
          </TabsContent>
          <TabsContent value="logs">
            <LogsPanel instanceId={id} />
          </TabsContent>
          <TabsContent value="events">
            <EventsPanel instanceId={id} />
          </TabsContent>
        </Tabs>
      )}

      <ConfirmDialog
        open={confirmStop}
        onOpenChange={setConfirmStop}
        title="Stop instance?"
        description="In-progress sessions will be terminated."
        destructive
        confirmLabel="Stop"
        pending={lifecycle.isPending}
        onConfirm={() => {
          setConfirmStop(false)
          lifecycle.mutate({ verb: 'stop' })
        }}
      />

      <ConfirmDialog
        open={confirmDelete}
        onOpenChange={setConfirmDelete}
        title="Delete instance?"
        description={
          detail
            ? `“${detail.name}” will be removed permanently along with its container and on-disk config.`
            : ''
        }
        destructive
        confirmLabel="Delete"
        pending={removal.isPending}
        onConfirm={() => {
          setConfirmDelete(false)
          removal.mutate()
        }}
      />
    </div>
  )
}

// ---------------------------------------------------------------------------
// Overview tab
// ---------------------------------------------------------------------------

function OverviewPanel({ detail }: { detail: InstanceDetail }): React.ReactElement {
  const [showContainerId, setShowContainerId] = useState(false)
  return (
    <div className="grid gap-4 pt-4 md:grid-cols-2">
      <Card>
        <CardHeader>
          <CardTitle>Lifecycle</CardTitle>
        </CardHeader>
        <CardContent className="space-y-3 text-sm">
          <Row label="Status" value={<StatusBadge status={detail.status} />} />
          <Row label="Created" value={formatEpochSec(detail.createdAt)} />
          <Row label="Owner" value={detail.ownerUsername ?? '—'} />
        </CardContent>
      </Card>
      <Card>
        <CardHeader>
          <CardTitle>Networking</CardTitle>
        </CardHeader>
        <CardContent className="space-y-3 text-sm">
          <Row label="UDP port" value={<span className="font-mono">{detail.udpPort}</span>} />
          <Row label="TCP port" value={<span className="font-mono">{detail.tcpPort}</span>} />
          <Row
            label="Lobby"
            value={
              detail.config.configuration.registerToLobby === 1 ? (
                <Badge variant="success">Public</Badge>
              ) : (
                <Badge variant="muted">LAN only</Badge>
              )
            }
          />
        </CardContent>
      </Card>
      <Card className="md:col-span-2">
        <CardHeader>
          <CardTitle>Docker</CardTitle>
        </CardHeader>
        <CardContent className="space-y-3 text-sm">
          <Row
            label="Container id"
            value={
              <button
                type="button"
                onClick={() => setShowContainerId((v) => !v)}
                className="hover:text-foreground text-muted-foreground font-mono text-xs underline-offset-4 hover:underline"
                aria-expanded={showContainerId}
              >
                {detail.containerId
                  ? showContainerId
                    ? detail.containerId
                    : truncate(detail.containerId, 14)
                  : '—'}
              </button>
            }
          />
          <Row
            label="Lazytainer sidecar"
            value={
              <span className="font-mono text-xs text-muted-foreground">
                {detail.sidecarContainerId
                  ? truncate(detail.sidecarContainerId, 14)
                  : '—'}
              </span>
            }
          />
        </CardContent>
      </Card>
    </div>
  )
}

function Row({ label, value }: { label: string; value: React.ReactNode }) {
  return (
    <div className="flex items-center justify-between gap-3">
      <span className="text-muted-foreground text-xs uppercase tracking-wide">{label}</span>
      <span>{value}</span>
    </div>
  )
}

// ---------------------------------------------------------------------------
// Config tab
// ---------------------------------------------------------------------------

function ConfigPanel({
  detail,
  canEdit,
}: {
  detail: InstanceDetail
  canEdit: boolean
}): React.ReactElement {
  const qc = useQueryClient()
  const [editing, setEditing] = useState(false)
  const editingAllowed = canEdit && EDITABLE_STATUSES.has(detail.status)

  const mutation = useMutation({
    mutationFn: (values: InstanceFormValues) =>
      // Re-parse so any defaulted fields land at their output type.
      updateInstanceConfig(detail.id, InstanceSchema.parse(values.config)),
    onSuccess: () => {
      toast.success('Config saved')
      qc.invalidateQueries({ queryKey: ['instance', detail.id] })
      setEditing(false)
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`Save failed: ${msg}`)
    },
  })

  if (editing) {
    return (
      <div className="space-y-4 pt-4">
        <div className="flex items-center justify-between">
          <p className="text-muted-foreground text-xs">
            Editing config. Only saved when you press Save.
          </p>
          <Button
            type="button"
            variant="ghost"
            size="sm"
            onClick={() => setEditing(false)}
            disabled={mutation.isPending}
          >
            Cancel
          </Button>
        </div>
        <InstanceConfigForm
          initialValues={{
            name: detail.name,
            idleTimeoutSeconds: undefined,
            config: detail.config,
          }}
          lockMetadata
          submitting={mutation.isPending}
          submitLabel="Save changes"
          onSubmit={(values) => mutation.mutate(values)}
        />
      </div>
    )
  }

  return (
    <div className="space-y-4 pt-4">
      <div className="flex items-center justify-between">
        <p className="text-muted-foreground text-xs">
          Read-only view of the on-disk JSON. Editing requires the instance to be stopped,
          paused, or freshly created.
        </p>
        {canEdit && (
          <Button
            type="button"
            size="sm"
            onClick={() => setEditing(true)}
            disabled={!editingAllowed}
            title={
              editingAllowed
                ? undefined
                : `Cannot edit while status is ${detail.status}`
            }
          >
            <Pencil className="size-3.5" />
            Edit
          </Button>
        )}
      </div>
      <div className="space-y-3">
        {(
          [
            ['configuration', detail.config.configuration],
            ['settings', detail.config.settings],
            ['event', detail.config.event],
            ['eventRules', detail.config.eventRules],
            ['entrylist', detail.config.entrylist],
            ['assistRules', detail.config.assistRules],
            ['bop', detail.config.bop],
          ] as const
        ).map(([key, value]) => (
          <CollapsibleJson key={key} title={`${key}.json`} value={value} />
        ))}
      </div>
    </div>
  )
}

function CollapsibleJson({ title, value }: { title: string; value: unknown }) {
  const [open, setOpen] = useState(false)
  return (
    <details
      className="group rounded-md border bg-card"
      open={open}
      onToggle={(e) => setOpen((e.target as HTMLDetailsElement).open)}
    >
      <summary className="hover:bg-muted/40 flex cursor-pointer items-center justify-between gap-2 rounded-md px-3 py-2 text-sm font-medium select-none">
        <span className="font-mono">{title}</span>
        <span className="text-muted-foreground text-xs">{open ? 'collapse' : 'expand'}</span>
      </summary>
      <pre className="bg-muted/30 overflow-x-auto px-3 py-2 font-mono text-xs">
        {JSON.stringify(value, null, 2)}
      </pre>
    </details>
  )
}

// ---------------------------------------------------------------------------
// Logs tab
// ---------------------------------------------------------------------------

function LogsPanel({ instanceId }: { instanceId: string }): React.ReactElement {
  const { events, status, clear, pause, resume } = useInstanceLogs(instanceId)
  const [autoscroll, setAutoscroll] = useState(true)
  const [filter, setFilter] = useState('')
  const consoleRef = useRef<HTMLDivElement | null>(null)

  const filteredText = useMemo(() => {
    const f = filter.trim().toLowerCase()
    const lines: string[] = []
    for (const ev of events) {
      const line = `${new Date(ev.ts).toLocaleTimeString()} ${ev.type} ${JSON.stringify(
        ev.data ?? {},
      )}`
      if (!f || line.toLowerCase().includes(f)) lines.push(line)
    }
    return lines.join('\n')
  }, [events, filter])

  useEffect(() => {
    if (!autoscroll) return
    const el = consoleRef.current
    if (!el) return
    el.scrollTop = el.scrollHeight
  }, [filteredText, autoscroll])

  return (
    <div className="space-y-3 pt-4">
      <div className="flex flex-wrap items-center gap-2">
        <Badge
          variant={status === 'open' ? 'success' : status === 'paused' ? 'warning' : 'muted'}
        >
          {status}
        </Badge>
        <Input
          placeholder="Filter (substring)"
          value={filter}
          onChange={(e) => setFilter(e.target.value)}
          className="max-w-sm"
        />
        <Button
          type="button"
          variant="outline"
          size="sm"
          onClick={() => (status === 'paused' ? resume() : pause())}
        >
          {status === 'paused' ? (
            <>
              <PlayCircle className="size-3.5" />
              Resume
            </>
          ) : (
            <>
              <StopCircle className="size-3.5" />
              Pause
            </>
          )}
        </Button>
        <Button type="button" variant="outline" size="sm" onClick={clear}>
          <Eraser className="size-3.5" />
          Clear
        </Button>
        <label className="ml-auto flex items-center gap-2 text-xs">
          <input
            type="checkbox"
            checked={autoscroll}
            onChange={(e) => setAutoscroll(e.target.checked)}
            className="size-3.5"
          />
          Auto-scroll
        </label>
      </div>
      <div
        ref={consoleRef}
        className="bg-muted/30 max-h-[60vh] min-h-[300px] overflow-auto rounded-md border p-3 font-mono text-xs whitespace-pre-wrap"
      >
        {events.length === 0
          ? 'Waiting for events…'
          : filteredText || '(no matches for current filter)'}
      </div>
    </div>
  )
}

// ---------------------------------------------------------------------------
// Events tab
// ---------------------------------------------------------------------------

const STRUCTURED_TYPES = new Set<string>([
  'lap',
  'lap_completed',
  'session_changed',
  'session_phase_changed',
  'session_update',
  'track',
  'new_connection',
  'dead_connection',
  'chat',
  'lobby_connection_succeeded',
  'lobby_connection_failed',
  'nr_clients_online',
])

function EventsPanel({ instanceId }: { instanceId: string }): React.ReactElement {
  const { events, status } = useInstanceLogs(instanceId)
  const [filter, setFilter] = useState('')

  const rows = useMemo(() => {
    const filtered = events.filter((e) => STRUCTURED_TYPES.has(e.type))
    if (!filter) return filtered
    const f = filter.toLowerCase()
    return filtered.filter((e) => e.type.toLowerCase().includes(f))
  }, [events, filter])

  return (
    <div className="space-y-3 pt-4">
      <div className="flex flex-wrap items-center gap-2">
        <Badge variant={status === 'open' ? 'success' : 'muted'}>{status}</Badge>
        <Input
          placeholder="Filter by event type (e.g. lap)"
          value={filter}
          onChange={(e) => setFilter(e.target.value)}
          className="max-w-sm"
        />
        <span className="text-muted-foreground text-xs">{rows.length} events</span>
      </div>
      <Card>
        <CardContent className="max-h-[60vh] overflow-auto p-0">
          {rows.length === 0 ? (
            <div className="text-muted-foreground p-6 text-center text-sm">
              No structured events yet.
            </div>
          ) : (
            <table className="w-full text-xs">
              <thead className="bg-muted/40 sticky top-0">
                <tr>
                  <th className="px-3 py-2 text-left font-medium">Time</th>
                  <th className="px-3 py-2 text-left font-medium">Type</th>
                  <th className="px-3 py-2 text-left font-medium">Detail</th>
                </tr>
              </thead>
              <tbody>
                {rows.map((ev, i) => (
                  <tr key={`${ev.ts}-${i}`} className="border-t">
                    <td className="text-muted-foreground px-3 py-1.5 font-mono">
                      {formatEpochMs(ev.ts)}
                    </td>
                    <td className="px-3 py-1.5 font-mono">{ev.type}</td>
                    <td className="px-3 py-1.5 font-mono">{summarizeEvent(ev)}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}
        </CardContent>
      </Card>
    </div>
  )
}

function summarizeEvent(ev: LogEvent): string {
  const data = ev.data ?? {}
  // Compose a short, type-specific summary instead of dumping JSON.
  try {
    switch (ev.type) {
      case 'lap':
      case 'lap_completed': {
        const carId = (data as { carId?: number }).carId
        const lapTime = (data as { lapTime?: string; lapTimeMs?: number }).lapTime ??
          ((data as { lapTimeMs?: number }).lapTimeMs ?? 0)
        return `car ${carId ?? '?'} lap ${lapTime}`
      }
      case 'session_changed':
        return `${String((data as { oldSession?: string }).oldSession ?? '?')} → ${String(
          (data as { newSession?: string }).newSession ?? '?',
        )}`
      case 'session_phase_changed':
        return `${String((data as { oldPhase?: string }).oldPhase ?? '?')} → ${String(
          (data as { newPhase?: string }).newPhase ?? '?',
        )} (${String((data as { sessionType?: string }).sessionType ?? '?')})`
      case 'session_update':
        return `${String((data as { sessionType?: string }).sessionType ?? '?')}-${String(
          (data as { sessionPhase?: string }).sessionPhase ?? '?',
        )} ${(data as { remainingMinutes?: number }).remainingMinutes ?? 0}m`
      case 'track':
        return String((data as { track?: string }).track ?? '?')
      case 'new_connection':
        return `${(data as { driverName?: string }).driverName ?? '?'} car ${
          (data as { carModel?: number }).carModel ?? '?'
        }`
      case 'dead_connection':
        return `conn ${(data as { connectionId?: number }).connectionId ?? '?'}`
      case 'chat':
        return `${(data as { driverName?: string }).driverName ?? '?'}: ${
          (data as { message?: string }).message ?? ''
        }`
      case 'nr_clients_online':
        return `${(data as { clients?: number }).clients ?? 0} clients`
      default:
        return JSON.stringify(data)
    }
  } catch {
    return JSON.stringify(data)
  }
}
