# RecompLauncher integration — PC v1.0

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
v5.5.2 update plus the player's keys. Two optional NSP inputs cover Octo Expansion
and bonus Octo gear. The setup program checks the resulting module build/hash.

Beta.70 predates per-game key-file declarations and arbitrary input dependencies.
Its compatibility manifest therefore uses `switch.prod-keys` / `switch.title-keys`
without `formats` on those key rows, and makes the update row optional in the UI.
Select that update for encrypted base input; leave it empty for NUP/folder input.
The newer SDK reads these legacy key rows as per-game files. Beta.70 itself keeps
shared key copies. No keys are supplied, fetched or imported by this project.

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

## Validation and limits

Fifty-nine portable input checks cover migration, changed/cleared bindings,
separate data roots, invalid configuration and a real environment-capture child.
Synthetic NUP setup, retained rebuild and invalid-input recovery are checked on
the packaged executable. Both the beta.70 and current official schemas are used.
The installed app accepted the setup manifest and displayed the binding editor;
interactive rebinding was not counted as a completed UI test.

Full encrypted import, live gameplay, non-Windows platforms and online behavior
were not rerun during release preparation. Existing gameplay limitations remain:
see [current status](https://github.com/bangmcpe3321/sp2recomp/blob/main/docs/STATUS.md)
and [release validation](https://github.com/bangmcpe3321/sp2recomp/blob/main/docs/releases/v1.0-validation.json).
