# Steep XP

A small Windows tool that adds XP to your Steep reputation on a hotkey. It finds your XP in the running game itself, so it doesn't depend on a particular game version.

Made with Claude (Anthropic's AI). Source code is included so you can read exactly what it does.

> **Use offline.** Steep has online features and editing your XP could get an account flagged. Use at your own risk. This is not affiliated with Ubisoft.

## Download

- `SteepXP.exe`: 64-bit Windows
- SHA-256: `0dde0b5c25f68746a8423318604b22d30c2a61a03bb9c98a410561f039a8f23f`
- VirusTotal: <paste your VirusTotal link here> (0/68 when I scanned it)

Because it's a new, unsigned program that edits another program's memory, Windows Defender or SmartScreen may warn about it anyway. That's a false positive, and you can check the source or build it yourself (see below).

## How to use

1. Run Steep **windowed or borderless** so you can see the SteepXP window next to it.
2. Run `SteepXP.exe`. It waits for `Steep.exe` and attaches when it's running.
3. In Steep, look at the **"XP left until next level"** number. In the SteepXP window press **1** and type that number.
4. Earn a little XP in the game (finish a challenge, discover a spot, land a big air). **Don't level up.**
5. In the SteepXP window press **2** and type the **new** "XP left" number.
6. Repeat steps 4-5 until it says only a few matches remain (a few dozen at most). Two rounds is usually enough.
7. Press **F6** to start adding XP and **F6** again to stop. Default is 100,000 XP per second.

Other keys: **R** starts the scan over, **Esc** quits.

The keys only work while the SteepXP window is focused. They are not global hotkeys.

You have to repeat the scan every time you launch the game, because the memory addresses change.

## Settings

On first run it creates `SteepXP.ini` next to the exe:

| Setting | Default | What it does |
|---|---|---|
| `process` | `Steep.exe` | Name of the game process |
| `hotkey` | `F6` | Start/stop key (F1-F12, A-Z, 0-9, Space, Tab, Insert, Delete, Home, End, PageUp, PageDown) |
| `xp_per_second` | `100000` | XP added per second |
| `type` | `int` | How XP is stored: `int` or `float` |

## Troubleshooting

- **"Can't open the game"**: run SteepXP as administrator.
- **0 matches left**: press R and start over. If it keeps happening, set `type=float` in the ini.
- **Too many matches**: earn a bit more XP and press 2 again with the new number.
- **"The number went up"**: you levelled up between two numbers. Press R and start over.
- **Snapshot takes a while / uses a few GB of RAM**: normal. It briefly copies the game's memory.

## Build from source

`steep_xp.c` is a single C file. With [Zig](https://ziglang.org/):

```
zig cc -target x86_64-windows-gnu -O2 -s -o SteepXP.exe steep_xp.c
```

or with MinGW-w64:

```
x86_64-w64-mingw32-gcc -O2 -s -o SteepXP.exe steep_xp.c
```

A rebuilt exe will have a different hash than the one listed above.

## How it works

Your "XP left" number is shown on screen, so the tool uses it as a clue. It snapshots the game's writable memory, then after you gain XP it keeps only the values that changed by exactly the amount you gained (either going up or down). A couple of rounds leaves just the real XP value. When boost is on, it adds XP to those addresses in small steps ten times a second. It reads and writes the game's memory only, and makes no network connections.
