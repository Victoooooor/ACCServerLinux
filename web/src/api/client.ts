/**
 * Typed fetch wrapper for the controller REST API.
 *
 * Base URL is `/api`. In dev, Vite proxies to http://localhost:8080
 * (see vite.config.ts). In prod, the SPA is served by the same Drogon
 * process so `/api` is same-origin and the cookie flows naturally.
 *
 * All requests use `credentials: 'include'` so the HttpOnly session
 * cookie set by /api/login rides on every subsequent call.
 *
 * Errors:
 *   * Non-2xx responses throw `ApiError` carrying the parsed body so the
 *     UI can surface structured backend errors (e.g. validation messages,
 *     "too many attempts" with retry-after).
 *   * Network / JSON-parse failures surface as a plain `Error`.
 */

const BASE_URL = '/api'

export class ApiError extends Error {
  status: number
  body: unknown

  constructor(status: number, message: string, body: unknown) {
    super(message)
    this.name = 'ApiError'
    this.status = status
    this.body = body
  }

  /** Best-effort extraction of the backend's `{error: "..."}` envelope. */
  serverMessage(): string | undefined {
    if (this.body && typeof this.body === 'object' && 'error' in this.body) {
      const err = (this.body as { error: unknown }).error
      if (typeof err === 'string') return err
    }
    return undefined
  }
}

export type Query = Record<string, string | number | boolean | undefined>

export type RequestOptions = Omit<RequestInit, 'body' | 'method'> & {
  query?: Query
}

function buildUrl(path: string, query?: Query): string {
  const base = path.startsWith('/') ? `${BASE_URL}${path}` : `${BASE_URL}/${path}`
  if (!query) return base
  const params = new URLSearchParams()
  for (const [k, v] of Object.entries(query)) {
    if (v !== undefined) params.set(k, String(v))
  }
  const qs = params.toString()
  return qs ? `${base}?${qs}` : base
}

async function request<TResponse>(
  method: 'GET' | 'POST' | 'PUT' | 'PATCH' | 'DELETE',
  path: string,
  body?: unknown,
  options: RequestOptions = {},
): Promise<TResponse> {
  const { query, headers, ...rest } = options
  const init: RequestInit = {
    method,
    credentials: 'include',
    headers: {
      Accept: 'application/json',
      ...(body !== undefined ? { 'Content-Type': 'application/json' } : {}),
      ...headers,
    },
    ...rest,
  }
  if (body !== undefined) {
    init.body = JSON.stringify(body)
  }

  const res = await fetch(buildUrl(path, query), init)

  // 204 No Content — return undefined cast to T (callers using void/T types
  // tolerate this).
  if (res.status === 204) {
    return undefined as TResponse
  }

  const text = await res.text()
  let parsed: unknown = undefined
  if (text) {
    try {
      parsed = JSON.parse(text)
    } catch {
      parsed = text
    }
  }

  if (!res.ok) {
    throw new ApiError(res.status, `API ${method} ${path} failed: ${res.status}`, parsed)
  }
  return parsed as TResponse
}

export function apiGet<TResponse>(path: string, options?: RequestOptions): Promise<TResponse> {
  return request<TResponse>('GET', path, undefined, options)
}

export function apiPost<TResponse, TBody = unknown>(
  path: string,
  body?: TBody,
  options?: RequestOptions,
): Promise<TResponse> {
  return request<TResponse>('POST', path, body, options)
}

export function apiPut<TResponse, TBody = unknown>(
  path: string,
  body?: TBody,
  options?: RequestOptions,
): Promise<TResponse> {
  return request<TResponse>('PUT', path, body, options)
}

export function apiPatch<TResponse, TBody = unknown>(
  path: string,
  body?: TBody,
  options?: RequestOptions,
): Promise<TResponse> {
  return request<TResponse>('PATCH', path, body, options)
}

export function apiDelete<TResponse>(path: string, options?: RequestOptions): Promise<TResponse> {
  return request<TResponse>('DELETE', path, undefined, options)
}

/** Legacy convenience object — same surface as the helpers above. */
export const api = {
  get: apiGet,
  post: apiPost,
  put: apiPut,
  patch: apiPatch,
  delete: apiDelete,
}
