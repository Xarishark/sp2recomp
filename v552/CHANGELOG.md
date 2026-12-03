# Changes

## 1.0.2 — 2026-12-03

- Run the existing shader precompiler first on RecompLauncher Play, then start
  gameplay after it exits. Cancellation/failure does not start the game.
- Persist completed preparation against assets/compiler and cache entries;
  partial preparation retains asynchronous first-use fallback and retries.
- Include a separate `Prepare Shaders.cmd` shortcut. The game binary is unchanged.

## 1.0.1 Hotfix — 2026-12-03

- Read common tickets bundled in base, update and DLC archives during import.
  Use explicit `title.keys` entries as overrides and retain them as the fallback
  for personalized tickets or archives without a usable ticket. Keep key values
  out of extraction logs and leave shared key files unchanged.
- Verify import with a USA base XCI, the v5.5.2 update and both DLC archives;
  document the RecompLauncher beta.70 key-file requirement and imported-entry
  release-version issue. The native game executable is unchanged.

## 1.0 — 2026-12-03

- Package the USA game v5.5.2 port for Windows x64 with a separate RecompLauncher
  executable and portable setup/data paths.
- Support published RecompLauncher beta.70 inputs, keyless NUP/folder setup and
  encrypted base/update/DLC extraction with user-supplied keys.
- Expose 20 keyboard/mouse actions and load saved bindings on every portable
  launch. Preserve existing standalone launchers and preferences.
- Keep dynamic resolution and ultrawide off by default and retain memory guards.
- Move dated status/research out of the README into docs, retain the tested PC,
  and publish the current v5.5.2 runtime/recompiler/tool sources separately from
  the older game 1.0.0 work.

See [status](https://github.com/bangmcpe3321/sp2recomp/blob/main/docs/STATUS.md) for unresolved gameplay issues and validation limits.
