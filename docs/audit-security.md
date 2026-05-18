# accweb Security Audit

**Target**: `github.com/assetto-corsa-web/accweb` @ commit `c4e4f37` (2026-01-24, "feat: Global Entry List #291" — current HEAD).
**Scope**: Go backend, Dockerfile, compose, auth/middleware/handlers.
**Frontend (Vue)**: import handled client-side via FileReader; not server-attack-surface, so out-of-scope.

---

## 1. Authentication Model

**Algorithm**: JWT, RS256, 4096-bit RSA keypair auto-generated on first run.
- `internal/app/server.go:170-176` — `gin-jwt/v2` middleware, `SigningAlgorithm: "RS256"`, `PrivKeyFile`/`PubKeyFile` paths.
- `internal/pkg/helper/tokens.go:48` — `rsa.GenerateKey(rand.Reader, 4096)` if no key files.
- Keys written to `secrets/token.private` (mode `0700`) and `secrets/token.public` (mode `0755`) (`tokens.go:86,91`). Default location is relative to CWD.

**Password storage**: PLAINTEXT IN YAML. No hashing whatsoever.
```go
// internal/app/server.go:209-211
isAdmin := password == config.Auth.AdminPassword
isMod := password == config.Auth.ModeratorPassword || isAdmin
isRO := password == config.Auth.ReadOnlyPassword || isMod
```
Comparison is `==` (non-constant-time, timing-oracle theoretically possible but tiny window). No bcrypt/scrypt/argon2 anywhere.

**Session vs JWT**: Pure JWT. No server-side session store. Logout is JWT-side only:
```go
// internal/app/server.go:270
r.GET("/api/logout", authMiddleware.MiddlewareFunc(), authMiddleware.LogoutHandler)
```
`gin-jwt`'s `LogoutHandler` only clears the JWT cookie if cookie mode is enabled — here it's header mode (`TokenLookup: "header:Authorization,query:token"`, `server.go:172`). So logout is a **no-op for clients using the Authorization header**; the JWT remains valid until `Timeout` expires (default 20m, `cfg.go:107`; container default not set — falls through to 20m).

**Token lookup**: `header:Authorization,query:token` (`server.go:172`). The `query:token` fallback is a footgun: tokens leak via browser history, referrer headers, gin's default access log, reverse-proxy logs.

**Rotation at runtime**: NONE. Passwords are read once at `cfg.Load()`. To rotate you must restart the process. The 3 passwords are env-vars only (no admin UI to change them).

**Default password handling**: Docker image ships with hardcoded defaults:
```dockerfile
# Dockerfile:40-42
ACCWEB_ADMIN_PASSWORD=weakadminpassword
ACCWEB_MOD_PASSWORD=weakmodpassword
ACCWEB_RO_PASSWORD=weakropassword
```
Same defaults in `docker-compose.yml:19-21`. **No "must change on first login"** prompt, no warning at startup if defaults are detected. If operator forgets to override, the box is owned the moment it hits port 8080.

**Empty-password admin login**: If admin password is set to empty string (`""`), an empty POST `{"password":""}` succeeds as admin (the `==` matches). No min-length check.

**Userless model**: There is no concept of users — just three shared passwords. `UserName` is hardcoded `"username"` (`server.go:218`). No audit trail of *who* did what.

---

## 2. Authorization (RBAC)

Three flat tiers: admin > mod > readonly. Enforced by **middleware on route groups**, not per-handler.

```go
// internal/app/server.go:128-153
mod := api.Group("")
mod.Use(ACCWebAuthMiddleware(ACCWebAuthLevel_Mod))
  mod.POST("/servers/stop-all", ...)
  mod.POST("/instance/:id/start", ...)
  mod.POST("/instance/:id/stop", ...)

adm := api.Group("")
adm.Use(ACCWebAuthMiddleware(ACCWebAuthLevel_Adm))
  adm.POST("/instance", ...)         // create
  adm.POST("/instance/:id", ...)     // save
  adm.DELETE("/instance/:id", ...)
  adm.POST("/instance/:id/clone", ...)
  adm.GET/POST("/configure/global-entrylist", ...)
  adm.GET/POST("/configure/global-ban", ...)
```

Middleware (`server_auth_middleware.go:19-37`) — straightforward, no obvious bypass.

