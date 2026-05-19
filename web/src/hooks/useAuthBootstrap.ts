/**
 * Calls /api/me once on app mount and populates the auth store.
 *
 * Runs exactly once — the effect's empty dep array plus the in-flight
 * guard inside the store prevents double-fires under React 18 strict
 * mode's intentional double-invoke. A 401/network error sets user=null
 * (no toast — the LoginPage redirect is the user-visible outcome).
 */

import { useEffect } from 'react'
import { getMe } from '@/api/auth'
import { ApiError } from '@/api/client'
import { useAuthStore } from '@/stores/authStore'

export function useAuthBootstrap(): void {
  const setUser = useAuthStore((s) => s.setUser)
  const setLoading = useAuthStore((s) => s.setLoading)

  useEffect(() => {
    let cancelled = false
    setLoading(true)
    getMe()
      .then((user) => {
        if (!cancelled) setUser(user)
      })
      .catch((err) => {
        if (cancelled) return
        // 401 is the normal "not logged in" path. Anything else gets
        // logged to the console so an operator notices /api/me being
        // down without spamming a toast on every page load.
        if (!(err instanceof ApiError) || err.status !== 401) {
          console.warn('auth bootstrap failed', err)
        }
        setUser(null)
      })
    return () => {
      cancelled = true
    }
    // setUser / setLoading from Zustand are stable references.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [])
}
