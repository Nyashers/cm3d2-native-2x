# cm3d2.dll (x64) for COM3D2

**English** | [Русский](README.ru.md) | [日本語](README.ja.md)

[![Release](https://img.shields.io/github/v/release/Nyashers/cm3d2-native-2x?style=flat-square)](https://github.com/Nyashers/cm3d2-native-2x/releases/latest)
[![Build](https://img.shields.io/github/actions/workflow/status/Nyashers/cm3d2-native-2x/build.yml?branch=main&style=flat-square)](https://github.com/Nyashers/cm3d2-native-2x/actions/workflows/build.yml)
[![Platform](https://img.shields.io/badge/Windows-x64-blue?style=flat-square)](#compatibility)

Drop-in replacement for `COM3D2x64_Data\Plugins\cm3d2.dll`, built from [krypto5863](https://github.com/krypto5863)'s public-domain reconstruction and reworked for COM3D2 2.x (tested on 2.36.2).

Full C++17 source code, contract tests, and a GitHub Actions CI build workflow are included in this repo. Prebuilt binaries are published under [Releases](https://github.com/Nyashers/cm3d2-native-2x/releases).

## What changed over original and krypto5863

The upstream krypto5863 repo targeted 2.5 and was only tested on synthetic fixtures. This build adapts it for real COM3D2 2.x installs, adds the missing 2.x ABI exports, speeds up archive/mod scanning, and fixes threading and shutdown bugs:

- Added the 5 missing 2.x `DLL_FileSystemDelegate_*` exports (`CreateFile`, `DeleteFile`, `SetCallBackForIsExistent`, `SetCallBackForMallocFile`, `SetCallBackForCreateFile`), bringing the total to 220 exports (209 original 2.x exports + 11 extra exports kept from upstream).
- Restored exact PE ordinals `1..209` to match the original `cm3d2.dll` (0 mismatches). The 11 extra exports sit at `210..220`.
- Switched `.arc` reading to read-only memory mapping (`MapViewOfFile`) with a lazy name cache and an O(1) flat lookup table (`bare_index_`) for bare filenames.
- Added a persistent disk cache for `Mod\` (`BepInEx\cache\cm3d2_folder_<hash>.cache`, v2) that checks directory `mtime` on startup. On a test install with 99,223 files across 14,005 folders, `UpdateFileSystemPath() & Old` runs in ~1.02s on warm cache.
- Added a pooled AES-128-CBC CNG key cache plus a bounded in-memory `.nei` table cache (up to 2,048 entries / 64 MB).
- Replaced detached threads in `AddAutoPathForAllFolder(async)` with joinable worker threads and per-archive locking, fixing races against `rebuildBareIndexLocked` and teardown.
- Removed `BCryptCloseAlgorithmProvider` and `BCryptDestroyKey` calls from static and `thread_local` destructors so unloading the DLL cannot hit Windows Loader Lock.
- Replaced blocking `MessageBox` popups on corrupt `.menu` files inside `MenuDatabase` with `OutputDebugStringW`.
- Added an in-memory `warc` header check before writing `*_tmp` files on non-convertible `warp` patches (no wasted disk writes on every launch).
- Added a depth limit (64) and canonical-path cycle detection for NTFS junctions/symlinks; cache validation checks the target directory's `mtime`, not the junction itself.
- Capped retained `MapSnapshot` history to 8 generations and pruned expired `weak_ptr` entries from `g_shared_archives`.
- Fixed KAG `@R_call` / `@R_return` label lookup and `on_rreturn` pre-pop callback parity with original `cm3d2.dll` (fixing infinite loops on personality-templated scenarios such as `VIP_main_0001.ks`).
- Built as a clean stripped `Release` x64 DLL (`1.38 MB`), statically linked against CRT (only 5 standard Windows DLL imports: `KERNEL32`, `bcrypt`, `SETUPAPI`, `HID`, `DINPUT8`), with no `.pdb` paths or local build strings inside.

| Item | Original | krypto5863 (`4.09 MB`) | This build (`1.38 MB`) |
|---|---|---|---|
| Exports | 209 (2.x) | 215 (missing 5 legacy 2.x) | 220 (all 209 2.x + 11 upstream) |
| Ordinals `1..209` | baseline | 209 shifted | 209/209 exact match |
| `.arc` mmap + O(1) index | no | no | yes |
| `Mod\` disk cache | no | no | yes (v2, junction target mtime) |
| `.nei` AES pool + RAM cache | no | no | yes (2,048 tables / 64 MB) |
| Async autopath threads | vanilla | detached | joined + locked |
| Corrupt `.menu` dialog | modal freeze | modal `MessageBox` | `OutputDebugStringW` |
| Tested in live game | yes | synthetic only | 39/39 CTest + live COM3D2 2.36.2 |

## Installation

1. Back up your original DLL:
   ```text
   COM3D2x64_Data\Plugins\cm3d2.dll -> COM3D2x64_Data\Plugins\###cm3d2.dll
   ```
2. Grab `cm3d2-native-v1.0.1-x64.zip` from [Releases](https://github.com/Nyashers/cm3d2-native-2x/releases/latest).
3. Extract it into the game root folder (next to `COM3D2x64.exe`) so the DLL goes to `COM3D2x64_Data\Plugins\cm3d2.dll`.
4. Launch the game. First start creates `BepInEx\cache\cm3d2_folder_<hash>.cache` (if BepInEx is present); next launches read from it automatically and rebuild whenever a folder changes.

To uninstall, delete `cm3d2.dll`, rename `###cm3d2.dll` back to `cm3d2.dll`, and optionally remove `BepInEx\cache\cm3d2_folder_*.cache`.

## Building from source

Requires Windows x64, Visual Studio 2022 (MSVC C++17 toolset), and CMake 3.21+.

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

The built binary is written to `build\Release\cm3d2_reconstructed.dll` (rename it to `cm3d2.dll` before dropping into `COM3D2x64_Data\Plugins\`). You can also use `.\build.ps1 -Config Release`.

## Compatibility

- Windows 10 / 11 (x64), no VC++ Redistributable needed.
- Built and tested for COM3D2 2.x (verified live on 2.36.2 with ~99k mod files). COM3D2 2.5 is not tested or supported here.
- Tested alongside BepInEx 5, SybarisLoader, ShortStartLoader, ShortMenuLoader, ShortMenuVanillaDatabase, ModRefresh, MaidLoader, ExternalSaveData, StudioEx, AddBoneSlider, AddModsSlider, i18nEx, and XUnity.AutoTranslator.
- Built-in profiler is off by default (zero overhead). To enable it for troubleshooting, drop an empty `cm3d2_profile.enable` file next to `cm3d2.dll`; it will write `cm3d2_profile.txt`.

## Checksums

| File | Size | SHA-256 |
|---|---:|---|
| `cm3d2-native-v1.0.1-x64.zip` | 673,032 B | `0FCAE61DFC981502BDA234EECD421907E495EB3821440436026655FA95227BFB` |
| `COM3D2x64_Data/Plugins/cm3d2.dll` | 1,446,400 B | `FF68A5D21989A9C9D1B147EE123D03569E77FBA19EC72C8F2D11F3BD989411E2` |

```powershell
Get-FileHash .\COM3D2x64_Data\Plugins\cm3d2.dll -Algorithm SHA256
```

## Support

If this build helped your setup and you want to support further work, you can leave a tip on Ko-fi: https://ko-fi.com/nyashers

## Credits & licenses

Built on [krypto5863](https://github.com/krypto5863)'s public-domain reconstruction (The Unlicense), linking Kirikiri Z (`tjs2`, `KAGParser`, BSD-3-Clause) and `stb_vorbis` / `stb_image` (MIT / Public Domain). Full notices are in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) and inside the release zip. This repository and its modifications are licensed under [GNU GPL v3.0](LICENSE). See [CHANGELOG.md](CHANGELOG.md) for release history.
