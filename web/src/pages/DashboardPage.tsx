/**
 * Dashboard — list of instances with lifecycle actions.
 *
 * Layout reuses accweb's "icon-row card per server" idea but folds it
 * into a single table for density. Each row carries the same set of
 * verbs (start/pause/wake/stop/delete) and an internal link to the
 * detail page.
 *
 * Polling: TanStack Query re-fetches every 30s for status updates.
 */

import { useMemo, useState } from 'react'
import { Link, useNavigate } from 'react-router-dom'
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query'
import {
  Pause,
  Play,
  PowerOff,
  RotateCw,
  Server,
  Trash2,
  PlusCircle,
} from 'lucide-react'
import { Button } from '@/components/ui/button'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import { Card, CardContent } from '@/components/ui/card'
import {
  deleteInstance,
  listInstances,
  pauseInstance,
  startInstance,
  stopInstance,
  wakeInstance,
  type InstanceSummary,
} from '@/api/instances'
import { ApiError } from '@/api/client'
import { toast } from 'sonner'
import StatusBadge from '@/components/StatusBadge'
import { formatEpochSec } from '@/lib/format'
import { useAuthStore, roleAtLeast } from '@/stores/authStore'
import ConfirmDialog from '@/components/ConfirmDialog'

type LifecycleVerb = 'start' | 'pause' | 'wake' | 'stop'

const VERB_FN: Record<LifecycleVerb, (id: string) => Promise<void>> = {
  start: startInstance,
  pause: pauseInstance,
  wake: wakeInstance,
  stop: stopInstance,
}

