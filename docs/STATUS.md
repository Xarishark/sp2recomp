# Status — sp2recomp v1.0.3

Updated 2026-12-04. **v1.0.3 is the PC release number; the supported game is USA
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
- Play runs shader preparation first when needed. 70 subprocess checks verify
  ordering, cache reuse/invalidation, manual mode, cancellation and partial/fatal
  results. A real two-archive sample built and validated 282 shaders; its second
  compile-only run reused the completed cache. Full-game coverage is not claimed.
- 28 synthetic ticket/import checks pass. A real USA base XCI, v5.5.2 update
  NSP and both DLC NSPs imported using bundled common tickets. Both modules
  passed verification and setup reached Ready to play without launching the game.
- Dynamic resolution and ultrawide default off. The RecompLauncher path retains
  a 10 GiB private-memory guard and a 2 GiB free-system-memory floor.
- Startup preparation translates up to 16 stages per compiler process, with a
  16 MiB input bound. Each result still gets individual SPIR-V validation and
  atomic publication; failed stages retry individually. Runtime first-use
  translation keeps its existing path.
- A 192-stage mixed cold-cache benchmark with six workers produced identical
  SPIR-V/resources: 13.65 s average before, 4.17 s after (3.27x). Sampled peak
  process-tree private memory rose from about 139 to 236 MiB. These are compiler
  measurements, not gameplay FPS or full-game preparation guarantees.
- The four affected native objects were rebuilt and linked with 737 unchanged
  objects. Scheduler scenarios, real compiler failure/cancellation checks and
  the compiler-only native path are checked without starting gameplay.

See the [v1.0.3 validation record](releases/v1.0.3-validation.json) for final package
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
entry was repaired separately. See [release notes](releases/v1.0.3.md).

Temporary startup captures are closed before translation without forcing a
physical-disk flush for each input. They can be regenerated from game assets;
validation and atomic cache publication still apply. Runtime first-use captures
keep their existing flush behavior.

## Launch feedback

The portable launch window stays visible during asset checks, compilation,
post-compilation cache verification and game startup. Cache checks show counts
and elapsed time. It closes after a game window is visible (or startup ends).
Compiler-only preparation still exits without starting gameplay. Cancellation
was verified with native compiler-only tests and synthetic startup windows.
Cache verification reduces repeated ancestor/stat queries but retains per-file
SPIR-V header, size, timestamp and metadata checks. Cold HDD startup and live
gameplay performance of this UI update have not been measured.

## Normal Play and manual Verify / Repair

Normal portable Play checks a small completion record and the saved index's
file stamp, rather than opening every shader file. An existing completed index
is adopted once after a bounded structure check. The renderer retains its
validation when shaders are loaded. Shader compatibility is separate from the
native executable, so mouse/input updates keep completed preparation. Known
setup/content, shader/compiler or index changes trigger preparation again;
shader/compiler changes preserve the old cache under `cache/shader-history`
before preparing compatible outputs. Canceled or partial
preparation is not marked complete. Direct edits to individual game assets are
not detected by this quick path: run manual verification after those edits.

For a full check, close the game and run **Verify Repair.cmd** in the installed
folder. RecompLauncher also offers **Open Verify / Repair** under Game Settings;
this opens the maintenance folder containing the same shortcut. The supported
launcher action API opens folders rather than executing arbitrary commands.

Manual verification runs the shipped SPIR-V validator over cached shaders,
preserves invalid entries under `recompdata/cache/shader-repair`, and rebuilds
missing or damaged stages discoverable in game/DLC assets. It never starts the
game. Cancel stops owned compiler work. Saves and game inputs are not changed.
`Prepare Shaders.cmd` remains available for an explicit asset/precompile pass.

The helper CLI is `--verify-shaders --data=<portable-data-folder>`. Normal Play
does not perform the full integrity scan. See the
[manual verification record](https://github.com/bangmcpe3321/sp2recomp/blob/main/docs/releases/v1.0.3-manual-verify.json)
for test scope. Cold HDD launch time and gameplay FPS have not been measured.
