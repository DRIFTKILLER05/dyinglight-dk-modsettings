# DK_ModSettings — Native Pause-Menu Mod Settings & .PAK Loader for Dying Light

Source code for **[DK_ModSettings - Native In-Game Mod Settings Menu and .PAK Loader](https://www.nexusmods.com/dyinglight/mods/1805)** by **DK05 (`DRIFT_KILLER05`)** for **Dying Light 1 / Enhanced Edition (x64, Steam 1.55, Chrome Engine 6)**.

`DK_ModSettings` adds a native Chrome Engine **MOD SETTINGS** screen directly below **OPTIONS** in Dying Light's Pause Menu, plus a built-in `.PAK` / `.MPAK` mod loader with DLC override support and cross-pak conflict detection — all with zero `Data3.pak` edits.

## Released Binaries (v1.0.3)

The Nexus Mods release (`DK_ModSettings-1.0.3.zip`, File ID `6234`) contains two native x64 binaries, both built directly from this repository using `build.cmd`:

| File | Purpose | Version | Size | SHA-256 (v1.0.3 Release) |
|---|---|---|---:|---|
| `version.dll` | Shared multi-ASI + early `fs::add_source` proxy loader | 1.0.3 | 162,816 B | `e736602b1e737bee75cc644e43d59af8a4b210bee9ceb3b52e4ef247b651b33f` |
| `DK_ModSettings.asi` | Native Pause-Menu Mod Settings framework & `.PAK` manager | 1.0.3 | 570,368 B | `743a7130e5c313bc182af94c8d436d81c5071a62218ef1b3c98084dca2c1a3ad` |
| `DK_ModSettings-1.0.3.zip` | Full Nexus Mods release archive | 1.0.3 | 353,419 B | `727ea85fc740dcd503d2217586a5258df599a81e07d7671fdb32577173acad26` |

## What the Code Does (Security & Audit Summary)

- **Zero network code:** Neither `version.dll` nor `DK_ModSettings.asi` imports WinSock, WinHTTP, WinINet, URLMon, or any networking API, and neither spawns external processes or touches the Windows Registry.
- **In-memory game hooks only:** No game executables, DLLs, or `.pak` archives on disk are ever modified.
- **`version.dll` (`src/proxy/version.cpp`, `src/proxy/version.def`):**
  - Standard Windows DLL proxy loaded by `DyingLightGame.exe` -> `SDL2.dll` -> `version.dll` (chosen instead of `dsound.dll` to avoid conflicting with DLMM or `dide_mod`).
  - Loads the real `System32\version.dll` via `GetSystemDirectoryW` and forwards all 17 exported functions (`GetFileVersionInfo*`, `Ver*`).
  - Patches a single IAT slot on `engine_x64_rwdi.dll` (`filesystem_x64_rwdi.dll!fs::add_source`) unless a third-party `.pak` loader (`DLMM` / `dide_mod`) owns it, so `DK_ModSettings.asi` can mount user `.pak` files from `<GameDir>\mods\` cleanly at startup.
  - Loads `DK_ModSettings.asi` first, then loads any other `*.asi` plugins present in the game directory or `plugins\`.
- **`DK_ModSettings.asi` (`src/*.cpp`, `src/*.h`, `include/dk_modsettings.h`):**
  - Locates `CInput` and `MenuInGameDI` vtables dynamically via MSVC x64 RTTI inside `engine_x64_rwdi.dll` and `gamedll_x64_rwdi.dll`, hooks `IGame::OnPaint` (IAT), `CInput::Update` (atomic vtable slot swap), and 12 `MenuInGameDI` UI vtable callbacks to inject the native `B_ModSettings` pause button and `G_ModSettings` XUI panel.
  - Reads optional drop-in `.ini` mod schemas from `<GameDir>\DK_ModSettings\*.ini` (`src/ini_mods.cpp`), validates/mounts `.pak`/`.mpak` ZIP archives from `<GameDir>\mods\` (`src/pak_loader.cpp`), and writes diagnostic logs only to `Documents\DyingLight\out\DK_ModSettings\DK_ModSettings.log`.
  - Exposes a local C ABI (`DKMS_GetAPI`, `include/dk_modsettings.h`) so other Dying Light `.asi` mods can register their settings menus.
  - `src/dev.cpp` is wrapped in `#ifdef DKMS_DEV` and is completely compiled out of release builds (`build.cmd` does not define `DKMS_DEV`).

## Build from Source

Requires **Visual Studio 2022** or **Build Tools for Visual Studio 2022** with the **Desktop development with C++** (MSVC x64) workload.

```bat
build.cmd
```

Output:
- `bin\version.dll`
- `bin\DK_ModSettings.asi`

Both binaries are compiled with `/O2 /MT /EHa /std:c++17 /W3 /INCREMENTAL:NO /OPT:REF /OPT:ICF /Brepro` (matching the Nexus release flags). `bin\version.dll` reproduces byte-for-byte with an identical SHA-256 to the shipped `v1.0.3` file; `bin\DK_ModSettings.asi` reproduces at the exact same size (`570,368 B`) and function set (only the MSVC `__DATE__`/`__TIME__` log stamp and checkout-path-dependent template COMDAT ordering differ). You can verify builds with:

```bat
python tools\compare_pe.py bin\version.dll <extracted>\version.dll
python tools\compare_pe.py bin\DK_ModSettings.asi <extracted>\DK_ModSettings.asi
```

## Features
- **Built-In `.PAK` / `.MPAK` Mod Loader (`mods\`):** Drop any `.pak` mod files directly into `Dying Light\mods\` (1-level subfolders like `mods\MyMod\Data3.pak` work too) with zero `Data3.pak` merging.
- **Native In-Game `PAK MODS` Manager:** Toggle `.pak` mods ON/OFF, adjust load-order priority (`#1`..`#N`), toggle **Override DLC Files (After DLC)**, inspect ZIP archive health & cross-pak file conflicts, and rescan `mods\` live inside the Pause Menu.
- **Full DLMM & `dide_mod` Coexistence:** Uses `version.dll` and automatically yields `.pak` mounting when DLMM or `dide_mod` (`dsound.dll`) is active in the game folder.
- **100% Native Dying Light UI:** Reuses Chrome Engine's own XUI controls, typography, amber `#dd8b1b` highlights, collapsible category dropdowns, per-mod tabs (scaling up to 256 mods via a scrollable `MODS (N)` directory), and mouse / keyboard / XInput controller controls across 720p–4K, 16:10, 4:3, and ultrawide resolutions.
- **Open to Every Mod Author:** Supports both no-code drop-in `DK_ModSettings\*.ini` files ([`DK_ModSettings/HOW_TO_ADD_YOUR_MOD.txt`](DK_ModSettings/HOW_TO_ADD_YOUR_MOD.txt)) and the single-header C/C++ SDK ([`include/dk_modsettings.h`](include/dk_modsettings.h)).

## Installation (Players)
1. Copy `version.dll`, `DK_ModSettings.asi`, `DK_ModSettings\`, and `mods\` into your Dying Light folder (next to `DyingLightGame.exe`).
2. Drop any `.pak` mod files into `mods\` (optional).
3. Launch Dying Light, pause (`Esc`), and open **MOD SETTINGS** below **OPTIONS**.

*(As with all native mods, use only in Single Player or modded co-op with **VAC SECURE GAME** set to **OFF**.)*

## Repository Layout
- `src/proxy/` — `version.dll` multi-ASI and early `fs::add_source` proxy loader (`version.cpp`, `version.def`)
- `src/` — `DK_ModSettings.asi` core framework, XUI menu builder, INI mod loader, and `.PAK` loader
- `include/dk_modsettings.h` — Public zero-dependency C ABI v1 SDK header for native `.asi` mod authors
- `DK_ModSettings/` — Player/author guide and `.ini` mod schema template
- `mods/` — `.PAK` mod installation and `load_order.txt` guide
- `tools/compare_pe.py` — Deterministic PE32/PE32+ build comparison utility
- `build.cmd` — Single-command MSVC x64 release build script

## License
Copyright (c) 2026 DK05 (`DRIFT_KILLER05`). See [LICENSE.md](LICENSE.md).
