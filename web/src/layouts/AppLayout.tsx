/**
 * App shell — sidebar + topbar + outlet.
 *
 * Sidebar collapses to a Sheet on small screens; sidebar items use NavLink
 * for active-route highlighting. Admin-only items are hidden from non-admin
 * users (RBAC at the link level is purely cosmetic — the route guards
 * still enforce access).
 */

import { useState } from 'react'
import { Link, NavLink, Outlet, useNavigate } from 'react-router-dom'
import {
  LayoutDashboard,
  PlusCircle,
  Users,
  ScrollText,
  LogOut,
  User as UserIcon,
  Menu,
} from 'lucide-react'
import { Button } from '@/components/ui/button'
import {
  DropdownMenu,
  DropdownMenuContent,
  DropdownMenuItem,
  DropdownMenuLabel,
  DropdownMenuSeparator,
  DropdownMenuTrigger,
} from '@/components/ui/dropdown-menu'
import { Sheet, SheetContent, SheetHeader, SheetTitle, SheetTrigger } from '@/components/ui/sheet'
import { Badge } from '@/components/ui/badge'
import { cn } from '@/lib/utils'
import { useAuthStore, roleAtLeast, type Role } from '@/stores/authStore'
import { toast } from 'sonner'
import { logout as logoutApi } from '@/api/auth'

type NavItem = {
  to: string
  label: string
  icon: typeof LayoutDashboard
  /** Minimum role required to see this link. Omit => any authed user. */
  requires?: Role
  /** Treat as exact match (e.g. "/" must not match every sub-route). */
  end?: boolean
}

const NAV_ITEMS: NavItem[] = [
  { to: '/', label: 'Dashboard', icon: LayoutDashboard, end: true },
  { to: '/instances/new', label: 'New instance', icon: PlusCircle, requires: 'mod' },
  { to: '/users', label: 'Users', icon: Users, requires: 'admin' },
  { to: '/audit', label: 'Audit log', icon: ScrollText, requires: 'admin' },
]

export default function AppLayout(): React.ReactElement {
  const navigate = useNavigate()
  const user = useAuthStore((s) => s.user)
  const clear = useAuthStore((s) => s.clear)
  const [mobileOpen, setMobileOpen] = useState(false)

  const handleSignOut = async () => {
    try {
      await logoutApi()
    } catch {
      // Best-effort — clear local state regardless.
    }
    clear()
    toast.success('Signed out')
    navigate('/login', { replace: true })
  }

  const visibleNav = NAV_ITEMS.filter((n) => !n.requires || roleAtLeast(user?.role, n.requires))

  return (
    <div className="bg-background text-foreground flex min-h-svh">
      {/* Desktop sidebar */}
      <aside className="bg-sidebar text-sidebar-foreground border-sidebar-border hidden w-60 shrink-0 border-r md:flex md:flex-col">
        <div className="flex h-14 items-center px-4 font-semibold tracking-tight">
          <Link to="/" className="hover:text-sidebar-primary transition-colors">
            ACC Controller
          </Link>
        </div>
        <SidebarNav items={visibleNav} onNavigate={() => {}} />
        <div className="text-muted-foreground border-sidebar-border border-t px-4 py-2 text-xs">
          v0.0.0
        </div>
      </aside>

      <div className="flex min-w-0 flex-1 flex-col">
        <header className="bg-background/80 supports-[backdrop-filter]:bg-background/60 sticky top-0 z-10 flex h-14 items-center justify-between gap-2 border-b px-4 backdrop-blur">
          <div className="flex items-center gap-2">
            {/* Mobile menu */}
            <Sheet open={mobileOpen} onOpenChange={setMobileOpen}>
              <SheetTrigger asChild>
                <Button
                  variant="ghost"
                  size="icon-sm"
                  aria-label="Open menu"
                  className="md:hidden"
                >
                  <Menu className="size-4" />
                </Button>
              </SheetTrigger>
              <SheetContent side="left" className="w-64 p-0">
                <SheetHeader>
                  <SheetTitle>ACC Controller</SheetTitle>
                </SheetHeader>
                <SidebarNav items={visibleNav} onNavigate={() => setMobileOpen(false)} />
              </SheetContent>
            </Sheet>
            <div className="text-sm font-medium md:hidden">ACC Controller</div>
          </div>
          <DropdownMenu>
            <DropdownMenuTrigger asChild>
              <Button variant="ghost" size="sm" className="gap-2">
                <UserIcon className="size-4" />
                <span>{user?.username ?? 'guest'}</span>
                {user?.role && (
                  <Badge variant="muted" className="capitalize">
                    {user.role}
                  </Badge>
                )}
              </Button>
            </DropdownMenuTrigger>
            <DropdownMenuContent align="end" className="w-48">
              <DropdownMenuLabel>Account</DropdownMenuLabel>
              <DropdownMenuSeparator />
              <DropdownMenuItem onSelect={handleSignOut}>
                <LogOut className="size-4" />
                Sign out
              </DropdownMenuItem>
            </DropdownMenuContent>
          </DropdownMenu>
        </header>

        <main className="min-w-0 flex-1">
          <Outlet />
        </main>
      </div>
    </div>
  )
}

function SidebarNav({
  items,
  onNavigate,
}: {
  items: NavItem[]
  onNavigate: () => void
}): React.ReactElement {
  return (
    <nav className="flex-1 space-y-1 px-2 py-2">
      {items.map((item) => (
        <NavLink
          key={item.to}
          to={item.to}
          end={item.end}
          onClick={onNavigate}
          className={({ isActive }) =>
            cn(
              'flex items-center gap-2 rounded-md px-3 py-2 text-sm transition-colors',
              isActive
                ? 'bg-sidebar-accent text-sidebar-accent-foreground'
                : 'hover:bg-sidebar-accent/50 hover:text-sidebar-accent-foreground',
            )
          }
        >
          <item.icon className="size-4" />
          {item.label}
        </NavLink>
      ))}
    </nav>
  )
}
