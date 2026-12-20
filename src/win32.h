#pragma once
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "guest.h"

namespace gta {

struct KObj {
  enum Type { File, Find, Event, Semaphore, Mutex, ThreadObj, Mapping, Std, Timer } type = File;
  int fd = -1;
  std::string path;
  bool manual = false, signaled = false;
  uint64_t due = 0, period = 0;    // Timer: absolute due time (Runtime::now_ms, 0 = not armed) and repeat period
  int32_t count = 0, max = 0;
  uint32_t owner = 0;
  int rec = 0;
  Thread* thread = nullptr;
  std::vector<std::string> names;  // Find: remaining entries (guest-form file names)
  size_t pos = 0;
  std::string find_dir;
};

struct W32 {
  std::map<uint32_t, KObj> handles;
  uint32_t next_handle = 0x100;
  uint32_t tls_next = 0;
  uint32_t cmdline = 0, env_a = 0, env_w = 0;
  std::map<std::string, std::string> registry;  // "hive\\key\\value" lowercase -> string value
  uint32_t new_handle(KObj o) { uint32_t h = next_handle; next_handle += 4; handles[h] = std::move(o); return h; }
  KObj* get(uint32_t h) { auto it = handles.find(h); return it == handles.end() ? nullptr : &it->second; }
};
W32& w32();

struct GuestModule {
  std::string name;         // lowercase, no extension
  std::string guest_path;   // what GetModuleFileName reports, e.g. C:\GTA\CLEO.asi
  uint32_t base = 0, size = 0, entry = 0;
  PeImage pe;
};
GuestModule* guest_module_find(const std::string& name);
GuestModule* guest_module_at(uint32_t base);
GuestModule* guest_module_at_address(uint32_t addr);   // the module whose image contains addr
std::vector<uint32_t> guest_module_bases();
uint32_t guest_proc(Runtime& rt, GuestModule& m, const std::string& name);   // export by name or "#ordinal"; 0 if missing
static constexpr uint32_t kTlsArrayOffset = 0xf40, kTlsSlots = 48;   // implicit-TLS pointer array inside the TEB page (fs:[0x2c]); the legacy Tls/Fls slots live at +0xe10
void tls_init_thread(Runtime& rt, uint32_t teb);   // new thread: set fs:[0x2c] and allocate its blocks for the TLS modules loaded so far
bool guest_dll_load(Runtime& rt, const std::string& path, std::string& err);
void guest_dlls_prestart(Runtime& rt, Thread& main);   // route the main thread through each DllMain before the exe entry

bool code_may_change();   // true once an injected DLL exists: it may patch the exe at any time, so the JIT must drop stale translations
std::string& guest_cmdline();
std::string& mod_dll_directory();   // SetDllDirectory: extra place LoadLibrary looks in (guest path, empty = none)
uint32_t mod_load_library(Runtime& rt, const std::string& guest_name);   // LoadLibrary of a file in the game dir: allowlisted mods only; 0 = not loaded
bool mods_setup(Runtime& rt, std::string& err);   // mods.cpp: load the allowlisted ASIs (CLEO)
bool mod_file_allowed(const std::string& host_path, const char** what = nullptr);   // SHA-256 allowlist
bool samp_enabled();
const char* shell_folder_dir(int csidl);   // the one nominal user profile ("player", same as the registry shell folders and the launcher) for every SHGetFolderPath/SHGetSpecialFolderPath variant
void samp_after_window_created(Runtime& rt);
bool samp_setup(Runtime& rt, std::string& err);

inline void set_err(Runtime& rt, uint32_t e) { rt.last_error() = e; }
std::string lower(const std::string& s);
uint32_t msvcrt_data(Runtime& rt, const std::string& name);   // msvcrt.cpp: guest address of a CRT data export (_iob, ...), 0 if it is not one

}  // namespace gta
