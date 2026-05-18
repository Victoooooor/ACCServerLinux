import { create } from 'zustand'

export type Role = 'admin' | 'mod' | 'viewer'

export type AuthUser = {
  id: string
  username: string
  role: Role
}

type AuthState = {
  user: AuthUser | null
  setUser: (user: AuthUser | null) => void
  clear: () => void
}

export const useAuthStore = create<AuthState>((set) => ({
  user: null,
  setUser: (user) => set({ user }),
  clear: () => set({ user: null }),
}))
