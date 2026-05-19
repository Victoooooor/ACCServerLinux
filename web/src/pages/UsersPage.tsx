/**
 * Users admin page. List + create + change role inline + change password
 * dialog + delete (with self-protection).
 */

import { useMemo, useState } from 'react'
import { useMutation, useQuery, useQueryClient } from '@tanstack/react-query'
import { Controller, useForm } from 'react-hook-form'
import { zodResolver } from '@hookform/resolvers/zod'
import { z } from 'zod'
import { Plus, Trash2, KeyRound } from 'lucide-react'
import { Button } from '@/components/ui/button'
import { Card, CardContent } from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { Badge } from '@/components/ui/badge'
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogFooter,
  DialogHeader,
  DialogTitle,
} from '@/components/ui/dialog'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import ConfirmDialog from '@/components/ConfirmDialog'
import {
  changePassword,
  changeRole,
  createUser,
  deleteUser,
  listUsers,
  type Role,
  type User,
} from '@/api/auth'
import { ApiError } from '@/api/client'
import { useAuthStore } from '@/stores/authStore'
import { formatEpochSec } from '@/lib/format'
import { toast } from 'sonner'

const roleOptions: ReadonlyArray<{ value: Role; label: string }> = [
  { value: 'viewer', label: 'Viewer' },
  { value: 'mod', label: 'Moderator' },
  { value: 'admin', label: 'Admin' },
]

const roleVariant: Record<Role, 'default' | 'secondary' | 'success'> = {
  admin: 'default',
  mod: 'success',
  viewer: 'secondary',
}

export default function UsersPage(): React.ReactElement {
  const me = useAuthStore((s) => s.user)
  const qc = useQueryClient()

  const usersQ = useQuery({
    queryKey: ['users'] as const,
    queryFn: listUsers,
  })

  const [createOpen, setCreateOpen] = useState(false)
  const [pwUser, setPwUser] = useState<User | null>(null)
  const [deleteUserState, setDeleteUserState] = useState<User | null>(null)

  const errorMsg = useMemo(() => {
    const err = usersQ.error
    if (!err) return null
    if (err instanceof ApiError) return err.serverMessage() ?? err.message
    return String(err)
  }, [usersQ.error])

  const roleMut = useMutation({
    mutationFn: (vars: { id: number; role: Role }) => changeRole(vars.id, { role: vars.role }),
    onSuccess: () => {
      toast.success('Role updated')
      qc.invalidateQueries({ queryKey: ['users'] })
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`Role change failed: ${msg}`)
    },
  })

  const deleteMut = useMutation({
    mutationFn: (id: number) => deleteUser(id),
    onSuccess: () => {
      toast.success('User deleted')
      qc.invalidateQueries({ queryKey: ['users'] })
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`Delete failed: ${msg}`)
    },
  })

  const users = usersQ.data ?? []

  return (
    <div className="space-y-6 p-6">
      <div className="flex items-end justify-between gap-4">
        <div>
          <h1 className="font-heading text-2xl font-semibold tracking-tight">Users</h1>
          <p className="text-muted-foreground mt-1 text-sm">
            Local accounts that can authenticate to this controller.
          </p>
        </div>
        <Button onClick={() => setCreateOpen(true)}>
          <Plus className="size-4" />
          New user
        </Button>
      </div>

      {errorMsg && (
        <Card>
          <CardContent className="text-destructive py-4 text-sm">{errorMsg}</CardContent>
        </Card>
      )}

      <Card>
        <CardContent className="p-0">
          {usersQ.isLoading ? (
            <div className="text-muted-foreground p-8 text-center text-sm">Loading…</div>
          ) : users.length === 0 ? (
            <div className="text-muted-foreground p-8 text-center text-sm">No users.</div>
          ) : (
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>Username</TableHead>
                  <TableHead>Role</TableHead>
                  <TableHead>Last login</TableHead>
                  <TableHead>Created</TableHead>
                  <TableHead className="text-right">Actions</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                {users.map((u) => {
                  const isSelf = me?.id === u.id
                  return (
                    <TableRow key={u.id}>
                      <TableCell className="font-medium">
                        {u.username}
                        {isSelf && (
                          <Badge variant="muted" className="ml-2">
                            you
                          </Badge>
                        )}
                      </TableCell>
                      <TableCell>
                        {isSelf ? (
                          <Badge variant={roleVariant[u.role]} className="capitalize">
                            {u.role}
                          </Badge>
                        ) : (
                          <Select
                            value={u.role}
                            onValueChange={(v) =>
                              roleMut.mutate({ id: u.id, role: v as Role })
                            }
                          >
                            <SelectTrigger size="sm" className="w-32">
                              <SelectValue />
                            </SelectTrigger>
                            <SelectContent>
                              {roleOptions.map((o) => (
                                <SelectItem key={o.value} value={o.value}>
                                  {o.label}
                                </SelectItem>
                              ))}
                            </SelectContent>
                          </Select>
                        )}
                      </TableCell>
                      <TableCell className="text-muted-foreground text-xs">
                        {formatEpochSec(u.lastLogin ?? null)}
                      </TableCell>
                      <TableCell className="text-muted-foreground text-xs">
                        {formatEpochSec(u.createdAt)}
                      </TableCell>
                      <TableCell className="text-right">
                        <div className="flex justify-end gap-1">
                          <Button
                            type="button"
                            variant="ghost"
                            size="icon-sm"
                            aria-label="Change password"
                            title="Change password"
                            onClick={() => setPwUser(u)}
                          >
                            <KeyRound className="size-3.5" />
                          </Button>
                          <Button
                            type="button"
                            variant="destructive"
                            size="icon-sm"
                            aria-label="Delete user"
                            title={isSelf ? 'Cannot delete yourself' : 'Delete'}
                            disabled={isSelf || deleteMut.isPending}
                            onClick={() => setDeleteUserState(u)}
                          >
                            <Trash2 className="size-3.5" />
                          </Button>
                        </div>
                      </TableCell>
                    </TableRow>
                  )
                })}
              </TableBody>
            </Table>
          )}
        </CardContent>
      </Card>

      <CreateUserDialog open={createOpen} onOpenChange={setCreateOpen} />
      <ChangePasswordDialog
        user={pwUser}
        onOpenChange={(open) => !open && setPwUser(null)}
      />
      <ConfirmDialog
        open={!!deleteUserState}
        onOpenChange={(open) => !open && setDeleteUserState(null)}
        title="Delete user?"
        description={
          deleteUserState
            ? `“${deleteUserState.username}” will lose access immediately. Existing sessions are revoked.`
            : ''
        }
        destructive
        confirmLabel="Delete"
        pending={deleteMut.isPending}
        onConfirm={() => {
          if (!deleteUserState) return
          const id = deleteUserState.id
          setDeleteUserState(null)
          deleteMut.mutate(id)
        }}
      />
    </div>
  )
}

