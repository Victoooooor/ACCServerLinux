# Known Issues

## ✅ RESOLVED — Lazytainer auto-pause under `--network=host`

**Symptom.** Sidecar `lazytainer-<uuid>` is in restart loop with:
```
panic: runtime error: index out of range [0] with length 0
goroutine 1 [running]:
main.configureFromLabels()
	github.com/lazytainer/lazytainer.go:60
```

ACC instance container keeps running indefinitely; no idle-pause ever
fires.

**Root cause.** Lazytainer's `configureFromLabels()` calls
`os.Hostname()` to discover its own container ID. On
`--network=host`, Docker sets the container's hostname to the HOST's
hostname (e.g. `VICTOR-ARCH`), not the container's short ID. Lazytainer
then queries `containers/json?filters={"id":["VICTOR-ARCH"]}` and gets
zero results, then accesses `containers[0]` → panic.

**Upstream status.** Lazytainer (`vmorganp/Lazytainer`) does not document
support for host networking; no `LAZYTAINER_SELF_ID` env override
exists. Tested with `:2.0.10` (currently `:latest`) and `:2.0.19`,
both panic identically.

**Why we need host networking.** Lazytainer reads packet counts on the
configured `netInterface` (default `eth0`) using a pcap-style counter.
On a bridge network it sees the container's `veth*`, not the host's
`eth0` where the real game UDP traffic lands. Without seeing host
eth0, it cannot detect wake-on-traffic, which defeats the entire
purpose of the sidecar.

**Fix (landed).** Forked lazytainer + added env-based self-discovery
override. Source vendored in `lazytainer-fork/`; image built as
`acc-lazytainer:latest`. SidecarManager passes
`LAZYTAINER_SELF_NAME=<container_name>` at create time. Also added
`CONTROLLER_HOST_NETIFACE` env so the operator can name the host's
primary NIC (most cloud VMs use `eth0`; bare-metal Arch was `eno2` on
the dev rig).

Verified: sidecar `Up`, restarts=0, log shows
`netInterface:eno2 ports:[9231 9232] sleepMethod:pause` and
"0 received out of 5 packets needed to restart container" (pcap
counter on eno2 wired and counting). Will auto-pause the paired ACC
instance after `inactiveTimeout` (default 1800s) with no traffic;
on inbound packet, unpauses.

**Build the patched image whenever you bump the controller:**
```sh
cd lazytainer-fork
docker build -t acc-lazytainer:latest .
```

---



## ✅ RESOLVED — accServer.exe self-terminates under Wine after lobby registration

**Root cause: entrypoint ran with cwd = config dir, but accServer expects
cwd = server install dir and reads configs from `./cfg/<file>.json`.**
With cwd = `/opt/server/cfg` it looked for `cfg/cfg/<file>.json` which
didn't exist, fell back to defaults, and the defaults have
`ignorePrematureDisconnects=1` which Kunos's anti-Wine check refuses.
Three orthogonal fixes landed:

1. `acc-server-wine/entrypoint.sh`: `cd /opt/server` (parent of `cfg/`),
   not `/opt/server/cfg`. Now `./cfg/*.json` resolves to our bind-mounted
   configs.
2. `controller/src/instance/config_io.cpp`: write configs as UTF-16LE
   without BOM (matches accServer's own output format; UTF-8 was
   silently rejected per ACC Server Admin Handbook §III.2).
3. `scripts/smoke-test.sh`: payload now includes a non-race session
   (P) in addition to R. Per handbook §IV remark 1, accServer refuses
   to start without at least one non-race session.

Verified: `status=running restarts=0`, `udp 0.0.0.0:9231` +
`tcp 0.0.0.0:9232` LISTENING, accServer log shows `Starting server
smoke-test` (our serverName), `FileToStruct cfg/eventRules.json` (our
configs picked up), no Wine-related exit.

## Historical (the original issue — kept for context)

### Symptom

**Symptom.** Per-instance ACC container reaches:

```
RegisterToLobby succeeded
==ERR: This server is only supported on Windows operating systems. ...
Sent lobby registration request for monza
```

Then exits (code 0 or 1, varies). Docker's `restart: unless-stopped`
loops it.

**Reproducibility.** 100% on the dev rig:

- Linux 7.0.8-arch1-1
- ACC dedicated server v256 (Steam AppID 1430110, depot fetched 2026-05-19)
- Wine 8.0 (Debian stock), Wine 11.0 (WineHQ stable), GE-Proton10-34 —
  all three produce the same exit point.

**Confirmed NOT the cause.**

- `ignorePrematureDisconnects` setting — fixed default to 0 in
  `controller/src/instance/config.hpp` per Kunos's own warning text;
  exit point unchanged.
- Encoding — controller now writes settings.json as UTF-16LE
  (no BOM, matching accServer's own output format); exit point unchanged.
- Wine version — Wine 11 with NTSYNC-capable code paths does not help.
- Proton runtime — GE-Proton's bundled Wine + Steam runtime + protonfixes
  still exits at the same point. Proton's launcher gets as far as
  `wineserver: using server-side synchronization`, then accServer's exit
  takes the whole tree down.
- Steam DLLs — `steamclient*.dll`, `steamwebrtc*.dll`, `tier0_s*.dll`,
  `vstdlib_s*.dll` are mirrored next to accServer.exe at install time
  (see `scripts/install-acc-server.sh`).

**Likely root cause.**

Two possibilities, not mutually exclusive:

1. **accServer's config parser silently rejects our file** and falls back
   to internal defaults. accServer's own `cfg/current/settings.txt`
   (which is what it ACTUALLY runs with) shows defaults like
   `serverName = "ACC Server (please edit settings.json)"` regardless of
   what we write. accServer expects fields like `isPrepPhaseLocked`,
   `doDriverSwapBroadcast`, `latencyStrategy` that the accweb-era
   schema we ported doesn't include. Defaults then trip the
   "running on Wine with unsafe settings" exit path.

2. **Kunos hardened the anti-Wine detection in v256.** Some 2024-2025
   change to accServer.exe may detect Wine via a syscall/registry probe
   AFTER lobby reg and refuse to keep running. The Wine warning printed
   ("Running WINE may work dependent on your settings") implies a
   specific settings combination is required, but no community user has
   reproducibly published a working one for v256 under Wine 11.

**Fix path forward (NOT done yet).**

Most promising next step: update `controller/src/instance/config.hpp`'s
`SettingsConfig` struct to match accServer v256's expected schema (add
`isPrepPhaseLocked`, `doDriverSwapBroadcast`, `latencyStrategy`, drop
fields accServer no longer accepts). Then re-test whether accServer
keeps running once it loads OUR config rather than its defaults.

Cross-check by extracting strings from the actual accServer.exe binary:

```sh
strings server/server/accServer.exe | grep -iE 'settings|password|lock' | head -50
```

That gives the canonical field list as compiled in.

**Status as of last test.**

- Infrastructure (controller, lazytainer sidecar, socket-proxy,
  per-instance container, DLLs, UTF-16LE config writer) is fully
  working. `docker ps` shows the instance container + sidecar both
  spawned with correct labels, ports, and bind mounts.
- accServer.exe boots, parses (or rejects) config, loads Monza,
  prints `Listening to TCP 9601 | UDP 9600`, reaches lobby reg, exits.
- Restart loop on every Wine flavor tried.

End-to-end smoke test (`scripts/smoke-test.sh`) currently expects to
exercise the API surface, NOT actual game traffic; it passes 15/15
even though the spawned container is in its restart loop, because the
smoke verifies "container exists / paused / stopped via Docker API"
not "accServer.exe is alive and accepting drivers."
