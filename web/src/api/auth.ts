/**
 * Auth + user-management API wrappers.
 *
 * Every response shape is validated through a zod schema, so the type
 * the UI consumes is the actual runtime shape — drift between backend
 * camelCase keys and the SPA cannot pass silently.
 */

import { z } from 'zod'
import { apiDelete, apiGet, apiPost } from './client'

export const RoleSchema = z.enum(['admin', 'mod', 'viewer'])
export type Role = z.infer<typeof RoleSchema>

export const UserSchema = z.object({
  id: z.number().int(),
  username: z.string(),
  role: RoleSchema,
  totpEnabled: z.boolean().optional().default(false),
  createdAt: z.number().int(),
  lastLogin: z.number().int().nullable().optional(),
})
export type User = z.infer<typeof UserSchema>

const LoginResponseSchema = z.object({
  user: UserSchema,
})

const UsersListResponseSchema = z.object({
  users: z.array(UserSchema),
})

const StatusOkSchema = z.object({
  status: z.string(),
})

export type LoginRequest = {
  username: string
  password: string
}

export type CreateUserRequest = {
  username: string
  password: string
  role: Role
}

export type ChangePasswordRequest = {
  password: string
}

export type ChangeRoleRequest = {
  role: Role
}

export async function login(body: LoginRequest): Promise<User> {
  const raw = await apiPost<unknown, LoginRequest>('/login', body)
  return LoginResponseSchema.parse(raw).user
}

export async function logout(): Promise<void> {
  await apiPost<unknown, undefined>('/logout')
}

export async function getMe(): Promise<User> {
  const raw = await apiGet<unknown>('/me')
  return UserSchema.parse(raw)
}

export async function listUsers(): Promise<User[]> {
  const raw = await apiGet<unknown>('/users')
  return UsersListResponseSchema.parse(raw).users
}

export async function createUser(body: CreateUserRequest): Promise<User> {
  const raw = await apiPost<unknown, CreateUserRequest>('/users', body)
  return UserSchema.parse(raw)
}

export async function deleteUser(id: number): Promise<void> {
  const raw = await apiDelete<unknown>(`/users/${id}`)
  // Backend returns {status: "ok"} — validate but don't surface.
  StatusOkSchema.parse(raw)
}

export async function changePassword(id: number, body: ChangePasswordRequest): Promise<void> {
  const raw = await apiPost<unknown, ChangePasswordRequest>(`/users/${id}/password`, body)
  StatusOkSchema.parse(raw)
}

export async function changeRole(id: number, body: ChangeRoleRequest): Promise<void> {
  const raw = await apiPost<unknown, ChangeRoleRequest>(`/users/${id}/role`, body)
  StatusOkSchema.parse(raw)
}
