# accweb UX/Frontend Audit

Source: `/tmp/audit/accweb/` (github.com/assetto-corsa-web/accweb, ~v1.27.0).
Stack snapshot: Vue 2.6 + Vuex 3 + vue-router 3 + vue-i18n 8 + axios 0.24 + lodash + moment, bundled with webpack 5 (dev). Backend: Go + Gin + JWT (RS256) embedding the SPA via `go:embed` (`public/frontend.go`).

---

## 1. Feature Inventory

### Auth & shell
- Single password login (`pages/login.vue`); role auto-derived from which of 3 passwords matched (admin > mod > read_only).
- JWT stored in `localStorage`; axios request interceptor adds `Authorization: Bearer …` (`index.js:50-60`).
- Router guard polls `GET /api/token` before every protected nav (`index.js:34-47`) — re-validates on every route change.
- Top-right logout button (`pages/overview.vue:10`).
- `Vue.mixin` injects `is_admin / is_mod / is_ro` computeds globally so every component can role-gate UI (`index.js:84-96`).
- Centralized i18n via `<i18n>` SFC blocks (kazupon vue-i18n-loader). Locale picked from `navigator.languages`; English is the only shipped pack (`util/locale.js`, `data/nationalities.js` has English country names).
- Toast/error overlay singleton, 3 s timeout, fired by `$store.commit("toast", msg)` (`store/error.js`, `components/error.vue`).

### Server list / dashboard (`pages/overview.vue`, `components/server.vue`)
- Auto-refresh polling every 10 s (`overview.vue:127-132`). Hard-coded interval.
- Client-side sort dropdown: name / udp / tcp / running / driver-count, persisted in `localStorage.sorting`.
- One card per server (`components/server.vue`): name, PID, UDP, TCP, track, config-dir id, server state (`offline/starting/not_registered/online`), driver count, current session type/phase, remaining minutes.
- Per-card icon-button row (Font Awesome v5 CDN): cog (edit), terminal (logs), copy (clone), file-download (export zip), trash (delete), tv (live, ro view).
- Inline Start/Stop button on each card (mod+); read-only viewers see a colored "Running"/"Offline" pill instead.
- Global "Stop All Servers" confirm() button (mod+) hits `POST /servers/stop-all`.
- Global "Add Server" button (admin only).
- Cog button → routes to `/configuration` (global lists screen) (admin only).

### Server create/edit (`pages/server.vue` + `components/server_config/*`)
- Single full-page form per server (no wizard, no step-through). Save button disabled while instance is running (`server.vue:6` `v-if="is_admin && !is_running"`).
- Sections stacked as collapsible cards: `accweb` (host-side opts), `basic` (configuration.json), `settings` (settings.json), `event` (event.json), `eventrules` (eventRules.json), `entrylist` (entrylist.json), `bop` (bop.json), `assistrules` (assistRules.json).
- Each collapsible card has a per-section "upload file" widget (`components/filereader.vue`) for importing the raw ACC JSON file for just that section — JSON.parse with `\x00` strip; sets `loadError` red banner on parse failure (`collapsible.vue:38-48`).
- Save is all-or-nothing: gathers data via `$refs.<section>.getData()` and POSTs the whole bundle.
- New servers get a unix-timestamp string ID assigned server-side (`server_manager/service.go:202`).

