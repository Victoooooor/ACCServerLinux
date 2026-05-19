/**
 * Audit log — paginated table of recent audit entries.
 *
 * Backend endpoint isn't shipped yet; the page handles 404/501 by
 * rendering a "not available" notice rather than a hard crash.
 */

import { useMemo, useState } from 'react'
import { useQuery, keepPreviousData } from '@tanstack/react-query'
import { ChevronLeft, ChevronRight } from 'lucide-react'
import { Button } from '@/components/ui/button'
import { Card, CardContent } from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import { Badge } from '@/components/ui/badge'
import { listAudit, type AuditEntry } from '@/api/audit'
import { ApiError } from '@/api/client'
import { formatEpochSec } from '@/lib/format'

const PAGE_SIZE = 20

export default function AuditLogPage(): React.ReactElement {
  const [page, setPage] = useState(1)
  const [action, setAction] = useState('')
  const [userFilter, setUserFilter] = useState('')
  const [resource, setResource] = useState('')

  const query = useQuery({
    queryKey: ['audit', page, action, userFilter, resource] as const,
    queryFn: () =>
      listAudit({
        page,
        pageSize: PAGE_SIZE,
        action: action || undefined,
        user: userFilter || undefined,
        resource: resource || undefined,
      }),
    placeholderData: keepPreviousData,
  })

  const errorMsg = useMemo(() => {
    const err = query.error
    if (!err) return null
    if (err instanceof ApiError) {
      if (err.status === 404 || err.status === 501) {
        return `Audit endpoint not yet implemented on the backend (HTTP ${err.status}).`
      }
      return err.serverMessage() ?? err.message
    }
    return String(err)
  }, [query.error])

  const entries = query.data?.entries ?? []
  const total = query.data?.total
  const totalPages = total ? Math.max(1, Math.ceil(total / PAGE_SIZE)) : undefined

  return (
    <div className="space-y-6 p-6">
      <div>
        <h1 className="font-heading text-2xl font-semibold tracking-tight">Audit log</h1>
        <p className="text-muted-foreground mt-1 text-sm">
          Append-only record of every state-changing action.
        </p>
      </div>

      <Card>
        <CardContent className="grid gap-3 py-3 md:grid-cols-4">
          <div className="space-y-1">
            <Label htmlFor="af-action" className="text-xs">
              Action
            </Label>
            <Input
              id="af-action"
              value={action}
              onChange={(e) => {
                setPage(1)
                setAction(e.target.value)
              }}
              placeholder="e.g. instance.create"
            />
          </div>
          <div className="space-y-1">
            <Label htmlFor="af-user" className="text-xs">
              User
            </Label>
            <Input
              id="af-user"
              value={userFilter}
              onChange={(e) => {
                setPage(1)
                setUserFilter(e.target.value)
              }}
              placeholder="username"
            />
          </div>
          <div className="space-y-1">
            <Label htmlFor="af-resource" className="text-xs">
              Resource
            </Label>
            <Input
              id="af-resource"
              value={resource}
              onChange={(e) => {
                setPage(1)
                setResource(e.target.value)
              }}
              placeholder="e.g. instance:abc"
            />
          </div>
        </CardContent>
      </Card>

      {errorMsg && (
        <Card>
          <CardContent className="text-destructive py-4 text-sm">{errorMsg}</CardContent>
        </Card>
      )}

      <Card>
        <CardContent className="p-0">
          {query.isLoading ? (
            <div className="text-muted-foreground p-8 text-center text-sm">Loading…</div>
          ) : entries.length === 0 && !errorMsg ? (
            <div className="text-muted-foreground p-8 text-center text-sm">No entries.</div>
          ) : entries.length > 0 ? (
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>Time</TableHead>
                  <TableHead>Action</TableHead>
                  <TableHead>Resource</TableHead>
                  <TableHead>User</TableHead>
                  <TableHead>IP</TableHead>
                  <TableHead>Details</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                {entries.map((e) => (
                  <AuditRow key={e.id} entry={e} />
                ))}
              </TableBody>
            </Table>
          ) : null}
        </CardContent>
      </Card>

      <div className="flex items-center justify-end gap-2">
        <span className="text-muted-foreground text-xs">
          Page {page}
          {totalPages ? ` of ${totalPages}` : ''}
        </span>
        <Button
          type="button"
          variant="outline"
          size="sm"
          disabled={page <= 1 || query.isFetching}
          onClick={() => setPage((p) => Math.max(1, p - 1))}
        >
          <ChevronLeft className="size-3.5" />
          Prev
        </Button>
        <Button
          type="button"
          variant="outline"
          size="sm"
          disabled={
            query.isFetching ||
            (totalPages ? page >= totalPages : entries.length < PAGE_SIZE)
          }
          onClick={() => setPage((p) => p + 1)}
        >
          Next
          <ChevronRight className="size-3.5" />
        </Button>
      </div>
    </div>
  )
}

function AuditRow({ entry }: { entry: AuditEntry }): React.ReactElement {
  const [open, setOpen] = useState(false)
  const detailStr = useMemo(() => {
    if (entry.details === undefined || entry.details === null) return ''
    try {
      return JSON.stringify(entry.details, null, 2)
    } catch {
      return String(entry.details)
    }
  }, [entry.details])
  const hasDetails = detailStr.length > 0 && detailStr !== '{}'
  const failed = entry.action.endsWith('_failed') || entry.action.includes('failed')

  return (
    <>
      <TableRow>
        <TableCell className="text-muted-foreground text-xs">
          {formatEpochSec(entry.ts)}
        </TableCell>
        <TableCell>
          <Badge variant={failed ? 'destructive' : 'muted'} className="font-mono">
            {entry.action}
          </Badge>
        </TableCell>
        <TableCell className="font-mono text-xs">{entry.resource ?? '—'}</TableCell>
        <TableCell className="text-xs">
          {entry.username ?? (entry.userId != null ? `#${entry.userId}` : '—')}
        </TableCell>
        <TableCell className="font-mono text-xs">{entry.ip ?? '—'}</TableCell>
        <TableCell className="text-xs">
          {hasDetails ? (
            <Button
              type="button"
              variant="ghost"
              size="xs"
              onClick={() => setOpen((v) => !v)}
              aria-expanded={open}
            >
              {open ? 'Hide' : 'Show'}
            </Button>
          ) : (
            <span className="text-muted-foreground">—</span>
          )}
        </TableCell>
      </TableRow>
      {open && hasDetails && (
        <TableRow>
          <TableCell colSpan={6} className="bg-muted/20 p-0">
            <pre className="overflow-x-auto px-3 py-2 font-mono text-xs whitespace-pre-wrap">
              {detailStr}
            </pre>
          </TableCell>
        </TableRow>
      )}
    </>
  )
}
