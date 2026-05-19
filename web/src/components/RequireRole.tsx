/**
 * Role-based route gate. Wrap a route element so unauth'd users redirect
 * to /login and authed-but-under-privileged users see a 403 stub.
 *
 * Always pair with RequireAuth — we read user from the store but don't
 * re-wait on the bootstrap (RequireAuth already gated for that).
 */

import type { ReactNode } from 'react'
import { Navigate, useLocation } from 'react-router-dom'
import { roleAtLeast, useAuthStore, type Role } from '@/stores/authStore'

type Props = {
  required: Role
  children: ReactNode
}

export default function RequireRole({ required, children }: Props): React.ReactElement {
  const location = useLocation()
  const user = useAuthStore((s) => s.user)
  const isLoading = useAuthStore((s) => s.isLoading)

  if (isLoading) {
    return (
      <div className="bg-background text-muted-foreground flex min-h-svh items-center justify-center">
        <div className="animate-pulse text-sm">Loading…</div>
      </div>
    )
  }

  if (!user) {
    return <Navigate to="/login" replace state={{ from: location }} />
  }

  if (!roleAtLeast(user.role, required)) {
    return <ForbiddenPage required={required} actual={user.role} />
  }

  return <>{children}</>
}

function ForbiddenPage({ required, actual }: { required: Role; actual: Role }) {
  return (
    <div className="flex min-h-[60vh] items-center justify-center p-8">
      <div className="text-center">
        <p className="text-muted-foreground text-xs uppercase tracking-wide">403</p>
        <h1 className="font-heading mt-2 text-2xl font-semibold">Forbidden</h1>
        <p className="text-muted-foreground mt-2 text-sm">
          This page requires the <code className="font-mono">{required}</code> role. Your account is{' '}
          <code className="font-mono">{actual}</code>.
        </p>
      </div>
    </div>
  )
}
