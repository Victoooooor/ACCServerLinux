# ACC Controller Web UI

Single-page app for the ACC Controller. Built as a static bundle and served by the
C++ Drogon backend at `/` (see `../docs/architecture.md`).

## Stack

- **React 18** + **TypeScript** (strict)
- **Vite** dev server / bundler
- **Tailwind CSS v4** (`@tailwindcss/vite` plugin, CSS-variable theme)
- **shadcn/ui** (Radix Nova preset, slate base, lucide icons, Geist font)
- **react-router-dom v7** (data router, v6-compatible API)
- **@tanstack/react-query** v5 — server state cache for `/api/*`
- **zustand** — small client state (auth)
- **react-hook-form** + **zod** (`@hookform/resolvers`) — forms + schema validation
- **sonner** — toasts (wired via shadcn's `Toaster` wrapper)
- **ESLint** (flat config) + **Prettier** + `eslint-config-prettier`

## Scripts

```sh
npm install
npm run dev        # http://localhost:5173 (proxies /api and /ws to localhost:8080)
npm run build      # tsc -b && vite build → ./dist
npm run preview    # serve ./dist locally
npm run typecheck  # tsc -b --noEmit
npm run lint       # eslint .
npm run format     # prettier --write src
```

## Dev proxy

`vite.config.ts` forwards browser requests during development:

- `/api/*` → `http://localhost:8080`
- `/ws/*`  → `http://localhost:8080` (WebSocket upgrade enabled)

Run the Drogon controller on `:8080` for a full local stack.

## Production delivery

`npm run build` emits a static bundle to `web/dist/`. Per `docs/architecture.md`, the
controller's multi-stage Dockerfile builds the SPA, then `COPY`s `web/dist/` into the
controller image. Drogon serves it as static files at `/`. Same-origin → no CORS,
HttpOnly session cookies just work.

## Layout

```
src/
  main.tsx           # entry: QueryClientProvider + BrowserRouter
  App.tsx            # route table
  layouts/
    AppLayout.tsx    # sidebar + topbar shell, <Outlet/>
  pages/
    DashboardPage.tsx
    LoginPage.tsx
    NotFoundPage.tsx
  components/
    ui/              # shadcn components (button, card, input, label,
                     #   dropdown-menu, dialog, sonner, skeleton)
  stores/
    authStore.ts     # zustand: { user, setUser, clear }
  api/
    client.ts        # typed fetch wrapper, base URL /api
  lib/
    utils.ts         # cn() helper from shadcn
  types/             # shared TS types (placeholder)
  schemas/           # zod schemas (placeholder)
  data/              # static lookup tables (placeholder)
```

## Path alias

`@/*` → `src/*` (configured in `tsconfig.app.json` and `vite.config.ts`).
