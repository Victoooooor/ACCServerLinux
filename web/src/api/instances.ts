/**
 * Instance lifecycle API wrappers.
 *
 * Response shapes are validated through zod. The InstanceConfig fields
 * are validated by the per-section schemas in `@/schemas` — we re-use
 * them here so the wire-shape and the form-shape can never drift.
 */

import { z } from 'zod'
import { apiDelete, apiGet, apiPost, apiPut } from './client'
import { InstanceSchema, type InstanceConfig } from '@/schemas'

export const InstanceStatusSchema = z.enum([
  'created',
  'running',
  'paused',
  'stopped',
  'starting',
  'stopping',
  'error',
])
export type InstanceStatus = z.infer<typeof InstanceStatusSchema>

export const InstanceSummarySchema = z.object({
  id: z.string(),
  name: z.string(),
  status: z.string(),
  udpPort: z.number().int(),
  tcpPort: z.number().int(),
  createdAt: z.number().int(),
  ownerUsername: z.string().nullable().optional(),
})
export type InstanceSummary = z.infer<typeof InstanceSummarySchema>

export const InstanceDetailSchema = InstanceSummarySchema.extend({
  config: InstanceSchema,
  containerId: z.string().nullable().optional(),
  sidecarContainerId: z.string().nullable().optional(),
})
export type InstanceDetail = z.infer<typeof InstanceDetailSchema>

const InstancesListResponseSchema = z.object({
  instances: z.array(InstanceSummarySchema),
})

const ConfigEnvelopeSchema = z.object({
  config: InstanceSchema,
})

const StatusOkSchema = z.object({
  status: z.string(),
})

export type CreateInstanceRequest = {
  name: string
  config: InstanceConfig
  idleTimeoutSeconds?: number
  pollRateSeconds?: number
}

export type UpdateConfigRequest = {
  config: InstanceConfig
}

export async function listInstances(): Promise<InstanceSummary[]> {
  const raw = await apiGet<unknown>('/instances')
  return InstancesListResponseSchema.parse(raw).instances
}

export async function getInstance(id: string): Promise<InstanceDetail> {
  const raw = await apiGet<unknown>(`/instances/${id}`)
  return InstanceDetailSchema.parse(raw)
}

export async function createInstance(body: CreateInstanceRequest): Promise<InstanceDetail> {
  const raw = await apiPost<unknown, CreateInstanceRequest>('/instances', body)
  return InstanceDetailSchema.parse(raw)
}

export async function deleteInstance(id: string): Promise<void> {
  // 204 No Content — apiDelete returns undefined for those.
  await apiDelete<void>(`/instances/${id}`)
}

async function lifecycle(id: string, verb: 'start' | 'pause' | 'wake' | 'stop'): Promise<void> {
  const raw = await apiPost<unknown, undefined>(`/instances/${id}/${verb}`)
  StatusOkSchema.parse(raw)
}

export const startInstance = (id: string) => lifecycle(id, 'start')
export const pauseInstance = (id: string) => lifecycle(id, 'pause')
export const wakeInstance = (id: string) => lifecycle(id, 'wake')
export const stopInstance = (id: string) => lifecycle(id, 'stop')

export async function getInstanceConfig(id: string): Promise<InstanceConfig> {
  const raw = await apiGet<unknown>(`/instances/${id}/config`)
  return ConfigEnvelopeSchema.parse(raw).config
}

export async function updateInstanceConfig(id: string, config: InstanceConfig): Promise<void> {
  const raw = await apiPut<unknown, UpdateConfigRequest>(`/instances/${id}/config`, { config })
  StatusOkSchema.parse(raw)
}
