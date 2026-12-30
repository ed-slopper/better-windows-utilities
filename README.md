# Better Windows Utilities

Small, fast replacements for the Windows tools that annoy me. Each one lives in its own folder and works on its own, so grab only what you want.

| Utility | Replaces | What's better |
| --- | --- | --- |
| [BetterVolume](BetterVolume) | Volume mixer (`SndVol.exe`) | Stretches to fit your apps, puts the noisy ones first, switches speakers and mic in two clicks |
| [BetterSnip](BetterSnip) | Snipping Tool | Press a key, crop, scribble in red, press it again, paste |
| [BetterNotepad](BetterNotepad) | Notepad | Saves everything by itself, never asks, starts blurred so nobody reads your notes, opens any recent file |
| [BetterPaint](BetterPaint) | Paint | Endless dark canvas, a pixel pencil, undo without a limit, tabs that save themselves |

More to come.

## Get one

Windows 10 or 11, nothing to install. Download it and run it:

- [BetterVolume.exe](https://github.com/ed-slopper/better-windows-utilities/releases/latest/download/BetterVolume.exe)
- [BetterSnip.exe](https://github.com/ed-slopper/better-windows-utilities/releases/latest/download/BetterSnip.exe)
- [BetterNotepad.exe](https://github.com/ed-slopper/better-notepad/releases/latest/download/BetterNotepad.exe)
- [BetterPaint.exe](https://github.com/ed-slopper/better-paint/releases/latest/download/BetterPaint.exe)

The programs aren't signed, so Windows may warn you the first time: click **More info**, then **Run anyway**. All versions are on the [releases page](https://github.com/ed-slopper/better-windows-utilities/releases); BetterNotepad's are on [its own](https://github.com/ed-slopper/better-notepad/releases), and so are [BetterPaint's](https://github.com/ed-slopper/better-paint/releases).

## Build it yourself

In PowerShell:

```powershell
git clone https://github.com/ed-slopper/better-windows-utilities
cd better-windows-utilities
```

Then build the one you want:

```powershell
powershell -ExecutionPolicy Bypass -File BetterVolume\build.ps1
powershell -ExecutionPolicy Bypass -File BetterSnip\build.ps1
powershell -ExecutionPolicy Bypass -File BetterNotepad\build.ps1
powershell -ExecutionPolicy Bypass -File BetterPaint\build.ps1
```

The `.exe` lands in that utility's folder. BetterSnip builds with what's already in Windows; BetterVolume, BetterNotepad and BetterPaint need the free Visual Studio C++ Build Tools (the script tells you how to get them).

## Adding a utility

One folder per utility, with its own `README.md` and a `build.ps1` that leaves the `.exe` next to it. Then add a row to the table above.
