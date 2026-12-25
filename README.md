# morfMonitor

*Read in another language: **English** (this document) · [Français](README.fr.md).*

[![Version](https://img.shields.io/badge/version-0.28.10-blue)](CHANGELOG.md)
![C++](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus)
![Qt](https://img.shields.io/badge/Qt-6-41CD52?logo=qt)
![License](https://img.shields.io/badge/License-GPL--3.0--only-blue)

**morfMonitor - the single source of truth about a machine's state.**

It collects system information, keeps it fresh, and exposes it as JSON. That is
all. **It displays nothing.**

The goal: no application in the morfSystem ecosystem should query the operating
system itself. They all read morfMonitor instead.

## HTTP API

| Route | Contents |
|---|---|
| `GET /api/system` | hostname, OS, kernel, architecture, model, uptime, boot time |
| `GET /api/resources` | CPU (%, frequency), load, memory, swap, disk, temperatures, throttling |
| `GET /api/network` | interfaces, IPv4, IPv6, MAC address, state |
| `GET /api/services` | systemd services (with their CPU/memory usage), network probes, morfBeacon-discovered apps |
| `GET /api/reboot` | cause of the last reboot, with a confidence level |
| `GET /api/config` | effective configuration (what is supervised) |
| `GET /api/all` | everything, in a single request |
| `GET /api/events` | recent event journal, 24 h window (contract `morfhistory/1`) |
| `GET /api/stats/daily` · `/quarterly` · `/annual` · `/life` | supervision aggregates: incidents, downtime, availability over time |
| `GET /api/health/history?service=` | 48 h health history per service (uptime, heap), sampled at each `/status` |
| `GET /api/logs?source=&limit=` | captured ESP32 UDP log lines (RAM ring, ~400 lines per source) |
| `GET /api/logs/download?source=` · `GET /api/logs/diagnostic?source=` | the same logs as a text file, and a device's diagnostic bundle (constants + health history + logs) |
| `POST /api/updates` · `GET /api/updates/<id>` | start an update, then follow its operation (relayed to the local morfUpdate agent) |
| `POST /api/versions/check` | refresh the "latest release" cache now instead of waiting for its TTL |
| `POST /api/restart` | restart a whitelisted service (relayed to morfUpdate, followed through `/api/updates/<id>`) |
| `POST /api/machines/forget` | forget a machine learned from the beacon registry (`{"host": "..."}`) |

**Temporal memory (`morfhistory/1`).** Beyond "now", morfMonitor remembers what it
observes: it turns the state changes it already detects (systemd lifecycle, beacon
freshness, the stuck cross-check) into structured events, keeps 24 h of raw events,
folds them into unavailability *episodes* (which own the downtime, so a crash plus a
heartbeat loss is one incident), and consolidates permanent daily/quarterly/annual
aggregates plus a life table. It owns this memory; morfAnalytics reads it. Storage
lives under the service state directory, with atomic writes.

Plus the framework routes: `GET /status` (morfBeacon-compatible), `/healthz`,
`/modules`.

The API is deliberately independent of any interface: it serves a TFT screen, a
browser, a Qt application and an ESP32 equally well.

### Per-service usage

Knowing the Pi's overall load does not tell you *which* service produces it.
Every active systemd service therefore carries a `resources` block in
`/api/services`, measured over its **full cgroup** (not just its main process):

```json
{
  "unit": "morfphoto",
  "state": "active",
  "resources": {
    "cpu_percent": 3.2,
    "cpu_time_usec": 763000000,
    "memory_bytes": 88709530,
    "memory_source": "cgroup",
    "tasks": 4
  }
}
```

`cpu_percent` is the instantaneous rate (it can exceed 100% across several
cores); `cpu_time_usec` is the cumulative CPU time since start, a stable counter
for morfAnalytics to historise. A **stopped** service exposes no `resources`
block: "inactive, not applicable" is not "active, at zero". morfMonitor observes
and exposes the present moment; evolution over time belongs to morfAnalytics.

`memory_source` tells where `memory_bytes` comes from: `cgroup` when systemd
provides the measure (`memory.current`, the most accurate), or `pss_sum` as a
fallback. That fallback exists because Raspberry Pi OS boots with the `memory`
cgroup controller disabled by default (`cgroup_disable=memory`): systemd then
cannot report memory, so morfMonitor sums the PSS of the service's processes. To
get the more accurate `cgroup` measure, enable the controller: remove
`cgroup_disable=memory` (and add `cgroup_enable=memory`) in
`/boot/firmware/cmdline.txt`, then reboot.

## Web interface

morfMonitor serves a web interface at `/`, on the **same port as the API**.

It is not a second service, and not a second collection: it is a **second view
of the same data**. The page is served as inert assets - no server-side
templating, no injected values - and fetches `/api/all` and `/status` exactly
like any other client. morfDashboard and the browser read the same routes.

| Page | Question it answers |
|---|---|
| État général | Machine identity, uptime, service health, anomaly summary |
| Ressources | CPU, memory, load, swap, storage, processes |
| Réseau | Interfaces, IPv4/IPv6, MAC, link state |
| Services morfSystem | systemd units (including morfUpdate, no self-update button), "Outils du parc" card (Packages, Tools: git clones, with the button), probes, versions, **Update** button (delegates to morfUpdate on 127.0.0.1; GitHub repo name, not the display label). See the morfSystem TESTER-MISE-A-JOUR-LOCALE notice. |
| Écosystème | Services discovered over morfBeacon, with version, last heartbeat and a link to any web interface they declare; read-only "Bibliothèques embarquées" card (Beacon, Deploy: version compiled into this morfMonitor, aligned when the projects embedding them are updated) |
| Diagnostic | Detected anomalies, last reboot cause, shared configuration state |

The two interfaces answer different questions, which is why both exist:

> The OLED screen answers **"is everything alright?"**. The web interface
> answers **"why?"**, and gives access to everything needed to diagnose it.

Set `"web_enabled": false` to serve the JSON routes only.

**Exposure.** The interface inherits `bind_address`, which defaults to
`0.0.0.0` - every network interface on the machine. On a multi-homed or exposed
host, set the LAN address instead. There is no authentication: the trust model
is the local network, consistent with the ecosystem's LAN-only design.

The diagnostic page deliberately exposes **no journald viewer**. Surfacing the
machine's system logs would broaden the exposure profile well beyond metrics - log
lines can quote paths, configuration values and, in error messages, credentials
handled by other services. The one exception is the **ESP32 devices** (MeteoHub,
the probe): their UDP logs (port 5005) are already broadcast on the LAN, so
morfMonitor keeps the last ~400 lines per device in RAM and the Diagnostic page
shows them next to each device's health block (free heap, largest block, uptime).
Nothing is written to disk.

## The system does not do what I expect

Nearly every surprise comes from the **same misunderstanding**: the service never
reads the repository files. It reads the **deployed** ones.

```
    config/morfmonitor.json   ──deploy──>   /etc/morfsystem/morfmonitor/morfmonitor.json   ← read (own config)
    /etc/morfsystem/morfsystem.json   ← read (shared parc config, owned by `config.py shared`)
```

morfMonitor deploys **only its own** `morfmonitor.json`. The shared
`morfsystem.json` is not morfMonitor's to place: it has a single owner, morfTools
`config.py shared`. `morf install` provisions it automatically before registering
morfMonitor (which declares it a prerequisite via `requires_shared_config`).

Editing a repository file changes **nothing** until `./service.py config push --force`
has run.
That is the most common cause of "but I already fixed that".

| What I see | Why | What to do |
|---|---|---|
| I edited a file in `config/` and nothing changed | The service reads `/etc` | `./service.py config push --force` |
| Every `/api/` route answers **503** | No module of type `monitor` is declared | `./scripts/linux/config-tool.sh check` |
| The services / probes / apps lists are **empty** | the shared `morfsystem.json` is not installed | `./config.py shared install` (from the morfTools clone) |
| I added an entry to `systemd_services` or `beacon_apps` and it does not show | `update` adds **keys**, never **list entries** | `./config.py shared apply` from morfTools (it overwrites) |
| I edited the `.example.json` but the other one is deployed | The **real** file wins | Edit `config/morfsystem.json` |
| An application is permanently **flagged** | `enabled: true` on an app that runs occasionally | Set it to `false` |
| An application shows **"désactivé"** | `enabled: false` | Set it to `true` if its absence should alert |
| A device never appears under **Écosystème** | It emits no heartbeat, or UDP broadcast is filtered | `python3 tools/check-protocol.py` from morfBeacon |
| A **stopped** service raised no alert | It was not **declared**: nobody promised it would run | Add it to `beacon_apps` with `enabled: true` |

### The two rules to remember

**Declaring means expecting.** An application in `beacon_apps` with
`enabled: true` is *expected*: its absence becomes an anomaly, in red, on the
screen and in the diagnosis. An undeclared application that stops triggers
nothing - nobody said it should be running. Reserve `true` for what runs
continuously.

**The real file wins over the example.** `install`, `update` and `deploy` use
`config/morfsystem.json` when it exists, `config/morfsystem.example.json`
otherwise. The examples hold a complete, working configuration: if it suits you,
do not create a real file. If you do create one, **it** is what gets deployed and
the example stops being consulted.

## Shared configuration

morfMonitor and morfDashboard **read** the same file,
`/etc/morfsystem/morfsystem.json`. Adding a supervised component requires
editing that file only - no code change in either program. JSON was chosen
precisely so that neither C++ nor Python is privileged.

It replaces the `SERVICE_LABELS`, `NETWORK_SERVICES` and `BEACON_APPS`
structures previously hard-coded in the Dashboard.

**Ownership.** This file has a single owner: morfTools `config.py shared`
(`install`, `merge`, `apply`), whose source is `config/morfsystem.example.json`
in this clone. morfMonitor and morfDashboard are **consumers** - they never
deploy it. morfMonitor declares it a prerequisite (`requires_shared_config` in
`service.json`): morfdeploy refuses to register the service until the file
exists, and `morf install` runs `config.py shared merge` first, so a blank
install works first-try. morfMonitor still runs without it (empty supervision
lists rather than a failure), so this is an install-time contract, not a runtime
dependency.

## Deploying the configurations

There are **two files**, and they have **two different owners**:

| Repository file | Destination | Owner (who places it) | Read by |
|---|---|---|---|
| `config/morfmonitor.json` | `/etc/morfsystem/morfmonitor/` | morfMonitor's own install (`service.py` / `morf install`) | morfMonitor |
| `config/morfsystem.example.json` | `/etc/morfsystem/morfsystem.json` | morfTools `config.py shared` **only** | morfMonitor **and** morfDashboard |

morfMonitor's own config is placed when the service installs. The **shared** parc
file is installed separately by its single owner:

```bash
# from the morfTools clone
./config.py shared install     # first install (overwrite from the clone)
./config.py shared merge       # non-destructive upgrade: add new keys, keep local values
```

`morf install` runs the `merge` step automatically before registering morfMonitor,
so on a fresh machine you do not run it by hand. The source is your real file
(`config/morfsystem.json`) when it exists in the clone, and the example otherwise.

### The other tools, and when they help

`config push --force` **overwrites** (after a dated backup), which is not always
what you want:

| Need | Tool |
|---|---|
| Push my own config as it is | `./service.py config push --force` ← the common case |
| Push the shared `morfsystem.json` as it is | `./config.py shared apply` (morfTools) |
| Add new keys **without** touching my settings | `service.py update` |
| Find out why the service collects nothing | `config-tool.sh check` |
| Compare deployed against repository | `config-tool.sh diff` |

`check` asks the binary itself which module types are valid (`--list-types`), so
the diagnosis stays correct as the factory evolves, and `service.py update` runs
it after every update.

**`install`, `update` and `config push` follow the same source rule**: your real
file when it exists, the example otherwise.

`install` never replaces an existing file: it only puts down what is missing.

**One limit worth knowing**: `update` adds new **keys**, never new **list
entries**. A service added to `systemd_services`, or an application added to
`beacon_apps`, will not arrive through `update` - that would switch on
monitoring you never asked for. Push the file instead (`config push --force` for
the service config, `config.py shared apply` for the shared one): both overwrite.

From morfTools, `./config.py deploy morfMonitor` runs the very same
`service.py config push --force` - useful to drive several projects from one
place, pointless if you are already inside morfMonitor.

### Linux and Windows parity

Service installation no longer needs a counterpart: `./service.py` is one
implementation for Linux, Windows and the Raspberry Pi, and only the service
manager it drives differs, and configuration pushes go through it too. The only
remaining `scripts/linux/` and `scripts/windows/` pair is `config-tool`. The legacy
`deploy-config` has been retired: `service.py config push --force` replaces it on
every platform.

The **JSON logic stays in Python** (`merge-config.py`, `check-config.py`), called
unchanged by both sides. Python is the only one of the three languages in this
ecosystem that runs identically on Windows, Linux and the Raspberry Pi;
reimplementing a recursive JSON merge in both Bash and PowerShell would create
two implementations free to disagree - about the file that decides whether the
service works at all.

## Reboot cause

Not all reboots are alike: a power cut does not call for the same reaction as an
update. morfMonitor cross-references several clues to tell them apart. The
determination is **fallible by nature** - no single reliable source exists - so
every answer carries a `confidence` level and the `evidence` used. When nothing
settles it, the answer is `unknown` rather than a default "normal boot", which
would hide a power cut.

## Build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/service/morfmonitor --config config/morfmonitor.example.json
curl http://127.0.0.1:8790/api/all
```

## Documentation

| Document | What it covers |
| --- | --- |
| [docs/en/README.md](docs/en/README.md) | English documentation index. |
| [docs/fr/README.md](docs/fr/README.md) | Index de la documentation (français). |
| [docs/fr/ARCHITECTURE.md](docs/fr/ARCHITECTURE.md) *(FR)* | Classes, module `monitor`, HTTP routes and threading. |
| [README.fr.md](README.fr.md) *(FR)* | Reboot-cause detection, Dashboard fallback mode, design rationale. |

The in-depth documentation is currently **French only**; translations are
welcome (see [CONTRIBUTING.md](CONTRIBUTING.md)).

## Continuous integration

GitHub Actions workflows live in `.github/workflows/` (generated by the morfTools script
`gen-ci-workflows.py`):

- **`ci.yml`**: on every push to a branch (so on the merge into `main`), on a `v*` tag whose
  commit has no successful run yet, and on pull requests from forks, builds and runs the tests on
  Ubuntu 24.04 (Qt 6.4), Linux arm64 and Windows (MSYS2 UCRT64). Documentation-only changes skip it and an outdated run is cancelled by a
  newer commit.
- **`packages.yml`**: on the same triggers or a manual run (*Actions > Packages > Run
  workflow*), builds the `.deb` amd64, the `.deb` arm64 and the Windows packages. Packages are workflow artifacts kept 14 days; releases are
  published by the morfSystem tooling, which downloads the packages of the run of the released
  commit and never builds them locally.

## License

GPL-3.0-only - © 2026 morfredus (Frédéric Biron).
