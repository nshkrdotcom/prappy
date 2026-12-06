# Prappy development

## Windows App Control and local player signing

- On this workstation, Smart App Control is Off. The separate App Control for
  Business (WDAC) policy `PersonalAppControl` enforces user-mode code integrity
  with Intelligent Security Graph reputation and an explicit allow rule for the
  local `CN=Personal Development Signing` certificate. Secure Boot, Defender and
  Memory Integrity are separate protections.
- Build and install under the development account without elevation.
  `%USERPROFILE%/.config/prappy/development-signing.json` supplies
  `certificate_thumbprint` for the non-exportable key in `Cert:\CurrentUser\My`.
  `apps/prappy-player/scripts/build.ps1` runs `sign-development.ps1` when that
  config exists, then records the signed package hashes. Keep the private key
  in the certificate store and preserve existing vendor signatures.
- The signing and install scripts accept a publicly valid Authenticode signature
  or the specific untrusted-root result for the configured development signer.
  WDAC trusts that signer directly. Keep the development certificate out of
  Trusted Root and use the normal installer for package and symbol verification.
- For a Release reinstall, build with `-Config Release -VariantSuffix Reinstall`,
  close the installed player normally, then run `scripts/install.ps1
  -Config Release -VariantSuffix Reinstall -NoBuild` from the player directory.
  For policy blocks, check `CiTool.exe -lp` and the
  `Microsoft-Windows-CodeIntegrity/Operational` log for the exact file and
  policy. The workstation runbooks are in `../docs/20261205/windows_app_control/`
  relative to this repository.

## NVIDIA overlay on player startup

- After a driver update, run `pwsh apps/prappy-player/scripts/set-nvidia-profile.ps1`
  from the repository root to check the machine-local `PrappyPlayer.exe`
  exclusion. NVAPI status `-160` means the setting is missing.
- If the exclusion is missing, rerun with `-Apply` from an elevated PowerShell
  session. The script backs up the driver profiles and restores
  `0x809D5F60=0x10000000` for the player alone. Recheck the value, relaunch the
  player and check for `nvspcap64.dll` or NvCamera modules while NVIDIA Overlay
  is running. The build and installer leave NVIDIA profiles alone.

## Player logs and crash reports

For a player crash, read [the diagnostics guide](apps/prappy-player/docs/diagnostics.md)
first. Do not start with a recursive search of the user profile.

- The normal installed player and its state/log are in
  `apps/prappy-player/build/Release/`. This directory can contain a **Debug**
  installation; check `player-build.json`, not the directory name.
- Start with `apps/prappy-player/build/Release/player-debug.log` and its `.1`
  rotated backup. Log timestamps are UTC; correlate by PID and local crash time.
- Current incidents are in `%LOCALAPPDATA%\Prappy\Reports\incidents`; exact
  packages/PDBs are archived under `Reports\symbols`, and lifecycle records
  under `Reports\sessions`. Reporting works in Debug and Release independently
  of `debug_log`. Normal exits do not create crash incidents.
- From the repository root, run
  `pwsh apps/prappy-player/scripts/inspect-crash.ps1` to analyze the latest
  incident with archived symbols. Expect an original throw/fault source line,
  not just an exit stack. Check `fatal.json`, `event.json`, `session.json` and
  `crash.dmp` when present. The incident ID joins these files.
- The app automatically starts the local-only collector on `127.0.0.1:19876`.
  It requires no cloud account. Do not point diagnostics at an external DSN.
- Preserve relevant evidence before changing packages. Failure retention is
  bounded to 50 incidents/1 GiB (always retaining the newest); normal restarts
  do not displace failures. Legacy ProcDump files remain under
  `%LOCALAPPDATA%\Prappy\CrashDumps`; the old startup-pruning monitor is retired.
- Use `scripts/build.ps1`, then `scripts/test-crash-reporting.ps1 -BuildVariant
  Debug` from the player directory. Test Release in a separate variant such as
  `scripts/build.ps1 -Config Release -VariantSuffix Reporting`, not directly in
  the installed `build/Release` directory. Reporting probes use disposable
  state under `build/reporting-validation` and a separate loopback port (19877).
- Install with `scripts/install.ps1` to verify signatures, package hashes and
  matching symbols while preserving user state. Do not copy only the player
  executable: its reporting helpers are required package files.
