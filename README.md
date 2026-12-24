# Script and DLL Lag Recorder for Fallout 4

An F4SE plugin that records which Papyrus scripts are held up, and why, and which DLL the game's main thread is busy in.
It only reads: it changes nothing in the script engine. Port of the Skyrim version
([Nexus 203822](https://www.nexusmods.com/skyrimspecialedition/mods/203822), [source](https://github.com/Tonycubed2/scriptlagrecorder)).

## Requirements

- Fallout 4 1.11.240 (current Steam version)
- [F4SE](https://www.nexusmods.com/fallout4/mods/42147)
- [Address Library for F4SE Plugins](https://www.nexusmods.com/fallout4/mods/47327)

## In game

- **Pip-Boy > Inventory > Holotapes > Lag Recorder** opens the window. The holotape is given once a save is loaded
  (again if it was dropped or sold).
- In the window: **Set hotkey** (then press the key) to open and close it with a key as well; **Clear** removes the key.
- The window has: record on/off, DLL time on/off, the language, **Make a report**, **Start over**, **Open the report
  folder**, **Copy the report**, and live lists of the heaviest scripts and the DLLs using the most time.
- Esc, the X or **Close** closes it. The game is paused while it is open.

## Files

- `Documents\My Games\Fallout4\F4SE\ScriptLagRecorder\` - reports (`Report <date>.txt`) and the tables of every
  session (`_scripts.csv`, `_inside.csv`, `_timeline.csv`, `_slow.csv`, `_dlls.csv`, `_report.txt`)
- `Documents\My Games\Fallout4\F4SE\ScriptLagRecorder.log`
- `Data\F4SE\Plugins\ScriptLagRecorder.ini` - Record, DllTime, Hotkey (Windows key code), Language

## Translations

`Data\F4SE\Plugins\ScriptLagRecorder\lang\<code>.txt`, the same format as the Skyrim version (copy `template.txt`).
Russian (`ru.txt`) by subirs, from the Skyrim version.

## Build

Visual Studio 2022 and [xmake](https://xmake.io), in a Developer Command Prompt:

```
git clone --recursive https://github.com/Tonycubed2/ScriptLagRecorderF4
cd ScriptLagRecorderF4
xmake config -y -m releasedbg
xmake build -y
```

Output: `build\windows\x64\releasedbg\ScriptLagRecorder.dll`. The plugin `ScriptLagRecorder.esl` is made by
`tools\make_esl.py` (one NOTE record, the holotape, 0x800).

## How it works

- Scripts: the script engine's StatsEvent comes once per update, while no script runs; the running stacks are read under
  the engine's own lock and each is counted as start, turn, locked, other or sleep (a latent wait such as Utility.Wait,
  not counted as lag).
- DLLs: about 10 times a second the main thread is stopped for a few microseconds, its stack is copied, and the call
  chain is matched to the loaded modules (same method as the Skyrim version).
- Holotape: `PipboyManager::PlayPipboyLoadHolotapeAnim` is hooked; the Lag Recorder tape opens the window instead of
  playing, every other tape plays as always.
- Window: Dear ImGui on the game's swap chain (Present), input from the game window's messages; while it is open the
  game ignores keyboard and mouse and is paused.

## Credits and license

- CommonLibF4 (libxse), GPL-3.0: https://github.com/libxse/commonlibf4
- Dear ImGui by Omar Cornut, MIT: https://github.com/ocornut/imgui
- F4SE team; meh321 and the Address Library for F4SE Plugins team
- subirs: Russian translation

This mod is licensed under the GNU General Public License v3.0 (see LICENSE), as CommonLibF4 requires.
