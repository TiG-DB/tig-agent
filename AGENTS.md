# AGENTS.md

`tig-agent` is the Linux collector for TiG (Timeline in Git). It records a machine's state, events and telemetry
in a local repository using `libtig`. The `tig-agentd` systemd service runs `tig-agent daemon`.

## Spec

The source of truth is `tig-docs`, checked out under `external/tig-lib/docs/`. Flag any disagreement between
the agent and the spec before changing either.

- Read `WHITEPAPER.md` first for the rationale, entities and repository layout.
- Use `EVENTS.md`, `TELEMETRY.md` and `vocabularies/DEVICE.md` for the records the agent writes (`tig-device/1`).
- See `COMMITS.md` for device signatures, TiG Notary requests and signature tags.
- See `ROADMAP.md` for the device prototypes. The hub API is documented separately in `tig-hub/docs/API.md`.

## Layout

- `src/main.c`, `src/config.c` and `src/daemon.c` handle commands, configuration and scheduling.
- `src/actions.c` coordinates collection, commits and sync. Use the lock in `src/repository.c` to serialise
  repository and status updates between the daemon and manual commands.
- `src/inventory.c` and `src/record.c` compare the machine with its recorded state and write events.
  `src/telemetry.c` samples readings. The Docker collectors live in `src/docker.c` and `src/docker_versions.c`.
- `src/device.c` signs commits. `src/notary.c` and `src/hub.c` share the HTTP client in `src/http.c`.
- `src/sync.c` pushes Git refs. `src/status.c` tracks the configured remote and the linked hub independently.
- `packaging/` contains the default configuration, systemd units, Debian scripts and updater.

Use the public `tig/tig.h` API. Keep shared format and replay logic in `tig-lib` and pin `external/tig-lib`
to a commit on its `main` branch when adopting library changes.

## Recording and sync

Keep collection and signed commits working offline. Keep private keys outside the repository. The device key
signs commits and authenticates hub and notary requests. The separate deploy key is for SSH remotes.

Push `main` fast-forward only and preserve existing `tig/sig/` tags. A rejection pauses only that destination
until an explicit `tig-agent push`. Let users resume or cancel a pending enrolment. Wait for the hub to confirm
the repository before pushing to it.

## Build and test

```sh
git submodule update --init --recursive
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Use the local stand-ins in `tests/` for Docker, TiG Notary and the hub. For manual tests, pass `--config PATH`
with a temporary `data_dir`. On Linux, run `cpack` from `build/` to produce the Debian package.

## Versioning

Set the agent's base version in `project(tig-agent VERSION ...)` in `CMakeLists.txt`. Bump it in the same PR
as the feature or fix. Check the result with `build/tig-agent version`.

- PATCH for backwards-compatible fixes.
- MINOR for new backwards-compatible features.
- MAJOR for incompatible changes to the CLI, configuration or stored data. While the major version is 0,
  a MINOR bump may include breaking changes. Call them out in the PR.

`.github/workflows/build.yml` appends the run number and short commit hash. Each successful push to `main`
publishes a Debian package with a signed checksum. The updater uses `tig-agent status` as a health check
and can roll back to the previous package. Keep status files readable across upgrades and rollbacks.
