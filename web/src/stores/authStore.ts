/**
 * Auth store — holds the current user + bootstrap loading state.
 *
 * Why Zustand and not React state in a context: the auth user is read
 * from many parallel components (sidebar, role guards, header chip,
 * RBAC-aware buttons). A single source of truth that doesn't re-render
 * the world on update keeps the tree clean. The `isLoading` flag
 * distinguishes "still calling /api/me" (block routing) from "definitely
 * unauthenticated" (redirect to /login).
 */

import { create } from 'zustand'
import type { Role, User } from '@/api/auth'

export type { Role, User }
/** Legacy alias — older callers expect AuthUser. */
export type AuthUser = User

type AuthState = {
  user: User | null
  /** True while /api/me is in flight on first mount. */
  isLoading: boolean
  setUser: (user: User | null) => void
  setLoading: (loading: boolean) => void
  clear: () => void
}

export const useAuthStore = create<AuthState>((set) => ({
  user: null,
  isLoading: true,
  setUser: (user) => set({ user, isLoading: false }),
  setLoading: (isLoading) => set({ isLoading }),
  clear: () => set({ user: null, isLoading: false }),
}))

/** Role precedence used by RequireRole. Higher number => more privileged. */
export const ROLE_RANK: Record<Role, number> = {
  viewer: 1,
  mod: 2,
  admin: 3,
}

/** True if `actual` is at least as privileged as `required`. */
export function roleAtLeast(actual: Role | undefined | null, required: Role): boolean {
  if (!actual) return false
  return ROLE_RANK[actual] >= ROLE_RANK[required]
}