// ---------------------------------------------------------------------------
// Create user dialog
// ---------------------------------------------------------------------------

const createSchema = z.object({
  username: z
    .string()
    .min(3, 'Min 3 characters')
    .max(64, 'Max 64 characters')
    .regex(/^[A-Za-z0-9._-]+$/, 'Only A-Z, 0-9, dot, underscore, dash'),
  password: z.string().min(12, 'Min 12 characters').max(256, 'Max 256 characters'),
  role: z.enum(['admin', 'mod', 'viewer']),
})

type CreateInput = z.infer<typeof createSchema>

function CreateUserDialog({
  open,
  onOpenChange,
}: {
  open: boolean
  onOpenChange: (open: boolean) => void
}): React.ReactElement {
  const qc = useQueryClient()
  const {
    register,
    handleSubmit,
    reset,
    setError,
    control,
    formState: { errors, isSubmitting },
  } = useForm<CreateInput>({
    resolver: zodResolver(createSchema),
    defaultValues: { username: '', password: '', role: 'viewer' },
  })

  const mut = useMutation({
    mutationFn: (body: CreateInput) => createUser(body),
    onSuccess: () => {
      toast.success('User created')
      qc.invalidateQueries({ queryKey: ['users'] })
      onOpenChange(false)
      reset()
    },
    onError: (err) => {
      if (err instanceof ApiError) {
        const msg = err.serverMessage() ?? err.message
        if (err.status === 409) {
          setError('username', { message: 'Username already exists' })
          return
        }
        setError('password', { message: msg })
        return
      }
      setError('password', { message: String(err) })
    },
  })

  return (
    <Dialog
      open={open}
      onOpenChange={(o) => {
        onOpenChange(o)
        if (!o) reset()
      }}
    >
      <DialogContent>
        <DialogHeader>
          <DialogTitle>New user</DialogTitle>
          <DialogDescription>Password must be at least 12 characters.</DialogDescription>
        </DialogHeader>
        <form
          onSubmit={handleSubmit((values) => mut.mutate(values))}
          className="space-y-3"
        >
          <div className="space-y-1.5">
            <Label htmlFor="cu-username">Username</Label>
            <Input
              id="cu-username"
              autoComplete="off"
              aria-invalid={!!errors.username}
              {...register('username')}
            />
            {errors.username && (
              <p role="alert" className="text-destructive text-xs">
                {errors.username.message}
              </p>
            )}
          </div>
          <div className="space-y-1.5">
            <Label htmlFor="cu-password">Password</Label>
            <Input
              id="cu-password"
              type="password"
              autoComplete="new-password"
              aria-invalid={!!errors.password}
              {...register('password')}
            />
            {errors.password && (
              <p role="alert" className="text-destructive text-xs">
                {errors.password.message}
              </p>
            )}
          </div>
          <div className="space-y-1.5">
            <Label htmlFor="cu-role">Role</Label>
            <Controller
              control={control}
              name="role"
              render={({ field }) => (
                <Select value={field.value} onValueChange={(v) => field.onChange(v as Role)}>
                  <SelectTrigger id="cu-role" className="w-full">
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    {roleOptions.map((o) => (
                      <SelectItem key={o.value} value={o.value}>
                        {o.label}
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              )}
            />
          </div>
          <DialogFooter>
            <Button
              type="button"
              variant="outline"
              onClick={() => onOpenChange(false)}
              disabled={isSubmitting || mut.isPending}
            >
              Cancel
            </Button>
            <Button type="submit" disabled={isSubmitting || mut.isPending}>
              {mut.isPending ? 'Creating…' : 'Create'}
            </Button>
          </DialogFooter>
        </form>
      </DialogContent>
    </Dialog>
  )
}

// ---------------------------------------------------------------------------
// Change password dialog
// ---------------------------------------------------------------------------

const pwSchema = z.object({
  password: z.string().min(12, 'Min 12 characters').max(256, 'Max 256 characters'),
})

type PwInput = z.infer<typeof pwSchema>

function ChangePasswordDialog({
  user,
  onOpenChange,
}: {
  user: User | null
  onOpenChange: (open: boolean) => void
}): React.ReactElement {
  const {
    register,
    handleSubmit,
    reset,
    setError,
    formState: { errors, isSubmitting },
  } = useForm<PwInput>({
    resolver: zodResolver(pwSchema),
    defaultValues: { password: '' },
  })

  const mut = useMutation({
    mutationFn: (vars: { id: number; password: string }) =>
      changePassword(vars.id, { password: vars.password }),
    onSuccess: () => {
      toast.success('Password updated. Existing sessions for this user are revoked.')
      onOpenChange(false)
      reset()
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      setError('password', { message: msg })
    },
  })

  return (
    <Dialog
      open={!!user}
      onOpenChange={(o) => {
        onOpenChange(o)
        if (!o) reset()
      }}
    >
      <DialogContent>
        <DialogHeader>
          <DialogTitle>
            Change password{user ? ` for ${user.username}` : ''}
          </DialogTitle>
          <DialogDescription>
            The user's active sessions are revoked when the password changes.
          </DialogDescription>
        </DialogHeader>
        <form
          onSubmit={handleSubmit((values) => {
            if (!user) return
            mut.mutate({ id: user.id, password: values.password })
          })}
          className="space-y-3"
        >
          <div className="space-y-1.5">
            <Label htmlFor="cp-password">New password</Label>
            <Input
              id="cp-password"
              type="password"
              autoComplete="new-password"
              aria-invalid={!!errors.password}
              {...register('password')}
            />
            {errors.password && (
              <p role="alert" className="text-destructive text-xs">
                {errors.password.message}
              </p>
            )}
          </div>
          <DialogFooter>
            <Button
              type="button"
              variant="outline"
              onClick={() => onOpenChange(false)}
              disabled={isSubmitting || mut.isPending}
            >
              Cancel
            </Button>
            <Button type="submit" disabled={isSubmitting || mut.isPending}>
              {mut.isPending ? 'Saving…' : 'Save'}
            </Button>
          </DialogFooter>
        </form>
      </DialogContent>
    </Dialog>
  )
}
