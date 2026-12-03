# Changes

## 1.0.2 — 2026-12-03

- Restore the existing compiler-only shader preparation before RecompLauncher
  starts the game. Wait for it to exit; cancel/failure prevents game launch.
- Reuse completed preparation, invalidate it when shader assets/compiler or
  cached output changes, and retain first-use fallback for partial preparation.
- Include `Prepare Shaders.cmd` for preparation without starting gameplay.

## 1.0.1 Hotfix — 2026-12-03

- Fix encrypted archive import stopping with a missing title-key error when the
  selected archive already includes a matching common ticket. Covers game,
  update and DLC imports; explicit `title.keys` entries remain the fallback.
- Check ticket structure, exact rights matching, personalized-ticket errors and
  key redaction. Verify full USA base XCI + v5.5.2 update + both DLC import.
- Document beta.70 setup requirements and recovery for imported library entries
  with a blank release version. The native game binary and gameplay defaults
  are unchanged.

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

See [status](docs/STATUS.md) for unresolved gameplay issues and validation limits.
