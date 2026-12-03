# USA game v5.5.2 source

This is the current Windows runtime/recompiler and release-tool snapshot. PC
release **v1.0.2** uses USA game **v5.5.2**. Generated game code and player inputs
are excluded. Earlier game 1.0.0 sources/tools elsewhere in the repository are
separate and are not selected by this package.

## Build the separate launcher

On Windows x64 with .NET Framework 4.8:

```powershell
.\v552\tools\windows\build-recomplauncher.ps1
```

It writes `v552/build/windows-recomplauncher/sp2recomp-RecompLauncher.exe`.
This does not build or replace the legacy standalone launcher.

## Build the game runtime

Use Linux/WSL with Python 3, LLVM-MinGW at `~/llvm-mingw`, and Vulkan-Headers at
`~/vkheaders`. The commands below generate code only from your own merged USA
v5.5.2 ExeFS. Keep its `main` and `sdk` files outside version control.

```sh
cd v552
python3 -m venv .venv
. .venv/bin/activate
python -m pip install -r requirements.txt
export SP2_V552_EXEFS=/path/to/your/merged/exefs
export SP2_V552_DATA=/path/to/your/private
python generate.py
python build.py --jobs 2
```

Generation verifies the supported main build ID and segment hashes. The result
is `sp2-v552.exe`; generated C++ goes to `gen`, objects to `obj-win`, and logs to
`logs`. The release preparation reuses the already verified binary; it does not
claim a fresh full runtime build on the publishing machine.

## Package a portable release

`tools/windows/package-release.ps1` takes a release version plus explicit paths
to the game executable, SDL3, native zstd/hactool, module manifest, shader
translator and third-party notices. These dependencies are not downloaded by
the packager. For the argument list, run `Get-Help` on that script.

It builds the separate launcher, stages only redistributable programs/notices,
and writes `sp2recomp-v1.0.2-Windows-x64.zip` plus a SHA-256 file. It refuses an
existing output directory and excludes game inputs and player data.

## Input regression checks

```powershell
.\v552\tools\tests\windows\test-portable-controls.ps1 -Launcher .\v552\build\windows-recomplauncher\sp2recomp-RecompLauncher.exe
```

The checks use a synthetic environment-capture child; they do not launch the
game. See [player instructions](docs/PORTABLE-WINDOWS.md),
[integration details](docs/RECOMPLAUNCHER.md) and
[current status](../docs/STATUS.md). Upstream runtime/recompiler attribution is
preserved in [LICENSE-Wonder-MIT](LICENSE-Wonder-MIT).
