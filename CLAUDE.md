# CLAUDE.md

Personal fork of MuseScore 3.x (based on Jojo-Schmitz's 3.x continuation), branded
**MuseScore3Evo**. Adds VST3 instrument hosting (`VST3_PLAYBACK.md`), live MIDI
input/velocity improvements, and piano-roll tweaks.

## Git
- `origin` = https://github.com/lulpwn/MuseScore (the user's fork), `upstream` = Jojo-Schmitz/MuseScore.
- Main branch: `3.x`. Commit/push only when asked.

## Building
- Windows + Visual Studio 2026 only. Full details: `BUILDING_WINDOWS.md`.
- Install any new dependency inside the project (`dependencies/`), never globally.
- Build: `cmd /c "call .\msvc_build.bat relwithdebinfo"` then `... installrelwithdebinfo`.
  Build tree `msvc.build_vs2026_x64`, output `msvc.install_x64\bin\MuseScore3Evo.exe`.
- Long builds: run in background and log to `msvc.build_vs2026_x64\build_log.txt`.

## Code layout (main areas)
- `mscore/` – application UI (preferences dialog, piano roll in `mscore/pianoroll/`, synth UI)
- `libmscore/` – score model and layout
- `audio/`, `audiodrivers/` – synthesizers, PortAudio/PortMidi drivers (`pm.cpp`)
- `importexport/`, `thirdparty/`, `mtest/` (unit tests), `vtest/` (visual tests)
