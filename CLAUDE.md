
# CLAUDE.md — agent guide for Saif runtime
Saif: Native macOS (Apple Silicon) runtime for GTA: San Andreas.

## Prime directives
1. **Never modify the game install** treat the user's game install as read-only (usually `~/gtasa`). Saif runs the game; it should not modify it unless specifically requested.
2. **No game assets or IP game content in the repo.** Only our code. Don't commit disassembly dumps of large game portions. 
3. **No closed source and/or paid dependencies.** Open-source deps only (e.g. Unicorn is fine).

## Commands
```bash
cmake -S . -B build -G Ninja && ninja -C build saif-core
./build/saif-core ~/gtasa [--trace] [--watch]
GTA_TRACE_FILES=1 ./build/saif-core ~/gtasa
# The game waits on press-to-continue screens; agents drive it through the dev MCP (below), not by hand.
GTA_JIT_STATS=1 ./build/saif-core ~/gtasa   # fallback histogram (Unicorn only runs the few instructions the JIT does not translate)
./build/saif-disasm ~/gtasa/gta_sa.exe <hexVA> [count]
```
Packaging/release (`VERSION`, signing, notarization): `docs/RELEASE.md`; `tools/package_app.sh [--sign|--notarize]`. Never run `--notarize` unless the user asks.

## Dev MCP 
This is the way agents run and test the game; prefer it over shell scripts, sleeps and desktop screenshots.  
MCP server `saif-dev` (`.mcp.json`, `tools/mcp/saif-mcp.mjs`; needs a one-time approval and a session restart to load) runs a private copy of the game in a **visible window in agent mode**: the user's keyboard/mouse are ignored ("AGENT MODE" label, top right) until they press Unlock; Cmd+L re-locks. Tools: `game_start`, `game_status`, `wait_for_log`, `logs`, `screenshot`, `input`, `wait_frames`, `pause`/`resume`/`step_frames`, `read_memory`, `write_memory`, `registers`, `disassemble`, `perf`, `game_stop`. Rebuild (`ninja -C build saif-core`) before `game_start`. If the tools are not loaded in your session, use the same server through `node tools/mcp/devctl.mjs <cmd> '<json>'` after starting a copy with `--dev-socket=PATH`. Full list, protocol and gotchas: `docs/DEBUGGING.md` ("Dev control server / MCP").
**Be fast:** skip every cutscene, movie and logo (Return/Escape/Space), poll state (`game_state` via `game_status`, `wait_for_log`) instead of fixed waits, send several inputs per step, and take small screenshots (`max_width` 450-600) only when a decision depends on them. Check a menu highlight with a screenshot before pressing Return on it (DELETE GAME is destructive).
Gotchas learned: use `hold_ms` 150-200 for key taps (short taps get dropped at 300 fps); arrow keys were unreliable in the Game menu, so hover with `input mouse_move` (game pixels, 1680x1050 at the user's setup) and press Return; after New Game or loading a save the Pause Menu can pop up, resume it by pressing Return on RESUME (Escape was flaky); `gGameState` 7 = menu, 9 = playing; pause flags are bytes at 0xb7cb49 (user pause) and 0xba67a4 (menu).

## How the work loop goes
Run the game → it stops at the first unimplemented API / CPU fault (printed with caller address, registers, last 24 basic blocks, stack) → implement that API faithfully (check the real Win32/D3D9/DInput signature and argument count!) → repeat. See `docs/DEBUGGING.md`.

## Code conventions
- C++20, Objective-C++ only in `*.mm` (Metal/SDL glue). Match surrounding style: 2-space indent, compact one-line handlers for trivial APIs, short comments only for non-obvious facts.
- Win32 API handlers: `API("kernel32", Name, nargs) { ... });` (nargs = stdcall arg count; **negative = cdecl**). Arguments via `rt.arg(i)`; guest memory via `rt.g.at<T>(addr)`/`rt.g.ptr(addr)`; return value is EAX.
- COM methods: declare vtable once with `ComDef`, implement with `COM_METHOD(dll, Iface, Method, nargs_excluding_this)`; `rt.arg(0)` is `this`, args start at `rt.arg(1)`. Missing methods trap with their name, which is intended.
- Registration uses static initializers, so source files must be in the `gtacore` **OBJECT** library (a static lib would drop them).
- Add new source files to the `add_library(gtacore OBJECT ...)` list in CMakeLists.txt.
- Never use Unicorn timeouts for preemption (host SIGBUS); preemption is the JIT's block budget (`Ctx::budget`).
- Blocking APIs use the retry pattern (`block_until` + re-execution of the thunk), see `docs/ARCHITECTURE.md`.

## Testing
- No automated unit/feature testing is in place.
- Your testing through the MCP is ok for basic stuff, but can get very slow for testing actual gameplay/missions/other stuff. In this case, ask the user to test the game live with clear instructions. Keep test runs short, run them with `run_in_background`, never sleep-poll, and **use a copy of the binary for your own runs** (`cp build/saif-core /tmp/gta-test-bin`; `pkill -f gta-test-bin`) so you never kill their game with `pkill saif-core`.

## Pitfalls already paid for (don't repeat)
- Unimplemented thunks can be hit from helper-thread contexts too; host handlers must not crash on null-page guest pointers (see `null_page` in win32_kernel.cpp).
- Guest regs in the JIT must always be written with W-forms (zero upper half), flags live in NZCV with inverted carry: take care when touching `jit.cpp`.
- Wrong stdcall `nargs` corrupts the guest stack silently and shows up later as a spin or bogus fault. Verify counts against the MSDN signature.
- Unicorn x86 needs `CR0.PE=1` before loading segment registers from the GDT; `UC_X86_REG_FS_BASE` is a no-op in 32-bit mode.
- macOS arm64 page size is 16 KB: guest regions are mapped 16 KB-aligned.
- `sed` with `/` in replacements inside `&&` chains has silently skipped writing files; prefer Python or the editor tools for multi-line edits.

## Where things are
See `docs/ARCHITECTURE.md` source map. Quick: `runtime.cpp` (threads, scheduler, thunks), `win32_kernel.cpp`/`win32_user.cpp` (Win32 HLE), `d3d9.cpp` (D3D9 objects/state), `com.cpp` (COM objects), `vfs.cpp` (path mapping), `platform_sdl.mm` + `input.cpp` (window/input), `ddraw.cpp`/`dsound.cpp`/`dinput.cpp` (other DirectX).