**Findings**:
- `GET /api/instance/:id` (`server.go:123`) is **readonly-accessible** but returns `centralEntryListPath` (filesystem path) and entire entrylist + driver IDs. Passwords ARE redacted (`handler_instances.go:50-57`).
- `GET /api/instance/:id/logs` (`server.go:124`) is **readonly-accessible** and returns the *raw* ACC server log file. ACC's accServer.exe historically prints admin commands and chat verbatim. Readonly users see everything admins type in-game.
- `GET /api/instance/:id/export` (`server.go:126`) — readonly can **download the full instance config zip**. The handler at `handler_instances.go:348-365` calls `ExportConfigFilesToZip()` which serializes `s.AccCfg.Settings` — including `Password`, `AdminPassword`, `SpectatorPassword` (`instance.go:255-296`, no password stripping). **Readonly users can extract the admin password of the ACC server instance**.

**Privilege escalation paths**:
1. `query:token` log-leak → reuse to impersonate higher-tier (if higher-tier ever logged in via URL).
2. Readonly user downloads `/api/instance/:id/export` → gets ACC admin password → in-game admin → can also use it to authenticate to other instances if password is reused.
3. JWT lifetime is `Timeout` (20m default) but `MaxRefresh: time.Hour` (`server.go:177`) — a 20-minute token can be refreshed up to 1h after issuance, so a leaked token is good for ~1h20m worst case.

---

## 3. Brute-Force Protection

**Nothing**. Zero rate limiting, zero account lockout, zero CAPTCHA, zero fail2ban hooks.
- `grep -rn "RateLimit\|tollbooth\|limiter\|lockout"` returns no backend hits.
- `gin-jwt` v2.10.3 has no built-in throttle.
- `POST /api/login` is unauthenticated and unrestricted. With 3 shared passwords (admin/mod/ro) and CPU-bound HMAC-free RSA signing, a single attacker can do thousands of guesses/sec until they get one of three short passwords.

**Defaults to**: hoping you put it behind a reverse proxy that does rate limiting. There is no in-app fallback.

---

## 4. Input Validation

Per endpoint accepting POST/PUT:

| Endpoint | Validation | Notes |
|---|---|---|
| `POST /api/login` | None beyond `ShouldBind` JSON shape (`server.go:201`) | No length cap, no charset check |
| `POST /api/instance` (new) | `ShouldBindJSON` only (`handler_instances.go:101`) | Whole AccConfigFiles accepted as-is; integer ranges unchecked except `CpuPriority` whitelist and `CoreAffinity` cap (`instance.go:139-145`). Server name → ends up in `Content-Disposition` filename (`handler_instances.go:363`) but the path uses `id` not name, so no injection there. `ServerName` is appended to disk via `configuration.json` only — no shell context. |
| `POST /api/instance/:id` (save) | Same JSON-shape bind only (`handler_instances.go:141`) | No schema for known-good fields. `id` is a Go map key, not a path component on disk — looked up via `s.servers[id]` (`server_manager/service.go:194`), so traversal in `id` is harmless. But `id` ends up in returned filename header verbatim (`handler_instances.go:363`) — possible HTTP response splitting if id contains `\r\n` (Gin sanitizes headers though; low risk). |
| `POST /api/configure/global-entrylist` | `BindJSON` only (`handler_configure.go:48`) | Driver records stored raw |
| `POST /api/configure/global-ban` | `BindJSON` only (`handler_configure.go:98`) | No dedup beyond playerId equality |

**Path traversal**: Instance IDs are generated server-side (`strconv.FormatInt(time.Now().Unix(), 10)`, `service.go:202`) and looked up via map — **not** user-controllable as filesystem path. Globally there is no `filepath.Clean` discipline, but no path component is taken from request body either. The one risk vector is `Cfg.Path` which is set from disk at `LoadServerFromPath` and trusted thereafter.

**JSON schema validation**: None — Go struct tags only enforce types, not ranges or string formats. A client can pass `Rain: 9999` or `TimeMultiplier: -1` and it'll be persisted.

**Size limits**: No `http.MaxBytesReader`, no `MaxMultipartMemory` override. Gin defaults (`32 MiB` for multipart) apply; raw JSON body is unbounded — a 10 GB POST will be read into memory. **DoS vector** for any authenticated user (and unauthenticated against `/api/login`).

**Webserver timeouts**: `webserver.write_timeout: 5` / `read_timeout: 5` exist in config struct (`cfg.go:38-43`) but **are never applied** to `http.Server` — `r.Run()` / `r.RunTLS()` use Gin's defaults (no timeouts). The fields are dead code.

---

## 5. File Upload / Import Config

