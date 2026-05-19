/**
 * Route guard — gates children behind a signed-in user.
 *
 * If the auth bootstrap is still running we render a tiny full-page
 * loading shim instead of either flashing the page contents or
 * yanking the user to /login mid-bootstrap (which would lose the
 * intended destination).
 */

import type { ReactNode } from 'react'
import { Navigate, useLocation } from 'react-router-dom'
import { useAuthStore } from '@/stores/authStore'

type Props = {
  children: ReactNode
}

export default function RequireAuth({ children }: Props): React.ReactElement {
  const location = useLocation()
  const user = useAuthStore((s) => s.user)
  const isLoading = useAuthStore((s) => s.isLoading)

  if (isLoading) {
    return <FullScreenLoader />
  }

  if (!user) {
    // Preserve the intended target so /login can post-bounce back.
    return <Navigate to="/login" replace state={{ from: location }} />
  }

  return <>{children}</>
}

function FullScreenLoader(): React.ReactElement {
  return (
    <div className="bg-background text-muted-foreground flex min-h-svh items-center justify-center">
      <div className="animate-pulse text-sm">Loading…</div>
    </div>
  )
}
