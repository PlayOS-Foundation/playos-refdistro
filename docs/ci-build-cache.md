# CI Build Cache and Dev-Channel Split (Sprint 67)

This document describes the build-speed mechanisms in the PlayOS image workflows and how
to operate/rollback them.

## Cache layers

| Layer | Path | Key | Notes |
|---|---|---|---|
| Buildroot downloads | `buildroot/dl` | `buildroot` pin | Unchanged; shared by all targets |
| Host toolchain + stamps | `output/<target>/host` + `cache/host-stamps.tar` | `host-stamps-v1-<os>-<label>-<toolchain>-<defconfig-hash>` | The tar holds `output/<target>/build/host-*/.stamp_*` (excluding `host-efivar-*`); restore extracts stamps into `build/` so Buildroot skips host packages. `host-efivar` is deliberately rebuilt every run and its `makeguids` helper is patched (`br2-external/board/patches/efivar/0002-use-portable-host-march-for-makeguids.patch`) to avoid `-march=native`, so neither cached host binaries nor ccache objects carry runner-specific instructions |
| ccache | `~/.buildroot-ccache` (and `~/.config/ccache`) | `ccache-v1-<os>-<label>-<toolchain>-<defconfig-hash>-<run_id>` with prefix restore | Rolling key; saves a fresh cache each run. `BR2_CCACHE=y` in all defconfigs with basedir + `CCACHE_MAXSIZE=1G` |
| Target/staging pilot (rejected) | `output/ally/target` + `cache/target-stamps.tar` | `target-v1-...` | Gated by `PLAYOS_CACHE_TARGET=1`; **validation failed** (restoring target dir + stamps without package build dirs makes Buildroot fail in `busybox`). Keep disabled; do not enable without caching build dirs/configs |

Notes:
- Cache keys include the Buildroot/kernel `toolchain` hash and the target defconfig hash.
  Changing either creates new keys; old entries are left to GitHub's LRU eviction.
- ccache is a C/C++ object cache only; Buildroot still configures/installs packages.
  Verify hits with `ccache -s` in the **Report ccache stats** step and `du -sh
  ~/.buildroot-ccache`. `CCACHE_MAXSIZE=1G` is set at workflow level to keep the 10 GB repo
  cache budget bounded (three host caches + `dl` are already several GB).
- `PLAYOS_CACHE_TARGET=1` was a pilot for ally-dev only. **Validation (2026-12-19) failed**:
  a restore run failed at BusyBox (`No rule to make target 'oldconfig'`) because cached
  target stamps/target dir do not include the package build directories/configs Buildroot
  expects. The pilot is disabled (`PLAYOS_CACHE_TARGET` unset, `target-v1-*` cache deleted);
  do not re-enable without a different design that preserves build dirs.
- To force a clean ccache, bump the `ccache-v1` schema prefix in all workflows. To force a
  clean host/target cache, delete the matching cache entries with `gh cache delete <key>`
  or bump the `host-stamps-v1` / `target-v1` prefixes.

## Self-hosted builder (optional)

The build jobs use:

```yaml
runs-on: ${{ vars.PLAYOS_RUNNER || 'ubuntu-24.04' }}
```

Set the repository variable `PLAYOS_RUNNER` to the label of a trusted persistent runner
(example label `playos-builder`; runner labels should include `self-hosted`, `linux`,
`x64`, `playos-builder`). When the label contains `playos-builder`, jobs run a preflight
(`hostname`, `nproc`, `df -h`, required tools, output/cache directories). Clear the variable
to return all jobs to GitHub-hosted `ubuntu-24.04`.

Runbook/security:
- Use the runner only for trusted tag/branch builds (`dev-v*`, `v*`, protected `main`
  dispatches). Do not enable it for untrusted fork PRs.
- Keep secrets/release tokens off the machine unless required; the publishing jobs remain
  on GitHub-hosted runners.
- Persist `output/` and `buildroot/dl` on the machine for incremental builds, but clean
  stale temporary files and verify disk space in preflight.
- Workflows use `concurrency: group: playos-build-${{ vars.PLAYOS_RUNNER || github.run_id }}`
  so all jobs serialise on a shared builder while GitHub-hosted runs stay independent.
- Rollback: unset `PLAYOS_RUNNER`; no workflow edit is needed.

## Dev-channel split

- `dev-v*` tags run **only** `ally-dev` + `dev-channel`: the signed update bundle and
  manifest are uploaded to the fixed `dev-latest` prerelease without waiting for Intel or
  production images. `dev-channel` also uploads the standalone SDK bundle
  (`playos-sdk-<version>-linux-x86_64.tar.xz` + `.sha256`) to `dev-latest` so
  `playos sdk install <version>` resolves the dev-channel default URL (Sprint 128).
- `workflow_dispatch` runs the full matrix (`ally-dev`, `intel-dev`, `ally-prod`, aggregate
  dry-run job) and uploads images/checksums as workflow artifacts. It publishes nothing
  (no GitHub Release, no `dev-latest` update).
- Production `v*` releases remain in `release.yml`; they get the same ccache/host-stamp
  caches but unchanged signing/manifest behavior.

## Validation checklist

1. YAML parse / `actionlint` (if installed).
2. Dry-run dispatch: confirm `ccache -s` hits on second run, warm log has no
   `>>> host-gcc-*` / `>>> host-ccache ... Extracting` rebuilds, and artifacts are uploaded
   without a GitHub Release.
3. Warm vs cold wall times per target; record in Sprint 67 Result.
4. Target pilot (when enabled): compare squashfs contents/sha and QEMU boot.
5. Cache budget: `gh cache list --limit 50` / GitHub cache usage; delete stale keys if near
   10 GB.