### Per-server actions
- Clone: `POST /api/instance/:id/clone` — server-side deep copy, appends " (COPY)" to ServerName.
- Export zip: links to `GET /api/instance/:id/export?token=…` (token in query-string because anchor download can't carry Bearer header; cf. `components/server.vue:97`).
- Delete: window.confirm() → DELETE.

### Live view (`pages/live.vue` — 491 lines, the largest single file)
- Polling-driven; user-selectable refresh rate 2/5/10/15/20 s (`refreshRate`); GET `/api/instance/:id/live` returns full live state every poll.
- Leaderboard table (Pos, Driver, Nr, Model, Laps, Fuel, Best, Last, S1, S2, S3, optional Gap during Race, Flags).
- Per-row click expands a per-car laps panel showing per-driver laps, deltas, position history, fuel, flag icons (cut/in-lap/out-lap/session-over).
- "Add to global ban list" button per driver in the laps panel (admin only) — sends to global ban endpoint.
- Event history pane (chat / session change / damage / new connection / remove connection) with filter checkboxes "Hide damage / session / connections" and limit selector 30/50/100/150/200.
- Lap time formatter helper (`msToTime`); gap calculator handles same-lap and +N lap cases.
- Invalid laps highlighted red, best lap highlighted green.

### Logs (`pages/logs.vue`)
- One-shot snapshot of `server.log`; "Refresh" button only — no auto-follow, no tailing, no SSE/WS.
- Renders as `<textarea>` (read-only via lack of write), `min-height: 300px`.
- Title shows server name.

### Read-only status (`pages/status.vue`)
- Public-ish route (no `protected: true` in router, `index.js:26`) that re-uses the same `server` card component with `ro="true"`. Polls `/api/status` every 5 s. **But there is no `/api/status` handler in the Go backend** — looks broken/dead in the current build.

### Configurations screen (`pages/configuration.vue`)
- Tabbed page (admin only). "General" tab is empty stub. Other tabs:
  - **Global Entry List** (`pages/configurations/globalentrylist.vue`): re-uses the same `entrylist` form component (with `:expanded="true"`) to maintain a server-wide entry list applied across instances that opt in. Toggle + Save button.
  - **Global Ban List** (`pages/configurations/globalbanlist.vue`): plain table with add-by-name+playerID inputs; enable/disable toggle; per-row trash icon. Backend rejects duplicate PlayerId (`handler_configure.go:111-114`).

### YAML-side features (no UI)
- Auto-start on accweb boot for instances flagged `autoStart` (`server_manager/service.go:71-83`).
- HTTP webhook callbacks per instance event (`internal/pkg/server_manager/events/callback/`) — configured only in `config.yml`, no UI.
- Per-instance file logging with optional timestamps (`logwriter.go`), config flag `log.with_timestamp`.
- ACC server `.exe` auto-update: md5sum compared on boot, copied per instance (`server_manager/service.go:114-140`).
- Linux uses wine to invoke `accServer.exe` (or `skip_wine: true` for dev) — child process model (`instance.go:338-350`).

---

## 2. ACC-Specific JSON Editors

All seven config files are rendered as **typed structured forms**, never raw JSON textareas. Every section also supports raw-file import via the per-section file picker. There is no schema validation library — only `parseInt`/`parseFloat` coercion in `getData()` and a few range hints baked into i18n labels (e.g. "0 to 100kg max"). No required-field enforcement on the client. Server-side `CanSaveSettings` only validates AdvWindowsCfg fields, not ACC json (`instance.go:129-148`).

| File | Component | Layout | Notable widgets / validation |
|---|---|---|---|
| `configuration.json` | `server_config/basic.vue` | 2-col grid | udpPort/tcpPort/maxConnections (number), publicIP text, registerToLobby/lanDiscovery checkboxes (bool → 1/0). No port collision check. |
| `settings.json` | `server_config/settings.vue` | 3-col + 2-col grids | 3 passwords with "is empty" checkbox pattern (`setDataFile` line 114 — passwords never returned by backend; user must check "Empty" to clear, otherwise blank means "keep existing"; cf. handler line 146-162). carGroup selection (FreeForAll/GT2/GT3/GT4/GTC/TCX), formationLapType selection (0/1/3), various rating requirement numbers. Coerces booleans → 0/1 ints in `getData()`. |
| `event.json` | `server_config/event.vue` | 2-col + nested sessions | Track dropdown built from `data/tracks.js` (25 tracks, alphabetized via lodash). Float fields for cloudLevel/rain with comma→dot coercion (`toFloat`). Sessions are a dynamic list with add/remove. "Quick add" buttons: "Add session", "Add sessions (Q/R)", "Add sessions (P/Q/R)", "Clear all" (confirm). Each session has its own form (`server_config/session.vue`): hourOfDay, dayOfWeekend, duration, multiplier, type (P/Q/R selection). Metadata free text. |
| `eventRules.json` | `server_config/eventrules.vue` | 3-col grid | qualifyStandingType selection (1=Fastest, 2=Average), 6 numbers, 5 booleans. Stays true-bool unlike settings (no 0/1 coercion). |
| `entrylist.json` | `server_config/entrylist.vue` + `entry.vue` + `driver.vue` | dynamic list | Add Entry / Clear All buttons. Each entry: race number, **forcedCarModel dropdown built from `data/cars.js`** (52 cars, sorted by brand then label), customCar text, overrideCarModelForCustomCar checkbox, ballastKg/restrictor/defaultGridPosition numbers, overrideDriverInfo / isServerAdmin checkboxes. Driver sub-form: firstName/lastName/shortName/playerID text, **nationality dropdown from `data/nationalities.js`** (~88 countries), driverCategory dropdown (Bronze/Silver/Gold/Platinum). Driver fields emit `undefined` if blank so they're omitted from JSON (1.25.1 changelog: "most fields optional"). |
| `bop.json` | `server_config/bop.vue` + `bopsession.vue` | dynamic list | Per entry: track dropdown, carModel dropdown, ballastKg, restrictor. Add/Clear (confirm). |
| `assistRules.json` | `server_config/assistrules.vue` | stacked | stabilityControlLevelMax number; 8 disable\* checkboxes. Booleans coerced → 0/1. |
| `accwebConfig.json` (host-side) | `server_config/accweb.vue` | 2-col grid | autoStart checkbox, enableGlobalEntrylist/enableGlobalBanlist toggles, Windows-only advanced section: cpuPriority dropdown (Realtime/High/AboveNormal/Normal/BelowNormal/Low — magic numbers 256/128/32768/32/16384/64), enableWindowsFirewall, per-CPU core-affinity checkbox grid built from `GET /api/metadata.numCpu`, bitmask packed in `calculateAffinity()`. Red "CAUTION" alert banner. Hidden on non-Windows hosts. |

Wizards: none. Drag-drop upload: not implemented — `filereader.vue` uses a hidden `<input type=file>` triggered by an icon label, no drop zone. Schema validation: only JSON.parse + `loadError` flag.

---

## 3. Frontend Stack

- **Framework**: Vue 2.6.14 (Options API everywhere; no Composition API, no `<script setup>`). Vue 2 reached EOL Dec 2023 — would be a forced rewrite to Vue 3 if vendored.
- **Bundler**: webpack 5 + vue-loader 15 + babel-loader + sass-loader. Dev server with `webpack-dev-server`. No Vite, no HMR config beyond webpack defaults; `webpack.config.js:51-53` uses polling watch.
- **State**: Vuex 3 with two tiny modules — `auth` (localStorage-backed token + role flags) and `error` (toast string + 3 s timeout). No Pinia. Per-page data is component-local; live state is not stored globally.
- **Routing**: vue-router 3 in `history` mode, 8 routes (`overview / login / server / logs / live / status / configuration / *`), all but login/status are `meta.protected`.
- **HTTP**: axios 0.24 (old; current is 1.x). Global request interceptor injects bearer; response interceptor redirects to `/login` on 401.
- **i18n**: vue-i18n 8 with per-SFC `<i18n>` blocks. Only `en` shipped (`util/locale.js:3`).
- **CSS**: hand-written SCSS in a single `public/src/main.scss` (~356 lines) plus per-component `<style>` blocks (mostly unscoped — touching globals). Dark Steam-blue palette (`#171a21`, `#1b2838`, `#67c1f5`). Grid via custom `.server-settings-container.{two,three,four}-columns` classes. One media query `max-device-width: 700px`.
- **Icons**: Font Awesome 5.8.1 loaded from `use.fontawesome.com` CDN (SRI-pinned). External dep at runtime.
- **A11y**: minimal. Form `<label>` wraps inputs in `field.vue`/`checkbox.vue`/`selection.vue` so click-to-focus works, but: no `aria-*`, no focus management on routing, click handlers on `<i>` and `<div>` (not buttons) for delete/edit (`components/server.vue:8-15`), the collapsible toggle is a `<div>` (`collapsible.vue:3`), error toast lacks `role="alert"`, no skip-links, no keyboard support for the leaderboard expansion.
- **Tests**: none in `public/` (no jest/vitest config, no `__tests__`).
- **Bundle size**: not measured (no dist in tree), but with moment+lodash+vue2 expect ~250-400 KB gzipped.

---

## 4. API Surface (consumed by the SPA)

Source: `internal/app/server.go:118-154`, plus `pages/status.vue:38` referencing a missing endpoint.

Auth (in `setupAuthRouters`):
- `POST /api/login` — body `{password}`; returns `{token, expire, user_name, admin, mod, read_only}`.
- `GET  /api/refresh_token` — defined, not used by SPA.
- `GET  /api/logout` — defined, not used by SPA (front clears localStorage and routes locally).
- `GET  /api/token` — health/validity ping used by router guard before each protected nav.

Servers / lifecycle (`handler_servers.go`):
- `GET  /api/servers` — list. Returns `ListServerItem[]` (id, name, isRunning, pid, udpPort, tcpPort, track, serverState, nrClients, sessionType, sessionPhase, sessionRemaining).
- `POST /api/servers/stop-all` — mod+. Stop everything.
- `GET  /api/metadata` — `{name: GOOS, numCpu}` — used by `accweb.vue` Windows-only section for core affinity grid.

Instances (`handler_instances.go`):
- `GET  /api/instance/:id` — read all 7 ACC JSON sections + accWeb settings + `accExtraSettings` (`PasswordIsEmpty / AdminPasswordIsEmpty / SpectatorPasswordIsEmpty`); passwords are **blanked out in response** for safety.
- `POST /api/instance` — admin. Create.
- `POST /api/instance/:id` — admin. Save. Backend reconciles passwords from `accExtraSettings` (empty flag means "explicit clear", else missing means "keep existing").
- `DELETE /api/instance/:id` — admin. Force-stops first, then removes the on-disk directory.
- `POST /api/instance/:id/start` — mod+.
- `POST /api/instance/:id/stop` — mod+.
- `POST /api/instance/:id/clone` — admin. Deep copy.
- `GET  /api/instance/:id/logs` — return entire `log/server.log` as JSON `{id, logs}` (no streaming, no offset/range).
- `GET  /api/instance/:id/live` — full live state snapshot (LiveServerInstancePayload — list item + `live` object containing cars, history, chats, sessionPhase…).
- `GET  /api/instance/:id/export` — zips the seven ACC JSON files (no accwebConfig.json) and serves `application/zip`. Accepts `?token=` to support direct-link downloads.

Global lists (`handler_configure.go` — admin only):
- `GET  /api/configure/global-entrylist`
- `POST /api/configure/global-entrylist`
- `GET  /api/configure/global-ban`
- `POST /api/configure/global-ban` (append-one, with PlayerId-uniqueness check)
- `POST /api/configure/global-ban/enable-toggle`
- `DELETE /api/configure/global-ban/:id` (array-index, not stable id)

Dead/missing:
- `pages/status.vue:38` calls `GET /api/status` — handler does not exist.
- No SSE / WebSocket endpoint. All "live" data is HTTP polling.
- No batch endpoints (e.g. no `POST /api/instance/start-all` to mirror stop-all).
- No upload endpoint for accServer.exe (Steam-side server binary update is done by replacing the file on host disk; backend md5sums it on boot).

---

## 5. Reusability Assessment

Format: **STATUS** — feature — rationale for our per-container architecture.

### KEEP (replicate as-is or near-verbatim)

- **KEEP** — Per-card icon-button row layout (cog/terminal/copy/download/trash/tv). Instantly readable, low real estate. (`components/server.vue:6-17`)
- **KEEP** — Quick-session presets ("Q/R", "P/Q/R") on event editor. High-value muscle memory for league admins. (`server_config/event.vue:29-32`)
- **KEEP** — Collapsible-section layout for the 7 config files. Discoverable without overwhelming. (`components/collapsible.vue`)
- **KEEP** — Per-section JSON file import (drop-in `entrylist.json` etc.) — league admins regularly receive these from organizers. (`components/filereader.vue`, wired via `with-import`/`import-filename` on each `<collapsible>`)
- **KEEP** — Track dropdown / car dropdown / nationality dropdown sourced from versioned local data files. (`data/{tracks,cars,nationalities}.js`)
- **KEEP** — Empty-password "Empty" checkbox pattern that distinguishes "leave unchanged" from "clear" without ever sending the old password back. (`server_config/settings.vue:4-17` paired with `handler_instances.go:146-162`)
- **KEEP** — Server state pills + driver count + session phase on each card. Right level of at-a-glance info. (`components/server.vue:26-32`)
- **KEEP** — Global ban list + "Add to global ban from live view" one-click. (`pages/live.vue:77`)
- **KEEP** — Lap-time formatter, gap calculator, invalid/best row highlighting. (`pages/live.vue:312-361`)
- **KEEP** — Event filter checkboxes + count limiter in the live event feed. Good UX, minimal code. (`pages/live.vue:122-140`)
- **KEEP** — Export zip endpoint + direct-link download with token query-string. (`handler_instances.go:348-365`)
- **KEEP** — Sorting dropdown on overview, persisted in localStorage. (`pages/overview.vue:14-22`)

### REWORK (good idea, needs different implementation for per-container)

- **REWORK** — Auto-refresh polling (10 s overview, 2-20 s live). Replace with SSE or WebSocket fed from a host-side broker that fans out per-container log streams. Polling per container scales badly. Vue 3 + a `useEventSource` composable is a cleaner fit.
- **REWORK** — Live state aggregated server-side by regex-parsing accserver log lines (`internal/pkg/server_manager/events/logparser/logparser.go:65-88`, 20 regexes against the running process stdout). Per-container, we should still parse the log, but inside the container or via `docker logs` follow rather than a Go child-process pipe — and surface the parser as a sidecar/service, not bolted into the main app.
- **REWORK** — "Stop All Servers" button. With containers this is `docker compose down` / supervisor stop. Keep the UX, change wording to "Stop All Instances" and back it with the container-orchestrator API rather than `cmd.Process.Kill()`.
- **REWORK** — Logs page (one-shot snapshot via GET, "Refresh" button). Should be tailing via SSE/WS, or at least range-requestable (`?since=offset`). Current implementation reads the entire file into memory on every click (`instance.go:246-253`).
- **REWORK** — Single-page monolithic edit form. With 7 JSON sections all rendered every time and "Save" being all-or-nothing, partial-save granularity is lost. Suggest section-level Save buttons, with each section as a feature-flagged optimistic-update route (`POST /api/instance/:id/event`, etc.). Also enables Save while running for non-restart-required fields (e.g. log filters).
- **REWORK** — Role model: three passwords. Replace with proper user accounts (OIDC or local users + bcrypt) and per-instance ACLs (so league A's mod can't touch league B's container). Keep the `is_admin/is_mod/is_ro` mixin pattern at the UI layer — it works well.
- **REWORK** — Configurations screen has tabs but the General tab is `...` (empty stub). Wire it to real per-deployment settings (callback URLs, defaults, theme).
- **REWORK** — Windows advanced config (cpuPriority + core-affinity bitmask) — irrelevant in our model. But the **per-instance resource limits idea** transfers: replace with container-level cpu/mem limits (`HostConfig.Resources` if Docker, cgroup if native).
- **REWORK** — Vue 2 + webpack stack. If we vendor, must port to Vue 3 + Vite (or Svelte/React). Vue 2 is EOL, vue-i18n 8 is EOL, vuex 3 is superseded by Pinia, vue-router 3 by 4. Almost every dep is one major version behind.
- **REWORK** — File import is click-only (`filereader.vue` uses hidden input). Add drag-drop zone over the collapsible header.
- **REWORK** — JSON edit forms have **no client validation** beyond `parseInt`. Add JSON Schema validation (event.json/entrylist.json have well-known constraints — ports 1024-65535, rain 0-1, mandatoryPitstopCount ≥0, etc.) with inline `:error` (the `field`/`checkbox`/`selection` components already accept `error` prop — wire it up).
- **REWORK** — Toast system is single-message, fixed 3 s, no severity. Replace with a small stack (info/warn/error) and dismissibility.

### DROP (specific to child-process model, not applicable)

- **DROP** — accserver.exe md5sum + auto-copy-into-each-instance-dir mechanism (`server_manager/service.go:101-140`, `instance.go:203-240`). Per-container architecture: the binary lives in the image; deployment is `docker pull`, not file copy.
- **DROP** — Wine command construction on Linux (`instance.go:338-350`). Containers either ship a Wine-enabled image or use the native Linux server (if/when Kunos ships one).
- **DROP** — UTF-16 LE BOM detection on stdout (`instance.go:367-379`). Same — handled inside the container's log writer, or by the image entrypoint.
- **DROP** — `cfg` subdirectory copy-before-start (`instance.go:298-325`). This is a quirk of the accserver expecting JSONs in `cfg/`. Bake into image / mount; not a host-orchestrator concern.
- **DROP** — `pages/status.vue` + the dead `/api/status` route. Already vestigial.
- **DROP** — Process-priority dropdown / core-affinity bitmask UI (`server_config/accweb.vue:64-72`). Container resource limits supersede.
- **DROP** — `EnableWindowsFirewall` toggle. Host firewall is out of scope when each instance is a container with explicit port mapping.
- **DROP** — JWT RS256 with on-disk private/public keypair auto-generated (`internal/pkg/helper/tokens.go`). Move to standard session/JWT issuance via a proper auth provider; do not invent.

### MISSING (we need this but accweb doesn't have it for multi-instance pause/wake)

- **MISSING** — **Pause / resume / "soft sleep"** per instance. accweb only has hard start/stop. For our per-container model we want pause (SIGSTOP / `docker pause`), resume, and idle-suspend (auto-pause when zero clients for N minutes). UI: third button next to Start/Stop on each card; status pill "paused" with timer.
- **MISSING** — **Container lifecycle**: create / pull / image-version selector / health check status. Need a "Create Instance" wizard that picks an image tag / ACC server version, not just edits JSON.
- **MISSING** — **Schedule editor**: cron-style auto-start/stop windows ("league night Tuesdays 20:00-23:00"). Today users have to use OS crontab.
- **MISSING** — **Resource view**: CPU%, memory, network per container, on the overview card. accweb has no system stats; per-container monitoring is the whole point of moving to containers.
- **MISSING** — **Bulk operations** beyond stop-all: bulk start, bulk pause, bulk clone-with-port-shift, bulk update image.
- **MISSING** — **Port allocator**: today the user types in UDP/TCP ports manually with no collision check. Per-container we need an "auto-assign next free port" affordance plus collision warnings across all instances.
- **MISSING** — **Audit log**: who did what when. Useful with real user accounts.
- **MISSING** — **Diff / preview before save**: show the JSON diff that will be written, especially since a save while running is silently refused (button just disappears — `pages/server.vue:6`).
- **MISSING** — **Live log streaming** (vs. snapshot). Logs page is a "Refresh" button against a static file.
- **MISSING** — **Container exec / console access** for ad-hoc admin chat commands (`/kick`, `/ban`) — accweb has no way to send admin commands; it can only show what the server logs back.
- **MISSING** — **Templates / saved configs** library: "GT3 30-slot Spa template" reusable across instances. accweb's clone is the closest, but coupled to an existing instance.
- **MISSING** — **Mobile responsiveness**. The single `max-device-width: 700px` rule in `main.scss:352` only strips outer margin; the multi-column grids and the live leaderboard table do not adapt.
- **MISSING** — **Dark/light theme toggle**. Hard-coded Steam-dark only.
- **MISSING** — **Multi-language**. i18n infra exists but only `en` is shipped.
- **MISSING** — **Webhook UI**: HTTP callbacks exist in backend but are configured solely in `config.yml`. Should be in the UI.

---

## 6. Recommendation

**Greenfield the UI. Vendor the data shapes, not the code.**

Reasoning:

1. **The frontend is on an EOL stack.** Vue 2.6 + vuex 3 + vue-i18n 8 + vue-router 3 + axios 0.24 + webpack 5 with non-Vite config + babel preset-stage-0 (deprecated since 2018) + Font Awesome via public CDN. A port to Vue 3 / Vite / Pinia / vue-i18n 9 / vue-router 4 / axios 1 touches every Options-API component (~20 SFCs, all `data() {...}` style). At that point you've rewritten the UI anyway.
2. **The architectural fit is poor.** Several core flows (advanced Windows config, wine command-line construction, in-process child process management, on-disk `cfg/` copying, exe md5 auto-update) are specific to the embedded-child-process model and need to be deleted. A new per-container backend wants a different live-state pipeline (probably container log follow + parsed-state pub-sub) and probably wants WebSockets/SSE instead of polling.
3. **The accessibility and validation story is thin.** Click-handlers on `<i>` tags, no aria, no client validation, single-message toast, no responsive design beyond margin stripping. Building these in from scratch is faster than retrofitting.
4. **But the data model and UX patterns are excellent and absolutely worth borrowing**, in this order of value:
   - The 7 typed forms for ACC JSONs (the field labels, the per-field number/checkbox/dropdown choices, the booleans-as-1/0 quirks).
   - The data tables (`cars.js`, `tracks.js`, `nationalities.js` — keep these verbatim, they're the canonical mapping).
   - The leaderboard layout + lap-time/gap math (`pages/live.vue:312-361`).
   - The Q/R + P/Q/R quick-session buttons.
   - The "Empty" checkbox pattern for not-round-tripping passwords.
   - The icon-row card layout for per-server actions.
   - The collapsible-with-import wrapper around each JSON section.
   - The role-mixin pattern (3 lines in main.js gates every component).
   - The export-zip endpoint shape.
   - The whole REST surface in §4 as the **minimum** API our backend must expose (plus the additions in §5 MISSING).
5. **Specific carry-overs the new implementation should keep faithful to:**
   - Per-section file import via drag-drop (improving on accweb's click-only).
   - Section-level Save (improving on accweb's monolith Save).
   - Polling replaced by SSE/WS.
   - Strict client validation using a JSON Schema generated from the Go structs (`internal/pkg/instance/config.go:87-213` is the source of truth).
   - JWT bearer + protected router guard (the pattern is fine; replace the three-password auth with proper users).

**Bottom line.** Treat accweb as a UX spec, not a codebase. Vendoring the Vue 2 frontend would force a same-week port to Vue 3 plus a rewrite of every backend integration point — strictly more work than greenfielding the SPA in a modern stack while re-using the data files, JSON shapes, and screen layouts.

---

## Key file/line references

Frontend
- `/tmp/audit/accweb/public/src/index.js:20-29` — router routes
- `/tmp/audit/accweb/public/src/index.js:84-96` — global role mixin
- `/tmp/audit/accweb/public/src/pages/overview.vue:127-132` — 10 s polling
- `/tmp/audit/accweb/public/src/pages/live.vue:268-291` — live polling + refreshRate
- `/tmp/audit/accweb/public/src/pages/live.vue:312-361` — lap-time + gap math
- `/tmp/audit/accweb/public/src/pages/logs.vue:40-48` — snapshot-only logs
- `/tmp/audit/accweb/public/src/pages/status.vue:38` — calls dead `/api/status`
- `/tmp/audit/accweb/public/src/components/server.vue:6-17` — per-card icon row
- `/tmp/audit/accweb/public/src/components/server_config/event.vue:29-32` — Q/R + P/Q/R presets
- `/tmp/audit/accweb/public/src/components/server_config/settings.vue:4-17` — password "is empty" pattern
- `/tmp/audit/accweb/public/src/components/server_config/accweb.vue:13-29` — Windows-only advanced section
- `/tmp/audit/accweb/public/src/components/collapsible.vue:38-48` — JSON import + parse-error banner
- `/tmp/audit/accweb/public/src/components/filereader.vue:1-7` — hidden-input file picker (no drop zone)
- `/tmp/audit/accweb/public/src/store/auth.js` — token+role in localStorage
- `/tmp/audit/accweb/public/src/store/error.js` — single-message 3 s toast
- `/tmp/audit/accweb/public/src/main.scss:352` — only media query
- `/tmp/audit/accweb/public/src/data/{cars,tracks,nationalities}.js` — canonical ACC reference tables
- `/tmp/audit/accweb/public/package.json` — full dep list (all majors behind)

Backend
- `/tmp/audit/accweb/internal/app/server.go:118-154` — full route table
- `/tmp/audit/accweb/internal/app/server.go:199-226` — three-password auth
- `/tmp/audit/accweb/internal/app/handler_instances.go:146-162` — password reconciliation logic
- `/tmp/audit/accweb/internal/app/handler_instances.go:348-365` — export zip
- `/tmp/audit/accweb/internal/pkg/instance/config.go:87-213` — ACC JSON structs (schema source of truth)
- `/tmp/audit/accweb/internal/pkg/instance/instance.go:298-350` — child-process / wine / `cfg/` copy
- `/tmp/audit/accweb/internal/pkg/instance/instance.go:367-379` — UTF-16 BOM detection
- `/tmp/audit/accweb/internal/pkg/server_manager/events/logparser/logparser.go:65-88` — 20-regex log parser driving live state
- `/tmp/audit/accweb/internal/pkg/server_manager/events/callback/callback.go:16-49` — webhook callback config
- `/tmp/audit/accweb/internal/pkg/cfg/cfg.go:50-79` — auth + callback YAML config
- `/tmp/audit/accweb/docs/swagger.json` — full API spec
