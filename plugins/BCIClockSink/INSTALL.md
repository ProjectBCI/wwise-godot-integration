# BCI Clock Sink: Authoring plug-in install (BROKE-296 Task 4)

Every machine that opens the Broken Cadence Wwise project or generates its SoundBanks needs
the Authoring part of this plug-in. Without it, Wwise Authoring sees the `BCI_Clock_Sink` Audio
Device ShareSet as an unknown plug-in, and bank generation fails. Distribution is a **manual copy**
(Adam, 2026-12-08), checked by the workspace onboarding script.

## What to copy

Copy two files into `<Wwise 2025.1.4 install>\Authoring\x64\Release\bin\Plugins\`, with Wwise
Authoring closed:

| File | sha256 | Built from |
|---|---|---|
| `BCIClockSink.dll` | `228F18226DFF4CC42A257C5F61B9302D7610B3600E80B051B73704932B4717A5` | `bci/audio-clock` 7173e0c (2026-12-08 15:52) |
| `BCIClockSink.xml` | `A917A11F5590EB4E1D8ADA1E27F27F094B986FE74B5EA1A3C6199EF0EF8F82E3` | `plugins/BCIClockSink/WwisePlugin/BCIClockSink.xml` |

Installed on the shared dev machine 2026-12-08 16:19 (`H:\WWise\Wwise2025.1.4.9062`). The
Plugins folder went from 132 to 134 files, with no other change.

Task 5 rebuilds the DLL from the final branch commit and updates this table.

## How to build it (never into the Wwise install)

`wp.py build` writes into `SDK\x64_vc170`, `Authoring\x64\Release\obj` and `SDK\include`. Do
not use it. Instead, after `wp.py premake Authoring`:

1. Point the generated Authoring project's static-lib link input at `$(OutDir)`.
2. Build the solution with MSBuild global properties that keep every output out of the install:

```
msbuild BCIClockSink_Authoring_Windows_vc170.sln /p:Configuration=Release /p:Platform=x64 ^
  /p:OutDir=<scratch>\out\ /p:IntDir=<scratch>\obj\ /p:PostBuildEventUseInBuild=false
```

## Mac

Mac Authoring needs its own build (BROKE-301, GitHub Actions). Until then, the ShareSet is only
the main output on Windows (`project.godot` override `...audio_device_shareset.windows`).
