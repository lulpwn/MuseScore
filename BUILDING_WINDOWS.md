# Building this fork on Windows (Visual Studio 2026)

Based on the upstream guide
(<https://musescore.org/en/handbook/developers-handbook/compilation/compile-instructions-windows-visual-studio>),
adapted so that **nothing is installed globally** beyond Visual Studio itself.

## Toolchain

| Component | Where it lives | Notes |
|---|---|---|
| Visual Studio 2026 Community (v18) | `C:\Program Files\Microsoft Visual Studio\18\Community` | Needs the "Desktop development with C++" workload. MSVC 14.51, Windows SDK 10.0.26100. |
| CMake | Bundled with VS (`Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin`) | `msvc_build.bat` adds it to `PATH` for the build only. |
| Qt 5.15.2 (msvc2019_64) | `dependencies\Qt\5.15.2\msvc2019_64` | Installed with `aqtinstall` (log: `aqtinstall.log`). msvc2019 binaries are ABI-compatible with VS 2026. |
| aqtinstall venv | `dependencies\qt-installer` | Python venv used only to download Qt. Its base interpreter points at a Codex runtime cache, so recreate it if Qt ever needs re-installing (see below). |
| MuseScore prebuilt deps (lame, ogg, vorbis, sndfile, portaudio, zlib, WinSparkle, OpenSSL) | `dependencies\include`, `dependencies\libx64` | From the upstream `dependencies.7z`. |
| Steinberg VST3 SDK 3.7.7 (`358b72ee`) | `dependencies\vst3sdk` | Passed as `-DVST3_SDK_PATH=.../dependencies/vst3sdk` (cached in the build tree). If missing, CMake fetches it into `<build dir>\_deps`. See `VST3_PLAYBACK.md`. |

`dependencies/` and `msvc.*` are git-ignored.

## Build

From the repo root in **cmd** (or `cmd /c "call .\msvc_build.bat ..."` from PowerShell):

```bat
msvc_build.bat relwithdebinfo          :: configure (first time) + build target mscore
msvc_build.bat installrelwithdebinfo   :: copy exe, Qt DLLs, soundfont etc. to msvc.install_x64
```

- With VS 2026 the build tree is `msvc.build_vs2026_x64` (kept separate from the
  old VS 2022 tree `msvc.build_x64`, which is stale; nothing references it any more).
- Output: `msvc.install_x64\bin\MuseScore3Evo.exe`.
- `release` / `install` and `debug` / `installdebug` work the same way.
- Delete `msvc.build_vs2026_x64\CMakeCache.txt` to force a reconfigure.
- To work in the IDE, open `msvc.build_vs2026_x64\mscore.sln`, set `mscore` as
  startup project and pick `RelWithDebInfo`.

## Re-installing Qt locally (only if `dependencies\Qt` is lost)

```bat
py -3 -m venv dependencies\qt-installer
dependencies\qt-installer\Scripts\pip install aqtinstall
dependencies\qt-installer\Scripts\aqt install-qt windows desktop 5.15.2 win64_msvc2019_64 -m qtlocation qtwebchannel qtxmlpatterns -O dependencies\Qt
```