**No server-side file upload exists.** "Import config" is a frontend-only feature:
```js
// public/src/components/filereader.vue:24-33
loadTextFromFile(ev) {
  const file = ev.target.files[0];
  const reader = new FileReader();
  reader.onload = e => { this.$emit("load", e.target.result); ... }
  reader.readAsText(file);
}
```
File is parsed in-browser, contents are emitted as a JS object, and the resulting form state is later POSTed as JSON to `/api/instance` or `/api/instance/:id`. No multipart endpoint, no zip-slip risk, no on-server temp file.

**Export**, however, **generates** a zip in-memory (`instance.go:255-296`) — safe (filenames are constants).

---

## 6. Process Spawning Attack Surface

`internal/pkg/instance/instance.go:338-350`:
```go
func (s *Instance) prepareCommandAndArgs() {
    command := "." + string(filepath.Separator) + accDedicatedServerFile
    var args []string
    if runtime.GOOS == "linux" && !cfg.SkipWine() {
        command = "wine"
        args = []string{accDedicatedServerFile}
    }
    cmd := exec.Command(command, args...)
    cmd.Dir = s.Path
    s.cmd = cmd
}
```

**Verdict: command-injection-safe** for the main spawn path.
- `command` and `args` are **constants** — `"wine"` and the literal string `"accServer.exe"`. Nothing from the request body, instance name, or AccCfg flows into the process arguments.
- `cmd.Dir` is `s.Path`, server-controlled (built from `path.Join(s.config.ConfigPath, id)` where `id` is the server-generated unix timestamp).
- Communication with accServer is via config files in `cmd.Dir`, not stdin/argv.

**Windows advanced path (`server_manager/events/windowsadv/helpers.go`) is more interesting**:
```go
// helpers.go:13
args := []string{fmt.Sprintf("$Process = Get-Process -Id %d; $Process.ProcessorAffinity=%d", pid, value)}
cmd := exec.Command("PowerShell", args...)
```
`pid` and `value` are `int` and `uint` respectively (Go-typed), not strings — so injection-safe by virtue of type system. **HOWEVER**, the `name="ACCSERVER_%d"` firewall rules at `helpers.go:34,43` only take `int` so they're safe too. **Net assessment**: no command-injection vector reachable from the HTTP API.

**Process isolation**: `wine accServer.exe` runs as the same user as accweb. Dockerfile (line 23) uses `alpine:3.18` and `apk add wine` — `wine` running as **root** inside the container (no `USER` directive). If accServer.exe ever has an RCE, it's root-in-container, then write to `/accserver` volume which may be host-mounted.

---

## 7. CORS / Security Headers

```go
// internal/app/server.go:76-79
corsConfig := cors.DefaultConfig()
corsConfig.AllowOrigins = []string{config.CORS.Origins}
r.Use(cors.New(corsConfig))
```

`gin-contrib/cors` detects `["*"]` and sets `AllowAllOrigins=true`, sending `Access-Control-Allow-Origin: *`. `AllowCredentials` is left at the default (`false`), and the JWT is sent via `Authorization` header — which browsers will not send cross-origin without an explicit CORS preflight unless `AllowCredentials=true`. So `*` is *less* dangerous than it sounds: a cross-origin site cannot read responses with a stolen credential, but it can still:
- send `simple` POSTs (text/plain) without preflight — and since accweb only checks JWT in `Authorization` header (not cookie), CSRF is structurally hard. **OK on this dimension.**
- the `query:token` fallback re-opens CSRF for state-changing GETs that aren't enforced (login/refresh).

**Other security headers**: None set. No CSP, no X-Frame-Options, no X-Content-Type-Options, no HSTS, no Referrer-Policy, no Permissions-Policy. Frontend is served from same origin as API.

---

## 8. TLS

