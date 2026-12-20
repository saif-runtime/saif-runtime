#pragma once
#include <string>
#include <vector>
#include <unordered_map>

namespace gta {

// Maps guest (Windows-style) paths onto the host.
//  - "C:\GTA\..." (the fake install root) is the read-only game dir, looked up case-insensitively
//  - everything the guest writes lands in the overlay (save_dir/overlay/...), never in the game dir
//  - overlay entries shadow game files, so a modified-then-saved file is read back from the overlay
class Vfs {
 public:
  Vfs(std::string game_dir, std::string save_dir);
  static constexpr const char* kRoot = "C:\\GTA";

  std::string cwd = "C:\\GTA";                                // guest cwd (Windows form)
  std::string normalize(const std::string& guest_path) const;  // absolute, '/' separators, no drive
  // Resolve for reading. Returns "" if the file does not exist.
  std::string resolve_read(const std::string& guest_path);
  // Resolve for writing/creating; copies the game file into the overlay first when keep_existing.
  std::string resolve_write(const std::string& guest_path, bool keep_existing);
  bool is_dir(const std::string& guest_path);
  std::string overlay_path(const std::string& norm) const { return overlay_ + norm; }
  // Case-insensitive lookup of `norm` under `root`; "" if missing.
  std::string find_ci(const std::string& root, const std::string& rel);
  // Replace what a guest path reads as: `norm_lower` is the normalized path in lower case (e.g. "/gta/data/gta.dat"), `host_file` the content to serve.
  void add_override(const std::string& norm_lower, const std::string& host_file) { overrides_[norm_lower] = host_file; }
  std::string game_dir_;
  std::vector<std::string> extra_roots_;   // optional read-only dirs that also appear under C:\GTA, searched in order (the SA-MP client's data files)

 private:
  std::string overlay_;
  std::unordered_map<std::string, std::string> overrides_;
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> dircache_;
};

}  // namespace gta
