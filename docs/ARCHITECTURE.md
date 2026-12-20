# Architecture

```
gta_sa.exe (x86-32 guest code)
   │  runs in
CPU: ARM64 JIT (docs/JIT.md); a Unicorn engine per guest thread only runs the instructions the JIT does not translate (fallback/oracle)
   │  calls out through
Import/GetProcAddress thunks (0x7f000000..)  → host handlers
   ├─ Win32 HLE (kernel32/user32/advapi32/ole32/winmm/ws2_32)  win32_kernel.cpp, win32_user.cpp
   ├─ COM objects (guest vtables of thunks)                      com.cpp
   │     ├─ Direct3D 9 → state tracking → Gfx backend            d3d9.cpp, d3d9.h → gfx_metal.mm (Metal)
   │     ├─ DirectInput8 → input state                           dinput.cpp, input.cpp
   │     ├─ DirectSound8 + 3D → software mixer → SDL audio       dsound.cpp
   │     ├─ DirectShow facade → pl_mpeg movies                   dshow.cpp
   │     └─ DirectDraw7 (adapter probe)                          ddraw.cpp
   ├─ vorbisFile (ov_*) via stb_vorbis                           vorbisfile.cpp
   ├─ VFS (read-only game dir + write overlay)                   vfs.cpp
   └─ Platform (SDL3 window, event pump)                         platform_sdl.mm
```

## Guest address space
One `mmap(4 GB, PROT_NONE, NORESERVE)`; host pointer = `base + guest_addr`. Regions are `mprotect`ed RW and mapped into every Unicorn engine with `uc_mem_map_ptr` (16 KB aligned). **All regions must be mapped before threads (Cpus) are created.** Layout:

| Range | Use |
|---|---|
| 0x00400000.. | exe image (sections as PE) |
| 0x10000000–0x30000000 | guest heap (free-list allocator, 8-byte chunk header `{size,total}`) |
| 0x30000000–0x70000000 | VirtualAlloc area + thread stacks |
| 0x7f000000.. | API thunks (16 bytes each; `ret` byte, intercepted by a code hook) |
| 0x7ff00000.. | PEB at base, TEBs from +0x10000 (stride 0x4000, GDT at TEB+0x1000, TLS slots at TEB+0xe10) |

## Calling into host: thunks
Every import (and each `GetProcAddress`, and each COM vtable slot) gets a thunk address. A `UC_HOOK_CODE` over the thunk range calls `Runtime::on_thunk`: look up `ApiDef`, run the handler, then emulate the return (pop return address, pop `nargs*4` for stdcall, set EAX, EIP). Negative `nargs` = cdecl. Unimplemented thunks print `*** UNIMPLEMENTED API name (caller ...)` and stop the run.

## Threads and scheduling
Each guest thread owns a `Cpu` (Unicorn engine) over the shared memory; one host thread runs them cooperatively (`Runtime::run`). A thread runs until it yields/blocks, finishes, or exceeds the block budget (only when >1 thread or `--watch`). Blocking uses the **retry pattern**: `block_until(pred, timeout)` marks the thread Blocked and sets `retry_`, leaving EIP/ESP at the thunk so the same API call is re-executed on wake; handlers check `cur->timed_out`. Critical sections, events, semaphores, mutexes, Sleep follow this.

`Runtime::tail_call(fn, args)` finishes a stdcall API by calling a guest function (used by `DispatchMessageA` → WndProc); the guest function's `ret` returns straight to the original caller with its result in EAX.

## COM
`ComDef(dll, iface, {method names})` declares a vtable; `com_new` allocates `{vtbl, refcount, user0, user1}` in guest heap. Methods are `dll!Iface::Method` thunks. Default `AddRef/Release/QueryInterface` are provided. D3D9 stores a host-side `D3DObj` per resource, with its index in `user0`.

## D3D9
`d3d9.cpp` keeps one global `D3DState` (render/sampler/TSS state, transforms, lights, shader constants, stream bindings, bound objects) and resource memory in guest heap (so `LockRect`/`Lock` hand out real guest pointers). Draw calls build a `DrawCall` and call `gfx()->draw(rt, state, call)`. Resource `version`/`dirty` fields let the backend re-upload after `Unlock`. The default `Gfx` is a no-op; install the Metal backend with `set_gfx()`.

