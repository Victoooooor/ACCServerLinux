/**
 * Login form. Calls /api/login, populates the auth store, and bounces
 * the user to the route they were originally trying to reach (or `/`).
 *
 * On 429 ("too many attempts") we surface the rate-limit message with
 * a parsed retry-after-seconds hint when the backend includes one
 * (current implementation just sends `{error: "too many attempts"}`,
 * but the page tolerates an optional `retryAfterSeconds` field for
 * forward-compat).
 */

import { useEffect, useState } from 'react'
import { useForm } from 'react-hook-form'
import { zodResolver } from '@hookform/resolvers/zod'
import { z } from 'zod'
import { useLocation, useNavigate, type Location } from 'react-router-dom'
import { toast } from 'sonner'
import { Button } from '@/components/ui/button'
import {
  Card,
  CardContent,
  CardDescription,
  CardFooter,
  CardHeader,
  CardTitle,
} from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { login as loginApi } from '@/api/auth'
import { ApiError } from '@/api/client'
import { useAuthStore } from '@/stores/authStore'

// Belt + suspenders: set `error` on both the type guard AND `.min()` so zod 4
// surfaces "Required" instead of falling back to "Invalid input" (the latter
// fires when the resolver presents `undefined` for an empty field).
const loginSchema = z.object({
  username: z
    .string({ error: 'Required' })
    .trim()
    .min(1, { error: 'Required' }),
  password: z
    .string({ error: 'Required' })
    .min(1, { error: 'Required' }),
})

type LoginInput = z.infer<typeof loginSchema>

type LocationState = { from?: Location } | null

export default function LoginPage(): React.ReactElement {
  const navigate = useNavigate()
  const location = useLocation()
  const setUser = useAuthStore((s) => s.setUser)
  const user = useAuthStore((s) => s.user)

  // Track rate-limit cooldown countdown when the backend tells us to wait.
  const [cooldownSec, setCooldownSec] = useState<number | null>(null)

  useEffect(() => {
    if (cooldownSec === null || cooldownSec <= 0) return
    const t = setTimeout(() => setCooldownSec((s) => (s === null ? null : s - 1)), 1000)
    return () => clearTimeout(t)
  }, [cooldownSec])

  // Already signed in? Skip the form entirely.
  useEffect(() => {
    if (user) {
      const state = location.state as LocationState
      navigate(state?.from?.pathname ?? '/', { replace: true })
    }
  }, [user, navigate, location])

  const {
    register,
    handleSubmit,
    setError,
    formState: { errors, isSubmitting },
  } = useForm<LoginInput>({
    resolver: zodResolver(loginSchema),
    defaultValues: { username: '', password: '' },
  })

  const onSubmit = async (values: LoginInput) => {
    try {
      const u = await loginApi(values)
      setUser(u)
      toast.success(`Welcome back, ${u.username}`)
      const state = location.state as LocationState
      navigate(state?.from?.pathname ?? '/', { replace: true })
    } catch (err) {
      if (err instanceof ApiError) {
        if (err.status === 429) {
          // Best-effort retry-after extraction.
          let retry: number | undefined
          if (err.body && typeof err.body === 'object' && 'retryAfterSeconds' in err.body) {
            const r = (err.body as { retryAfterSeconds: unknown }).retryAfterSeconds
            if (typeof r === 'number' && Number.isFinite(r)) retry = r
          }
          setCooldownSec(retry ?? 60)
          setError('password', { message: 'Too many attempts. Try again shortly.' })
          return
        }
        if (err.status === 401) {
          setError('password', { message: 'Invalid credentials' })
          return
        }
        setError('password', { message: err.serverMessage() ?? 'Login failed' })
        return
      }
      setError('password', { message: 'Network error' })
    }
  }

  return (
    <div className="bg-background flex min-h-svh items-center justify-center p-4">
      <Card className="w-full max-w-sm">
        <CardHeader>
          <CardTitle>Sign in</CardTitle>
          <CardDescription>ACC Controller</CardDescription>
        </CardHeader>
        <form onSubmit={handleSubmit(onSubmit)}>
          <CardContent className="space-y-4">
            <div className="space-y-2">
              <Label htmlFor="username">Username</Label>
              <Input
                id="username"
                autoComplete="username"
                aria-invalid={!!errors.username}
                {...register('username')}
              />
              {errors.username && (
                <p role="alert" className="text-destructive text-xs">
                  {errors.username.message}
                </p>
              )}
            </div>
            <div className="space-y-2">
              <Label htmlFor="password">Password</Label>
              <Input
                id="password"
                type="password"
                autoComplete="current-password"
                aria-invalid={!!errors.password}
                {...register('password')}
              />
              {errors.password && (
                <p role="alert" className="text-destructive text-xs">
                  {errors.password.message}
                </p>
              )}
            </div>
            {cooldownSec !== null && cooldownSec > 0 && (
              <p className="text-muted-foreground text-xs">
                Rate-limited. Try again in {cooldownSec}s.
              </p>
            )}
          </CardContent>
          <CardFooter>
            <Button
              type="submit"
              className="w-full"
              disabled={isSubmitting || (cooldownSec !== null && cooldownSec > 0)}
            >
              {isSubmitting ? 'Signing in…' : 'Sign in'}
            </Button>
          </CardFooter>
        </form>
      </Card>
    </div>
  )
}
