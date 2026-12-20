<img src=".github/icon.png" width="100" />

![GitHub Release](https://img.shields.io/github/v/release/saif-runtime/saif-runtime)
![GitHub Downloads (all assets, all releases)](https://img.shields.io/github/downloads/saif-runtime/saif-runtime/total)

## Saif: native macOS runtime for GTA:SA

Saif is a purpose-built runtime that plays your own copy of GTA: San Andreas on Apple Silicon. No Wine, no CrossOver, no virtual machine, no paid software.

- ✅ Tuned for GTA:SA, so the CPU and GPU paths are optimised directly
- ✅ Free: no subscriptions, no Windows licence, no VM to configure
- ✅ Lightweight app with a simple launcher: pick your game folder, press Launch
- ✅ Widescreen, ultrawide and borderless fullscreen supported

This repository hosts the source code, releases and issue tracker for Saif.

For more information and setup, visit https://saif-runtime.github.io/.

> ⚠️ Note: GTA:SA game files are not included.
> Saif is an independent project and is not affiliated with or endorsed by Rockstar Games or Take-Two Interactive.
> Grand Theft Auto and San Andreas are trademarks of their respective owners. You must own a legitimate copy of the game.

## How it works
`gta_sa.exe` is a 32-bit x86 Windows program. macOS on Apple Silicon cannot run it directly. Instead of emulating all of Windows, this project is a purpose-built **high-level-emulation runtime** for this one game:

- loads the original PE executable into a 32-bit guest address space,
- runs its x86 code through a custom x86-32 to ARM64 JIT with Unicorn as the fallback for the few instructions it does not translate and as the test oracle,
- implements only the ~300 Windows APIs the game actually uses (kernel32, user32, ...) on the host,
- implements the game's DirectX interfaces (Direct3D 9, DirectSound, DirectInput, DirectDraw probe, DirectShow movies) on native macOS technology (Metal, CoreAudio via SDL, SDL input).

The game directory is **read-only**: nothing is ever written there. Saves, settings and other writes go to `~/Library/Application Support/saif/overlay/`.

## Building from source

### Requirements
- Apple Silicon Mac (developed on M1 Max, macOS 27), Xcode command line tools, CMake >= 3.24, Ninja.
- A legitimate, complete Windows install of GTA: San Andreas. Only **v1.0 US (`gta_sa.exe`, 14,383,616 bytes)** has been analysed so far. No game files are in this repo or ever will be.

### Build and run
```bash
cmake -S . -B build -G Ninja      # first configure fetches Unicorn, Capstone, SDL3 (a few minutes)
ninja -C build saif-core
./build/saif-core /path/to/gtasa            # run
./build/saif-core /path/to/gtasa --trace    # log every emulated API call
./build/saif-core /path/to/gtasa --watch    # once a second: guest EIP + hottest APIs
./build/saif-core --dump-pe /path/to/gtasa/gta_sa.exe
./build/saif-disasm /path/to/gtasa/gta_sa.exe 824570 30   # disassemble guest VA (hex)
```
`GTA_TRACE_FILES=1` logs every file the game opens (guest path and host path). Dev runs use the control server (`--dev`, see the dev MCP in docs/DEBUGGING.md) to send input. Other debug flags: see [docs/DEBUGGING.md](docs/DEBUGGING.md).

## Controls and display
- Keyboard and mouse work as in the PC game (WASD, mouse look/buttons, Shift, etc.). In gameplay the mouse is captured; in menus and the pause screen the normal macOS cursor is shown and used for hovering/clicking (the game's own cursor sprite is patched out).
- Options > Display Setup lists the fixed resolutions plus your display's native size; enable Widescreen with a matching 16:9/16:10/21:9 resolution. Choosing your exact desktop resolution switches to borderless fullscreen; Alt+Enter toggles fullscreen.

## Documentation
| Doc | Purpose |
|---|---|
| [docs/RELEASE.md](docs/RELEASE.md) | Build, versioning (`VERSION`), signing, notarization, step-by-step release checklist |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | How the runtime works, source map, key mechanisms |
| [docs/GUIDELINES.md](docs/GUIDELINES.md) | Coding rules, safety rules, workflow |
| [docs/DEBUGGING.md](docs/DEBUGGING.md) | Debugging playbook and lessons learned |
| [CLAUDE.md](CLAUDE.md) | Entry point for AI-assisted development sessions |

## License
Saif is licensed under the [GNU General Public License v2.0](LICENSE) (GPL-2.0-only), which is also the license of Unicorn, one of the libraries it links. Capstone (BSD), SDL3 (zlib), stb and pl_mpeg (public domain/MIT) are compatible with it. GTA: San Andreas and the SA-MP client are not part of this project and are not covered by this license.
