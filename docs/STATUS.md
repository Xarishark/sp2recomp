# Status — sp2recomp v1.0.2

Updated 2026-12-03. **v1.0.2 is the PC release number; the supported game is USA
v5.5.2.** Earlier USA game 1.0.0 investigations are archived separately.

## Verified for this release

- Windows x64 release layout and declared RecompLauncher entry points.
- RecompLauncher 0.90.0-beta.70 accepts the manifest and opens Game → Add-ons.
  Legacy Switch-key declarations preserve compatibility with that published app.
- Twenty keyboard/mouse actions are exposed in Game Settings. Saved input names
  are read from `recompdata/controls.json` and translated to runtime bindings.
  Fifty-nine offline input checks include changed/cleared bindings, portable XML
  migration, separate data roots, malformed input, and an actual fixture child's
  environment. Interactive rebinding was not counted as a completed UI test.
- Synthetic NUP setup, keyless import, repeated setup, retained-data rebuild and
  invalid-input recovery passed without starting the game.
- Play runs shader preparation first when needed. 34 subprocess checks verify
  ordering, cache reuse/invalidation, manual mode, cancellation and partial/fatal
  results. A real two-archive sample built and validated 282 shaders; its second
  compile-only run reused the completed cache. Full-game coverage is not claimed.
- 28 synthetic ticket/import checks pass. A real USA base XCI, v5.5.2 update
  NSP and both DLC NSPs imported using bundled common tickets. Both modules
  passed verification and setup reached Ready to play without launching the game.
- Dynamic resolution and ultrawide default off. The RecompLauncher path retains
  a 10 GiB private-memory guard and a 2 GiB free-system-memory floor.
- The reused game executable matches the isolated v5.5.2 build by SHA-256:
  `385efc127c6e651af36ce8c4c2e558f5898bd779b7a2a5c0856cefb628923bb5`.
  Release preparation does not change that game binary or launch it.

See the [v1.0.2 validation record](releases/v1.0.2-validation.json) for final package
hashes and the [integration report](../v552/docs/RECOMPLAUNCHER.md) for scope.

## Gameplay and remaining limitations

- The user has played story and Octo stages. An earlier Octo-stage screenshot
  reported 7.74 GiB private memory after retention improvements. This is evidence
  from one run, not a universal memory ceiling or proof every stage is stable.
- A steady 60 FPS is not established. Stage views and the Agent 8 outro can still
  run below the target, and stutters remain under investigation.
- The mesh-pool crash is a separate unresolved issue. More host RAM does not
  establish a fix for that fault.
- Opaque terrain in the reveal-the-path Octo stage remains a rendering issue.
- Linux, Proton, Steam Deck, macOS and online/multiplayer behavior are unverified.

## Setup notes

A NUP or merged folder must already include USA v5.5.2. For encrypted base XCI/NSP,
select the v5.5.2 update under Add-ons. Beta.70 cannot conditionally show an update
row, so it appears optional there; the setup program still checks the game build.
Keys are requested only for encrypted inputs. Beta.70 manages those legacy keys
as shared files; newer upstream code reads the same declarations per game.

User files live under `recompdata`: game extraction, saves, caches, logs and
controls. They are excluded from the release ZIP. Existing standalone saves and
AppData preferences are not automatically copied into this edition.

## History

- [Archived English README, status and technical research](README-history.md)
- [Archived Vietnamese README](README-history_vi.md)
- [Older reverse-engineering status](../doc/STATUS.md)

Beta.70 still requires selecting `title.keys` for encrypted archives. A bundled
common ticket can supply a matching entry missing from that file; personalized
tickets still need an exported matching entry. Older manually imported entries
with blank release tags can fail to retain setup completion; the affected local
entry was repaired separately. See [hotfix notes](releases/v1.0.2.md).
