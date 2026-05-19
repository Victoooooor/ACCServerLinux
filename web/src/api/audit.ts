/**
 * Audit-log read API. Speculative client for an /api/audit endpoint
 * that's not yet implemented backend-side — the consuming page tolerates
 * 404/501 so we can ship the UI ahead of the backend.
 *
 * Shape is derived from `audit_log` table (db/repositories/audit_repo.hpp):
 *   id, userId?, action, resource?, ip?, ts, details (parsed JSON).
 */

import { z } from 'zod'
import { apiGet } from './client'

export const AuditEntrySchema = z.object({
  id: z.number().int(),
  userId: z.number().int().nullable().optional(),
  username: z.string().nullable().optional(),
  action: z.string(),
  resource: z.string().nullable().optional(),
  ip: z.string().nullable().optional(),
  ts: z.number().int(),
  details: z.unknown().optional(),
})
export type AuditEntry = z.infer<typeof AuditEntrySchema>

const AuditListResponseSchema = z.object({
  entries: z.array(AuditEntrySchema),
  total: z.number().int().optional(),
})

export type ListAuditQuery = {
  page?: number
  pageSize?: number
  action?: string
  user?: string
  resource?: string
}

export async function listAudit(q: ListAuditQuery = {}): Promise<{
  entries: AuditEntry[]
  total?: number
}> {
  const raw = await apiGet<unknown>('/audit', {
    query: {
      page: q.page,
      pageSize: q.pageSize,
      action: q.action,
      user: q.user,
      resource: q.resource,
    },
  })
  return AuditListResponseSchema.parse(raw)
}
