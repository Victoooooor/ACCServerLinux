/**
 * Top-level router.
 *
 * Route guarding is layered:
 *   * `useAuthBootstrap` populates the auth store on mount.
 *   * `RequireAuth` gates routes that need *any* logged-in user.
 *   * `RequireRole` further gates routes that need mod / admin.
 *
 * The AppLayout is wrapped *inside* RequireAuth so the chrome (sidebar,
 * topbar) doesn't flash for unauthenticated users.
 *
 * Code-splitting: routes the typical user lands on (login + dashboard) are
 * imported eagerly so the first paint isn't gated on a chunk request. The
 * heavy admin/config pages — AuditLog, Users, CreateInstance (the 8-tab
 * RHF+zod form), and InstanceDetail (also pulls the form) — are lazy-
 * loaded via dynamic import. The 2026-05-23 perf review measured the
 * eager bundle at ~588 KB JS / ~177 KB gz; splitting these four pulls a
 * ~150 KB chunk off the initial download per route the user never visits.
 *
 * The `<Suspense fallback>` sits outside the route table so route
 * transitions show a single quiet skeleton instead of any per-page
 * shimmer; the fallback renders nothing because the chunks are typically
 * small enough that no visible spinner is desired (matches "no flash for
 * unauthenticated users" rule). Slow networks still see the loader the
 * browser surfaces at the navigation-progress layer.
 */

import { Suspense, lazy } from 'react'
import { Navigate, Route, Routes } from 'react-router-dom'
import { Toaster } from '@/components/ui/sonner'
import AppLayout from '@/layouts/AppLayout'
import RequireAuth from '@/components/RequireAuth'
import RequireRole from '@/components/RequireRole'
import { useAuthBootstrap } from '@/hooks/useAuthBootstrap'
import DashboardPage from '@/pages/DashboardPage'
import LoginPage from '@/pages/LoginPage'
import NotFoundPage from '@/pages/NotFoundPage'

// Lazy routes — these chunks split off the initial bundle. `webpackChunkName`
// / `viteChunkName` comments are intentionally omitted; Vite derives sensible
// names from the import path.
const AuditLogPage        = lazy(() => import('@/pages/AuditLogPage'))
const CreateInstancePage  = lazy(() => import('@/pages/CreateInstancePage'))
const InstanceDetailPage  = lazy(() => import('@/pages/InstanceDetailPage'))
const UsersPage           = lazy(() => import('@/pages/UsersPage'))

export default function App(): React.ReactElement {
  useAuthBootstrap()

  return (
    <>
      <Suspense fallback={null}>
        <Routes>
          <Route path="/login" element={<LoginPage />} />
          <Route
            element={
              <RequireAuth>
                <AppLayout />
              </RequireAuth>
            }
          >
            <Route path="/" element={<DashboardPage />} />
            <Route
              path="/instances/new"
              element={
                <RequireRole required="mod">
                  <CreateInstancePage />
                </RequireRole>
              }
            />
            <Route path="/instances/:id" element={<InstanceDetailPage />} />
            <Route
              path="/users"
              element={
                <RequireRole required="admin">
                  <UsersPage />
                </RequireRole>
              }
            />
            <Route
              path="/audit"
              element={
                <RequireRole required="admin">
                  <AuditLogPage />
                </RequireRole>
              }
            />
          </Route>
          <Route path="/404" element={<NotFoundPage />} />
          <Route path="*" element={<Navigate to="/404" replace />} />
        </Routes>
      </Suspense>
      <Toaster />
    </>
  )
}
