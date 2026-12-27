# BetterSnip

Press a key, your screen freezes, crop the bit you want, scribble on it in red, press the key again. It's on your clipboard, ready to paste.

- **Print Screen**: grab the screen the mouse is on
- **Drag**: crop to the part you want, or just click once to keep the whole screen
- **Drag again**: draw inside it with the red marker
- **Print Screen again, or the blue ✓**: copy it and close
- **Red ✗**: close without copying
- **Gray ↶**: undo the last stroke

Also: `Ctrl+Z` undoes the last stroke (or the crop, if you haven't drawn anything), `Enter` or `Ctrl+C` copies, `Esc` cancels.

## Get it

Windows 10 or 11, nothing to install. In PowerShell:

```powershell
git clone https://github.com/ed-slopper/bettersnip
cd bettersnip
powershell -ExecutionPolicy Bypass -File build.ps1
.\BetterSnip.exe
```

It sits in the tray. Right-click it to change the key, start it with Windows, or quit.

## Good to know

- While it's running, plain Print Screen opens BetterSnip instead of the Windows Snipping Tool. `Win+Shift+S`, `Alt+Print Screen` and `Win+Print Screen` still work as normal.
- Nothing is saved to disk or sent anywhere. The picture only goes to your clipboard.
- The key won't work while a program running as administrator is in front, unless BetterSnip is running as administrator too.
