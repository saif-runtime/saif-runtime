# Debugging playbook

- **Unimplemented API**: output `*** UNIMPLEMENTED API dll!Name (caller 0x...)`. Look up the caller with `saif-disasm <exe> <caller-0x20>`. Implement with the correct signature.
- **CPU fault**: prints Unicorn error, registers, last 24 basic-block addresses and the top of the stack. Disassemble the blocks; stack dwords often contain return addresses. Unmapped-memory faults also print `[mem] invalid access type=... addr=...`.
- **Silent spin / odd behavior**: suspect a wrong stdcall arg count in the last API called before it. Use `--watch` (EIP + top APIs each second) and `--trace` (every API call; pipe through `tail`/`awk | sort | uniq -c`).
- **Host crash (SIGBUS/SEGV)**: run `lldb -b -o run -o "bt 12" -- ./build/saif-core <dir>`. It is usually a handler dereferencing a bogus guest pointer, e.g. `rt.g.at<T>(rt.arg(n))` with the wrong `n`.
- **File problems**: `GTA_TRACE_FILES=1`.
- **What does the game ask for?** `GetProcAddress`/`LoadLibraryA`/`CoCreateInstance` log what's requested; registry reads log `RegQueryValueExA` keys.
- **Disassembly oddities**: some functions contain obfuscated jumps (`jmp` into stubs, junk after); disassemble from the entry, follow control flow, don't trust linear output.
- Unicorn gotchas: no timer-based timeouts; set `CR0.PE` before loading segments; code-hook EIP rewrites are supported (that's how thunks return).

## Dev control server / MCP (preferred way to run and observe the game)
`tools/mcp/saif-mcp.mjs` (MCP server `saif-dev`, declared in `.mcp.json`) starts its own copy of `build/saif-core` (`/tmp/saif-mcp-<pid>/gta-dev-bin`, so the user's game and `pkill saif-core` are never involved) with a **visible window** and the in-game control socket. Rebuild (`ninja -C build saif-core`) before `game_start`; each start copies the fresh binary. Tools:
- lifecycle/state: `game_start {env,args,samp,restart}`, `game_stop`, `game_status` (frame, fps, paused, gGameState, SA-MP net state, newest log seq)
- observing: `logs {n,filter,since}`, `wait_for_log {pattern,since,timeout_ms}` (use `next_seq` to wait only for new lines), `screenshot {max_width}` (backbuffer, not the desktop), `perf` (fps, frame ms, JIT counters, most-interpreted insns, busiest APIs)
- driving: `input {type: key|text|click|mouse_move|mouse_button|mouse_look}` (SDL key names, menu clicks in game pixels), `wait_frames {n}`, `pause`/`resume`/`step_frames`
- inspecting: `read_memory`, `write_memory` (invalidates JIT blocks), `registers`, `disassemble` (live guest memory), `set_api_trace`
**Agent mode:** with the dev server on, the window starts view-only: the user's keyboard/mouse are ignored (they only reach the game through `input`), a red "AGENT MODE - view only" label and an "Unlock (take control)" button sit top right (native NSView overlay in `platform_sdl.mm`, so it is not in `screenshot`). Unlocking turns the label green; the button or Cmd+L locks again. `game_status`/`status` reports `user_control`.
**Testing speed rules:** skip all cutscenes/movies/logos (Return, Escape or Space), never wait longer than needed (`wait_for_log` / `wait_frames`, not fixed sleeps), batch inputs, keep screenshots small. Menu recipe (verified): wait until `game_status.game_state` is 7, Return opens Start Game, then `mouse_move` to the item (e.g. LOAD GAME at about x=440,y=445 in 1680x1050) and Return; on the Load Game list check that slot 1 is highlighted, Return loads it, then poll for `game_state` 9. Movement: hold W with `hold_ms` 2500-4000 per leg and screenshot after each leg. Fast path to gameplay: Return through the logos to the Game menu (NEW GAME is first; check before pressing Return, DELETE GAME is destructive), Return on NEW GAME, Escape when the Pause Menu pops up, Return to skip the intro cutscene.
Alt-tabbing away and back must not pause the game: with the dev server on, focus loss is ignored and focus gain sends no WM_ACTIVATEAPP/WM_ACTIVATE (the lone activate used to open the Pause Menu). Key taps need `hold_ms` of about 150 at 300 fps; 80 ms is sometimes missed.
Send input with the `input` tool. Without MCP: `./build/saif-core <dir> --dev` creates `/tmp/saif-dev.sock` (JSON lines: `{"id":1,"cmd":"status"}`; commands in `src/devserver.cpp`). Requests run on the scheduler thread between JIT slices (screenshot/pause wait for the next Present); log and frame waits are served from the socket threads so they still answer if the guest hangs. Pausing keeps the host clock running (one big time step on resume). Socket mode is 0600 and `write_memory` is code execution in the guest: keep it local.

## Environment flags (all optional)
| Flag | Effect |
|---|---|
| `GTA_JIT_STATS=1` | print block+fallback stats every 10 s (`interpreted instructions:` = what still goes through Unicorn) |
| `GTA_GFX_STATS=1` | every 300 frames: draws, skipped (rt/shader/other + reasons), wall-clock timestamp |
| `GTA_INPUT_LOG=1` | log key transitions and keyboard polls with keys down |
| `GTA_TRACE_FILES=1` | log file opens/failures |
| `GTA_SHADERS=1` | report SM2.0 caps (default is fixed-function caps; they switch on by themselves when a shader mod such as SkyGfx is loaded, see `needs_shaders` in mods.cpp) |
| `GTA_SHADER_LOG=1` / `GTA_SHADER_DUMP=1` | shader creation and first-draw log (decl, texture stage, fog) / translated MSL of every shader (and raw tokens of ones that fail) |
| `GTA_SHADER_DEBUG_VS=uv\|nrm\|v<N>` + `GTA_SHADER_DEBUG_NOTEX=1` | paint a vertex shader's UV / normal / input register as colour, optionally without texturing |
| `GTA_PROF=1` | every 5 s: wall time split into guest code per module (exe / SkyGfx / SilentPatch / CLEO / other DLLs), time per API handler, and the hottest DLL call sites |
| `GTA_VSC_LOG=1` | log SetVertexShaderConstantF calls that cover c17 |
| `GTA_HIDDEN=1` | hidden SDL window (breaks input flow; don't use) |
| `--trace`, `--watch`, `--dump-pe` | CLI flags: every API call; EIP+top APIs+thread states each second; PE dump |

## Recipes
- **Which instructions does the JIT still interpret?** `GTA_JIT_STATS=1` with the dev MCP (`perf` shows the same histogram) and read the histogram.
- **Host-side hot spots:** `sample $(pgrep -x saif-core) 8 -file /tmp/s.txt` and read "Sort by top of stack" (ignore idle SDL/Metal threads).
- **Black screen after the menu:** the world draws through vertex shaders that Saif could not translate (see `GTA_SHADER_LOG`) — keep the default (no-shader caps) unless a shader mod needs them. **Frozen at the menu / frames not advancing:** the game thinks it isn't the foreground app (no `WM_ACTIVATEAPP`), or a thread is starved (see preemption).
- **Two threads stuck in Sleep(0xFFFFFFFF)/waits:** a scheduling deadlock; check the JIT time-slice budget (`Ctx::budget`) and the yield/`block_until` paths.
- **Don't `pkill saif-core` while the user is testing**; copy the binary to `/tmp/gta-test-bin` for your runs.