export default function DashboardPage(): React.ReactElement {
  const user = useAuthStore((s) => s.user)
  const canManage = roleAtLeast(user?.role, 'mod')
  const canDelete = roleAtLeast(user?.role, 'admin')

  const navigate = useNavigate()
  const qc = useQueryClient()

  const query = useQuery({
    queryKey: ['instances'] as const,
    queryFn: listInstances,
    refetchInterval: 30_000,
  })

  const lifecycle = useMutation({
    mutationFn: async (vars: { id: string; verb: LifecycleVerb }) => {
      await VERB_FN[vars.verb](vars.id)
      return vars
    },
    onSuccess: (vars) => {
      toast.success(`Instance ${vars.verb} sent`)
      qc.invalidateQueries({ queryKey: ['instances'] })
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`Action failed: ${msg}`)
    },
  })

  const removal = useMutation({
    mutationFn: deleteInstance,
    onSuccess: () => {
      toast.success('Instance deleted')
      qc.invalidateQueries({ queryKey: ['instances'] })
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`Delete failed: ${msg}`)
    },
  })

  const [pendingDelete, setPendingDelete] = useState<InstanceSummary | null>(null)

  const errorMsg = useMemo(() => {
    const err = query.error
    if (!err) return null
    if (err instanceof ApiError) {
      if (err.status === 401) return 'Not signed in.'
      return err.serverMessage() ?? err.message
    }
    return String(err)
  }, [query.error])

  const instances = query.data ?? []

  return (
    <div className="space-y-6 p-6">
      <div className="flex items-end justify-between gap-4">
        <div>
          <h1 className="font-heading text-2xl font-semibold tracking-tight">Instances</h1>
          <p className="text-muted-foreground mt-1 text-sm">
            All ACC dedicated-server containers managed by this controller.
          </p>
        </div>
        {canManage && (
          <Button onClick={() => navigate('/instances/new')}>
            <PlusCircle className="size-4" />
            New instance
          </Button>
        )}
      </div>

      {errorMsg && (
        <Card>
          <CardContent className="text-destructive py-4 text-sm">{errorMsg}</CardContent>
        </Card>
      )}

      <Card>
        <CardContent className="p-0">
          {query.isLoading ? (
            <div className="text-muted-foreground p-8 text-center text-sm">Loading…</div>
          ) : instances.length === 0 ? (
            <EmptyState canManage={canManage} />
          ) : (
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>Name</TableHead>
                  <TableHead>Status</TableHead>
                  <TableHead>UDP</TableHead>
                  <TableHead>TCP</TableHead>
                  <TableHead>Owner</TableHead>
                  <TableHead>Created</TableHead>
                  <TableHead className="text-right">Actions</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                {instances.map((inst) => (
                  <TableRow key={inst.id}>
                    <TableCell>
                      <Link
                        to={`/instances/${inst.id}`}
                        className="hover:text-primary font-medium underline-offset-4 hover:underline"
                      >
                        {inst.name}
                      </Link>
                    </TableCell>
                    <TableCell>
                      <StatusBadge status={inst.status} />
                    </TableCell>
                    <TableCell className="font-mono text-xs">{inst.udpPort}</TableCell>
                    <TableCell className="font-mono text-xs">{inst.tcpPort}</TableCell>
                    <TableCell className="text-muted-foreground text-xs">
                      {inst.ownerUsername ?? '—'}
                    </TableCell>
                    <TableCell className="text-muted-foreground text-xs">
                      {formatEpochSec(inst.createdAt)}
                    </TableCell>
                    <TableCell className="text-right">
                      <div className="flex justify-end gap-1">
                        {canManage && (
                          <>
                            <ActionButton
                              icon={<Play className="size-3.5" />}
                              label="Start"
                              disabled={
                                lifecycle.isPending ||
                                inst.status === 'running' ||
                                inst.status === 'starting'
                              }
                              onClick={() =>
                                lifecycle.mutate({ id: inst.id, verb: 'start' })
                              }
                            />
                            <ActionButton
                              icon={<Pause className="size-3.5" />}
                              label="Pause"
                              disabled={lifecycle.isPending || inst.status !== 'running'}
                              onClick={() =>
                                lifecycle.mutate({ id: inst.id, verb: 'pause' })
                              }
                            />
                            <ActionButton
                              icon={<RotateCw className="size-3.5" />}
                              label="Wake"
                              disabled={lifecycle.isPending || inst.status !== 'paused'}
                              onClick={() =>
                                lifecycle.mutate({ id: inst.id, verb: 'wake' })
                              }
                            />
                            <ActionButton
                              icon={<PowerOff className="size-3.5" />}
                              label="Stop"
                              disabled={
                                lifecycle.isPending ||
                                inst.status === 'stopped' ||
                                inst.status === 'created'
                              }
                              onClick={() =>
                                lifecycle.mutate({ id: inst.id, verb: 'stop' })
                              }
                            />
                          </>
                        )}
                        {canDelete && (
                          <ActionButton
                            icon={<Trash2 className="size-3.5" />}
                            label="Delete"
                            destructive
                            disabled={removal.isPending}
                            onClick={() => setPendingDelete(inst)}
                          />
                        )}
                      </div>
                    </TableCell>
                  </TableRow>
                ))}
              </TableBody>
            </Table>
          )}
        </CardContent>
      </Card>

      <ConfirmDialog
        open={!!pendingDelete}
        onOpenChange={(open) => !open && setPendingDelete(null)}
        title="Delete instance?"
        description={
          pendingDelete
            ? `“${pendingDelete.name}” will be removed permanently along with its container and on-disk config.`
            : ''
        }
        destructive
        confirmLabel="Delete"
        pending={removal.isPending}
        onConfirm={() => {
          if (!pendingDelete) return
          const id = pendingDelete.id
          setPendingDelete(null)
          removal.mutate(id)
        }}
      />
    </div>
  )
}

function ActionButton({
  icon,
  label,
  disabled,
  onClick,
  destructive,
}: {
  icon: React.ReactNode
  label: string
  disabled?: boolean
  onClick: () => void
  destructive?: boolean
}): React.ReactElement {
  return (
    <Button
      type="button"
      variant={destructive ? 'destructive' : 'ghost'}
      size="icon-sm"
      title={label}
      aria-label={label}
      disabled={disabled}
      onClick={onClick}
    >
      {icon}
    </Button>
  )
}

function EmptyState({ canManage }: { canManage: boolean }) {
  return (
    <div className="text-muted-foreground flex flex-col items-center justify-center gap-3 p-12 text-center">
      <Server className="size-10 opacity-50" />
      <div>
        <p className="text-foreground text-sm font-medium">No instances yet</p>
        <p className="mt-1 text-xs">
          Create one to start spinning up ACC dedicated-server containers.
        </p>
      </div>
      {canManage && (
        <Button asChild>
          <Link to="/instances/new">
            <PlusCircle className="size-4" />
            New instance
          </Link>
        </Button>
      )}
    </div>
  )
}
