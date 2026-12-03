# sp2recomp

**English** · [Tiếng Việt](README_vi.md)

<a href="https://recomplauncher.com/game/sp2recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

A native **Splatoon 2** recompilation for Windows x64, using an NVN-on-Vulkan
renderer. The v1.0.3 PC release targets your own **USA game v5.5.2** copy, with
optional Octo Expansion support.

## Status

See [status and known issues](docs/STATUS.md) for verified behavior, performance
limits and test coverage. This remains an experimental port; a steady 60 FPS
and crash-free play in every stage are not established.

## Play

1. Download the [v1.0.3 Windows x64 release](https://github.com/bangmcpe3321/sp2recomp/releases/tag/v1.0.3) and unzip it.
2. In RecompLauncher, use **Developer → Add a build**, select the folder containing
   `recomplauncher.json`, then **Set Up** your own USA v5.5.2 NUP or merged folder.
   Encrypted base XCI/NSP files need the v5.5.2 update and your console's keys;
   optional DLC is selected under **Add-ons**.
3. Set your bindings under **Game Settings → Controls**, then press **Play**.

Windows 10 x64, a Vulkan 1.3 driver, .NET Framework 4.8 and the x64 .NET 10 runtime
are required. Dynamic resolution and ultrawide default **off**. See the
[player guide](v552/docs/PORTABLE-WINDOWS.md) for controls, setup and memory limits.

## Layout

| Path | Contents |
| --- | --- |
| `v552/` | Current runtime/recompiler source and Windows release tools |
| `docs/` | Current status, release notes and archived development history |
| `doc/` | Reverse-engineering and platform reference documents |
| `port/` | Earlier engine reconstruction and tests |
| `tools/` | Earlier analysis tools, runtime patches and standalone launcher |

Game inputs, keys, saves, generated game C++, caches and build output are kept
outside version control.

## Build

See [building and packaging v5.5.2](v552/README.md). The release uses the separate
`sp2recomp-RecompLauncher.exe`; existing standalone launcher installations retain
their own executable and preferences.

## Tested PC

This is the development PC, not a verified minimum specification.

| Component | Specification |
| --- | --- |
| CPU | AMD Ryzen 5 5600H, 6 cores / 12 threads |
| GPU | NVIDIA GeForce RTX 3060 Laptop GPU, 6 GB VRAM |
| Integrated GPU | AMD Radeon Graphics |
| RAM | 16 GiB installed, about 15.4 GiB usable |
| OS | Windows 10 IoT Enterprise LTSC, build 19044, x64 |
| NVIDIA driver | 617.42 |

## License and credits

Use your own game dump. Game assets, keys and saves are not supplied. Splatoon 2
and Nintendo Switch belong to Nintendo; this project is unaffiliated with Nintendo.
Original tooling and notes use the [MIT license](LICENSE); the imported runtime
and recompiler retain their [upstream MIT notice](v552/LICENSE-Wonder-MIT).
Supplied launcher artwork is separate from the source-code license.
See the [research and contributor credits](docs/README-history.md#contributors).
