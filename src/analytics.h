#pragma once
#include <string>

namespace gta {
// Anonymous usage stats (PostHog). Fire-and-forget; every failure is swallowed. Disabled with SAIF_NO_ANALYTICS=1.
void analytics_start(const std::string& support_dir);   // sends app_start (async), call at process start
void analytics_game_started();                           // marks the moment the game (not just the launcher) begins
void analytics_close(const char* reason, int exit_code); // sends app_close (waits <=1.5 s); idempotent
}