Built-in via Gin's `r.RunTLS(host, certFile, keyFile)` (`server.go:90`).
- Toggle: `webserver.tls: bool` (`cfg.go:40`), env `ACCWEB_ENABLE_TLS` (default `false`).
- Cert paths: `ACCWEB_CERT_FILE=/sslcerts/certificate.crt`, `ACCWEB_PRIV_FILE=/sslcerts/private.key` (Dockerfile:38-39).
- No HTTP→HTTPS redirect. No auto-cert (Let's Encrypt) — README:13 says "accweb will probably support automatic Letsencrypt certificates in the future" (still aspirational).
- No reload-on-file-change. To rotate cert: restart.
- **Defaults to TLS off** in Docker. Production-ish defaults push a plaintext admin password.
- No `MinVersion: tls.VersionTLS12` / cipher pinning — relies on Go stdlib defaults (TLS 1.0+ on older Go; current Go 1.23 toolchain defaults are sane: TLS1.2 min by default).

---

## 9. Secrets In Transit / At Rest

**Admin/mod/ro passwords**:
- *At rest*: plaintext in `config.yml` on disk (file mode whatever `umask` produces, typically `0644`).
- *In transit*: plaintext over the wire if `tls: false` (default). Sent as JSON `{"password":"..."}` in POST `/api/login`. Once the JWT is issued, subsequent requests don't transmit the password.

**Per-instance ACC server passwords** (`SettingsJson.Password`, `AdminPassword`, `SpectatorPassword`):
- *At rest*: stored in `settings.json` in each instance directory, written via `helper.SaveToPath` with mode `0655` (`file.go:107`). **No encryption.** Anyone with shell access to the host can `cat` them.
- Mode `0655` is unusual — read+exec for everyone, write for owner. World-readable.
- *Exposed via API*: stripped on `GET /api/instance/:id` (good), but **leaked verbatim via `GET /api/instance/:id/export`** to any readonly user (see §2).

**JWT private key**: `secrets/token.private`, mode `0700`. Decent. World-unreachable.

**JWT public key**: `secrets/token.public`, mode `0755` — executable bit on a key file, harmless but sloppy.

---

## 10. CSRF

No explicit CSRF protection (no token, no SameSite cookie attribute — because no cookie is used at all).
- JWT is delivered to the client via JSON response body and is expected to be stored client-side (likely `localStorage`).
- Client must echo it in `Authorization: Bearer ...` header.
- Browsers do **not** auto-attach `Authorization` headers cross-origin, so traditional CSRF (forged form POST from evil.com) does not authenticate.
- **BUT**: `query:token` lookup means `<img src="http://accweb/api/instance/1/start?token=LEAKED">` from a malicious page would trigger the state change *if the token has previously been logged/leaked*. Lower probability than cookie CSRF but non-zero.
- XSS in any served content (no CSP) → full token theft from `localStorage`. Frontend is Vue and looks careful, but no CSP means a single mistake is fatal.

---

## 11. Dependency Hygiene

`go.mod` requires:
- `github.com/appleboy/gin-jwt/v2 v2.10.3` — current.
- `github.com/gin-contrib/cors v1.7.5` — current (latest ~1.7.x).
- `github.com/gin-gonic/gin v1.10.0` — Feb 2024; current is 1.10.1 (security patch March 2025 around path traversal in `static`/`SaveUploadedFile`). **Minor lag**.
- `github.com/golang-jwt/jwt/v4 v4.5.2` — `v4` is in maintenance; the project recommends `v5`. v4.5.2 includes the 2024 vuln fixes; OK.
- `github.com/sirupsen/logrus v1.9.3` — current.
- `golang.org/x/crypto v0.36.0`, `x/net v0.38.0`, `x/text v0.24.0`, `x/sys v0.32.0` — all reasonably recent (early-mid 2025).
- `go 1.23.0`, toolchain `go1.24.2` — current.
- Uses **deprecated `io/ioutil`** in `helper/tokens.go:9` and `helper/file.go:10`. Cosmetic.

**No `gosec` / `govulncheck` ever run** (no CI evidence). `govulncheck` would likely flag the gin 1.10.0 → 1.10.1 path issue (GHSA in `c.SaveUploadedFile` and `c.FileAttachment` — accweb uses neither directly, so probably not exploitable, but worth pinning).

**Overall**: deps are not stale by years, but no automated patching. No `dependabot.yml` or `renovate.json` in the repo.

---

## 12. Logging & PII

- `gin.Default()` is used in dev mode (`server.go:73`) — logs every request including `?token=...` query strings. In release mode (`!config.Dev`), `gin.New() + gin.Recovery()` is used — **no request logger at all** (`server.go:69-71`). So in prod the access log silence accidentally protects token-leak via stdout, but it also means **zero audit trail** of who started/stopped/deleted what.
- `logwriter.handleEvent` at `logwriter.go:74-79` logs the full instance stdout at debug level including any in-game chat/admin commands.
- Callback dispatch logs the entire JSON payload at debug (`callback.go:85`): `"processing callback client " + c.Url + " event " + info.Name + " with body: " + string(buf)` — includes player IDs and metadata. Debug-only, but if debug enabled (`ACCWEB_LOGLEVEL=debug`), PII to disk.
- No password in any log line that I found.
- Errors are bubbled to the client with `newAccWError(err.Error())` — e.g. `handler_instances.go:108`. Filesystem errors leak path information back to the client (`"open /accserver/cfg/...: permission denied"`). Information disclosure on the low-severity end.

---

## 13. Severity-Ranked Findings

| Sev | # | Finding | One-line fix |
|---|---|---|---|
| **CRITICAL** | F1 | Default Docker passwords (`weakadminpassword`/`weakmodpassword`/`weakropassword`) are functional and there is no startup warning if unchanged. | Refuse to boot if any password matches a `default-*` blocklist; require operator to set them. |
| **CRITICAL** | F2 | Plaintext shared passwords compared with `==`; no hashing, no per-user accounts, no rotation without restart. | Replace with bcrypt/argon2 hashes in config, or move to a proper user table with hashed credentials. |
| **HIGH** | F3 | No rate limit / lockout on `POST /api/login`. Three short passwords brute-forceable in minutes. | Add an in-process limiter (e.g. `github.com/didip/tollbooth`) keyed on client IP, plus exponential backoff. |
| **HIGH** | F4 | Read-only users can `GET /api/instance/:id/export` and recover the per-instance ACC `AdminPassword`/`Password`/`SpectatorPassword` in plaintext (`handler_instances.go:348-365`, `instance.go:255-296`). | Strip the three password fields in `ExportConfigFilesToZip` (or gate export behind admin). |
| **HIGH** | F5 | TLS off by default; admin password posted in cleartext on the default Docker config. | Flip `ACCWEB_ENABLE_TLS=true` default, ship a self-signed bootstrap cert, or refuse non-TLS bind to non-loopback. |
| **HIGH** | F6 | Logout is a no-op for header-auth clients; leaked JWT valid for `Timeout`+`MaxRefresh` (~80m default) with no revocation list. | Maintain a server-side denylist of revoked `jti` claims, or shorten `Timeout` materially and remove `query:token` lookup. |
| **MEDIUM** | F7 | `TokenLookup: "header:Authorization,query:token"` exposes JWTs in URLs, referrers, proxy logs, and re-introduces CSRF for GETs. | Drop `query:token`; use WebSocket sub-protocol or header-only. |
| **MEDIUM** | F8 | No request body size limit; unbounded JSON POSTs from any authenticated user (and `/api/login` from unauthed). | Wrap body reader with `http.MaxBytesReader` (e.g. 1 MiB) at middleware level. |
| **MEDIUM** | F9 | Config-declared `read_timeout`/`write_timeout` are dead code — never wired to `http.Server`. | Construct `&http.Server{ReadHeaderTimeout:..., WriteTimeout:..., IdleTimeout:...}` and pass via `r.RunListener`. |
| **MEDIUM** | F10 | No CSP / X-Frame-Options / HSTS / X-Content-Type-Options. XSS in the Vue bundle → token theft from localStorage. | Add a `secure_headers` middleware with strict CSP, X-Frame-Options DENY, HSTS when TLS. |
| **MEDIUM** | F11 | Container runs as root (no `USER` in Dockerfile); wine + accServer.exe inherit root. | Add `USER 1000:1000` with mkdir/chown for /accserver, /accweb, /sslcerts. |
| **MEDIUM** | F12 | `CORS=*` default in Docker; benign for header-auth but allows any origin to elicit responses (info leak through cached preflights / browser side channels). | Default to empty or `http://localhost` and require operator opt-in. |
| **MEDIUM** | F13 | `settings.json` containing ACC admin/spec passwords written world-readable (`0655`), as is exported zip. | Use `0600` and tighten directory perms; encrypt password fields at rest. |
| **LOW** | F14 | Errors echoed back to the client expose filesystem paths and internal error strings. | Wrap with sanitized error responses; log full error server-side only. |
| **LOW** | F15 | Gin `1.10.0` lags `1.10.1` security patch; deprecated `io/ioutil` usage in `tokens.go`/`file.go`. | Bump dep, replace with `os.WriteFile`/`os.ReadFile`. |
| **LOW** | F16 | No audit log in release mode (gin.New without logger). Cannot answer "who deleted instance X?". | Add structured audit middleware that logs auth subject + action + outcome to a dedicated file. |
| **LOW** | F17 | UserName hardcoded `"username"`; no concept of identities. | Add multi-user / API-key model when refactoring auth. |
| **LOW** | F18 | No `govulncheck` / dependabot in CI. | Add `.github/workflows/security.yml` with `govulncheck ./...`. |
| **LOW** | F19 | JWT private key written `0700` (good), public key `0755` (executable bit on a key file). Cosmetic. | Use `0600`/`0644`. |
| **LOW** | F20 | Non-constant-time password comparison (`==`). | `subtle.ConstantTimeCompare` after fixed-length hash. (Becomes irrelevant once F2 is fixed.) |

---

## 14. Overall Security Posture

**Grade: D**

Justification: the *codebase itself* is small, readable, and not riddled with classic bugs — no SQLi (no DB), no command injection (process args are constants), no obvious path traversal (IDs are server-minted), import is client-side (no zip-slip). The Go is reasonable.

What earns the D is the **auth model**:
1. Plaintext shared passwords, three of them, no hashing, no rotation without restart, no rate limit, no lockout, no audit log.
2. Docker ships with hardcoded functional default passwords and TLS off.
3. A readonly user can extract the in-game admin password via `/export`.
4. JWT logout is non-revoking for the actually-used header flow.

This is roughly the security profile of a 2010-vintage home-router admin panel. The blast radius is contained (one game server, no DB, no user PII at scale), which is why it's not an F.

**Trust on public internet behind only a strong password?**
**No.** With no brute-force defense and no TLS by default, exposing 8080 to the open internet is a matter of "when" not "if". A 16-char password is 2^104 keyspace which is fine for *theoretical* brute-force, but practically the lack of any throttling means even a moderate dictionary attack is unimpeded, and any TLS-stripping/MitM on the network path recovers the password instantly. Also: a CVE in any direct or transitive dep (Gin, gin-jwt, anything in the chain) is unpatched until someone notices, because no `govulncheck` is wired.

**Trust behind Tailscale only?**
**Yes, with reservations.** Tailscale gives you mTLS-equivalent transport encryption and identity at the network layer, which obviates F1, F3, F5, F10, F11 (mostly), F12. You still want to fix F4 (readonly export of passwords) if you're sharing the tacnet with people who shouldn't see ACC admin passwords. You'd also want to address F6 (non-revoking logout) if multiple people share access. With Tailscale + F4 fixed + a strong (changed!) admin password, this is acceptable for a hobbyist single-operator setup.

**Recommendation for fork-vs-greenfield**: the security debt here is exactly the kind of stuff you don't want to inherit silently. Forking is fine *if* the first PR rewrites the auth model (F1, F2, F3, F4, F6 together). If the rest of the codebase is what you want, that's a 1-2 day cleanup. If you're already considering greenfield for non-security reasons, the absence of any user model / audit trail / rotation story is another point in greenfield's favor.

---

## File:Line Reference Index

- Auth/login: `/tmp/audit/accweb/internal/app/server.go:168-275`
- RBAC middleware: `/tmp/audit/accweb/internal/app/server_auth_middleware.go:19-37`
- Route table: `/tmp/audit/accweb/internal/app/server.go:100-155`
- Password compare: `server.go:209-211`
- JWT keygen: `/tmp/audit/accweb/internal/pkg/helper/tokens.go:14-98`
- Config loader: `/tmp/audit/accweb/internal/pkg/cfg/cfg.go:82-113`
- Instance spawn: `/tmp/audit/accweb/internal/pkg/instance/instance.go:338-350`
- Windows powershell/wmic/netsh shells: `/tmp/audit/accweb/internal/pkg/server_manager/events/windowsadv/helpers.go:1-46`
- File I/O (perms): `/tmp/audit/accweb/internal/pkg/helper/file.go:100-126`
- Logwriter (instance stdout): `/tmp/audit/accweb/internal/pkg/server_manager/events/logwriter/logwriter.go:60-80`
- Callback client: `/tmp/audit/accweb/internal/pkg/server_manager/events/callback/callback.go:32-93`
- Export-with-passwords: `/tmp/audit/accweb/internal/pkg/instance/instance.go:255-296`, `/tmp/audit/accweb/internal/app/handler_instances.go:348-365`
- Dockerfile defaults: `/tmp/audit/accweb/Dockerfile:36-46`
- Compose defaults: `/tmp/audit/accweb/docker-compose.yml:14-23`
- Frontend file-reader (client-side import): `/tmp/audit/accweb/public/src/components/filereader.vue:20-36`
