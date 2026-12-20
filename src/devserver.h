// Dev control server (--dev / GTA_DEV_SOCKET): a unix-socket JSON-lines API that lets tools/mcp/saif-mcp.mjs drive and inspect a running game.
// Requests that touch guest/gfx/input state are queued and executed by the main (scheduler) thread between JIT slices or inside Present;
// log queries and frame waits are answered directly from the connection threads so they keep working if the guest hangs.
#pragma once
#include <string>

namespace gta {
struct Runtime;
bool devserver_enabled();
void devserver_start(Runtime& rt, const std::string& socket_path);
void devserver_tick(Runtime& rt);      // Runtime::run loop, between slices (blocks here while paused)
void devserver_present(Runtime& rt);   // D3D9 Present, before the frame is shown (backbuffer complete)
}  // namespace gta
