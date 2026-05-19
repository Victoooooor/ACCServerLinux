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
 */

import { Navigate, Route, Routes } from 'react-router-dom'
import { Toaster } from '@/components/ui/sonner'
import AppLayout from '@/layouts/AppLayout'
import RequireAuth from '@/components/RequireAuth'
import RequireRole from '@/components/RequireRole'
import { useAuthBootstrap } from '@/hooks/useAuthBootstrap'
import AuditLogPage from '@/pages/AuditLogPage'
import CreateInstancePage from '@/pages/CreateInstancePage'
import DashboardPage from '@/pages/DashboardPage'
import InstanceDetailPage from '@/pages/InstanceDetailPage'
import LoginPage from '@/pages/LoginPage'
import NotFoundPage from '@/pages/NotFoundPage'
import UsersPage from '@/pages/UsersPage'

export default function App(): React.ReactElement {
  useAuthBootstrap()

  return (
    <>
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
      <Toaster />
    </>
  )
}