Shaders: `d3dshader.cpp` translates D3D9 vs_1_1–3_0 / ps_2_0–3_0 bytecode to MSL (ps_1_x, call/ret, predication are not supported; the draw is skipped and logged). `gfx_metal.mm` builds a pipeline per (vs, ps, vertex decl): a vertex shader reads the guest streams directly through a Metal vertex descriptor (`draw_vs`), a missing stage falls back to the fixed-function `fvs`/`ffs`. Vertex-shader fog ignores `oFog` and uses fixed-function fog from view depth. Shader caps are only reported when a mod flagged `needs_shaders` (SkyGfx) is loaded.

## VFS
`Vfs::normalize` converts Windows paths to `/GTA/...` (fake install root `C:\GTA`). Reads check the overlay first, then the game dir (case-insensitive). Writes always target the overlay; opening an existing game file for write copies it first.

## Input and window
`platform_pump()` (called from `PeekMessageA` and `Present`) translates SDL events into (a) DirectInput state (`input.cpp`, DIK codes), (b) `GetKeyState` VK state, (c) Win32 messages for the guest WndProc. Mouse is captured in relative mode while focused; the game reads deltas through the DInput mouse device.

## CPU backends
`Cpu` (guest.h) holds a Unicorn engine plus a `Ctx` (ctx.h). With `jit == false` registers live in Unicorn; with `jit == true` they live in `Ctx` and Unicorn is used only to interpret single instructions the translator can't handle. `Runtime::run` calls `Jit::run(thread)` or `uc_emu_start`. `Runtime::on_thunk` returns true when the slice must end. `Runtime::call_guest(fn,args)` runs a guest function synchronously from a host handler on a helper thread context (used by `ov_open_callbacks`); `Runtime::set_st0(double)` returns doubles via the x87 stack. Details of the translator: `docs/JIT.md`.

## Audio
`dsound.cpp`: buffers hold guest memory; the mixer (SDL audio-stream callback thread, mutex-protected) does linear resampling, volume/pan, 3D distance attenuation and panning from the listener, plus a movie PCM queue (`audio_movie_push`). Play cursors advance in real time.

## Movies
`dshow.cpp` implements just the DirectShow interfaces the game queries (IGraphBuilder, IMediaControl, IMediaEventEx, IVideoWindow, IBasicAudio, IMediaSeeking). `RenderFile` loads the .mpg, `Run` starts a pl_mpeg decoder advanced by `dshow_tick()` from `platform_pump()`, frames go to `Gfx::present_image`, and the end posts the notify message (0x40d) so `GetEvent` returns EC_COMPLETE.

## Source map
`src/pe.*` loader · `guest.*` memory/threads types · `runtime.cpp` boot, scheduler, thunk dispatch, call_guest, fault dump · `jit.*`, `a64.h`, `ctx.h` ARM64 translator · `gfx_metal.mm` Metal backend · `d3dshader.*` D3D9 shader bytecode to MSL · `hlsl.*`, `d3dcompiler.cpp` D3DCompile: mod HLSL straight to MSL (subset: no structs/matrices/cbuffers; the blob is recognised by `d3d_translate_shader`; ps_3_0 caps only for libfpv callers) · `msvcrt.cpp` msvcrt HLE for MinGW mods · `waveout.cpp` winmm waveOut on SDL audio · `dinput_joy.cpp` DirectInput8W joysticks on host SDL (RC radios) · `dshow.cpp`, `vorbisfile.cpp`, `profile.cpp` · `win32.h` handle table · `win32_kernel.cpp` · `win32_user.cpp` · `com.*` · `d3d9.*` · `ddraw.cpp` · `dsound.cpp` · `dinput.cpp` · `input.*` · `platform.h`, `platform_sdl.mm`, `platform_null.cpp` · `vfs.*` · `patches.cpp` (byte-checked in-memory guest patches) · `main.cpp` · `tools/disasm.cpp`.
