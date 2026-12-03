# RecompLauncher integration — PC v1.0.3

This package targets **Windows x64 and USA game v5.5.2**. Its manifest follows
the upstream [integration guide](https://github.com/elripalda/RecompLauncher/blob/main/docs/ADD-SUPPORT.md)
and preserves compatibility with published RecompLauncher **0.90.0-beta.70**.

## Entry points and files

Both `start.program` and `prepare.program` select the separate
`sp2recomp-RecompLauncher.exe`. `--prepare` verifies/imports the player's copy;
`--play` builds the game process environment and runs `sp2-v552.exe` directly.
The original standalone launcher is neither invoked nor installed over.

The ZIP contains the game program, separate launcher, SDL3/zstd, native hactool,
shader-translation dependencies, module metadata, instructions and notices.
Player inputs, saves, keys and generated caches are excluded. The package does
not download or install its Windows/.NET prerequisites.

## Inputs and published-app compatibility

A v5.5.2 NUP or merged ExeFS/RomFS folder is keyless. Base XCI/NSP input takes the
v5.5.2 update plus the player's `prod.keys`. The importer reads matching common
tickets bundled in NSP/XCI archives, including update and DLC tickets. Their
encrypted title keys go directly to native hactool for decryption with the
player's keys; they are not printed or added to the shared `title.keys` file.
An explicit matching `title.keys` entry takes precedence and is required for
personalized tickets or content without a usable bundled ticket. Two optional
NSP inputs cover Octo Expansion and bonus Octo gear. Setup checks the resulting
module build/hash.

Beta.70 predates per-game key-file declarations and arbitrary input dependencies.
Its compatibility manifest therefore uses `switch.prod-keys` / `switch.title-keys`
without `formats` on those key rows, and makes the update row optional in the UI.
Select that update for encrypted base input; leave it empty for NUP/folder input.
The newer SDK reads these legacy key rows as per-game files. Beta.70 itself keeps
shared key copies. Its schema requires a `title.keys` selection for encrypted
input even when no matching entry is needed because the archive has a common
ticket. Keep that file selected on beta.70. No keys are supplied or downloaded
by this project; bundled tickets are read only from the player's selected files.

## Settings and input bindings

The game page exposes window mode, dynamic resolution, ultrawide, FPS/RAM overlay,
Switch Pro input, mouse aiming and twenty keyboard/mouse actions. Native binding
chips write human-readable names to `{data}/controls.json`. The portable launch
path translates them to the game's `NX_BIND_*` virtual-key values on every start.
Up to four keys/buttons per action are supported; clearing all chips unbinds it.
F1/F3/F11 are reserved, and the runtime does not support mouse-wheel bindings.

Setup initializes this file from this edition's `launcher/settings.xml`, if
present. Existing standalone AppData preferences remain separate. Invalid input
configuration reports an error and is not silently rewritten.

## Portable data and launch limits

`RECOMPLAUNCHER_DATA` / `--data` select one `recompdata` root. It contains saves,
retained extraction, cache, logs, launcher preferences and control mappings.
An already-built setup exits with `progress 1 Already built`; retained input can
rebuild missing module images without the original archive. Invalid new input
preserves the last valid setup receipt. Setup/game access uses a per-data lock.

Dynamic resolution and ultrawide default off. The launch path retains a 10 GiB
private-memory guard and 2 GiB minimum free-system-memory floor. It does not add
a timed shutdown or automatic game input.

## Shader preparation before Play

The portable `--play` path runs `sp2-v552.exe --compile-shaders-only` before
starting gameplay when preparation is missing or stale. Both phases use the same
portable asset root, compiler tools and `recompdata/cache/spirv` cache. The helper
waits for the precompiler to exit. Cancel/fatal errors prevent gameplay; partial
results retain asynchronous first-use fallback and retry on the next launch.
Successful preparation records validated cache entries against shader assets,
compiler files and runtime/module identity. Current preparation is reused.

`Prepare Shaders.cmd` calls the helper's `--compile-shaders-only` mode with the
same portable settings, without starting gameplay. Preparation has its own
`recompdata/logs/shader-preparation.log`; gameplay retains `game.log`.

## Validation and limits

Fifty-nine portable input checks cover migration, changed/cleared bindings,
separate data roots, invalid configuration and a real environment-capture child.
Twenty-eight ticket/import checks cover ticket layouts and malformed input,
base/update/DLC extraction, exact rights matching, explicit-key fallback,
personalized tickets, conflicting tickets and log redaction. Run them with
`tools/tests/windows/test-ticket-import.ps1 -Launcher <built-helper.exe>`.
Thirty-four subprocess checks exercise the actual portable CLI with a synthetic
native child, proving precompile-before-game ordering, cache reuse/invalidation,
manual preparation, cancellation/fatal errors and partial-result retry.
Synthetic NUP setup, retained rebuild and invalid-input recovery are checked on
the packaged executable. Both the beta.70 and current official schemas are used.
The installed app accepted the setup manifest and displayed the binding editor;
interactive rebinding was not counted as a completed UI test.

Full encrypted import was not rerun during v1.0 release preparation. The
subsequent ticket fix was checked with a USA base XCI, v5.5.2 update NSP, Octo
Expansion and bonus gear NSPs: all three imports used bundled common tickets,
both module images passed verification and setup reached `Ready to play`.
Live gameplay, non-Windows platforms and online behavior were not rerun.
Existing gameplay limitations remain:
see [current status](https://github.com/bangmcpe3321/sp2recomp/blob/main/docs/STATUS.md)
and [release validation](https://github.com/bangmcpe3321/sp2recomp/blob/main/docs/releases/v1.0.3-validation.json).

Portable Play uses one progress window through cache indexing and game-window
startup. The native compiler-only child streams `SP2_SHADER_PROGRESS` lines
when `NX_SHADER_PREPARATION_PROGRESS=1`; a fresh per-launch cancellation file
lets the helper stop its owned precompiler. These flags are removed before
gameplay. Direct native preparation keeps its original dialog. Automation may
set `SP2_LAUNCH_PROGRESS=0` to keep status logging without opening the helper UI.
Status is written to `recompdata/logs/launch-progress.log`.

## Normal Play and manual Verify / Repair

Normal portable Play checks a small completion record and the saved index's
file stamp, rather than opening every shader file. An existing completed index
is adopted once after a bounded structure check. The renderer retains its
validation when shaders are loaded. Shader compatibility has its own identity,
generated from shader-related source files when building the launcher. Replacing
the game executable for mouse/input changes does not invalidate shaders.
Known setup/content, shader/compiler or index changes trigger preparation again;
shader/compiler changes preserve the old cache under `cache/shader-history`
before preparing and validating compatible outputs. Canceled or partial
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
