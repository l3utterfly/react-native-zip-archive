#pragma once
#include <functional>
#include <optional>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace layla::archive {
// What an operation is doing when it reports progress.
struct Update {
  // Share of the bytes written or extracted so far, 0..1. Stays 0 while scanning.
  double fraction;
  // '/'-separated name inside the archive of the entry being written or extracted; while
  // scanning, the entry just found. Empty when there is none. Only valid during the call.
  std::string_view entry;
  // True while the operation is still listing what it will do: walking the source folders
  // (zip) or reading and checking the archive's directory (unzip).
  bool scanning;
  // Entries found so far while scanning; the final count afterwards.
  uint64_t entries;
};
// Called between bounded I/O chunks and for every entry, also while scanning, so it must be
// cheap: throttle before doing anything costly with it. May throw to cancel.
using Progress = std::function<void(const Update &)>;
void zipFolder(const std::string &source, const std::string &target, int level, const Progress &progress);
void unzip(const std::string &source, const std::string &target, const std::string &charset,
           const Progress &progress);

// One input of zipSources, mirroring the patched react-native-zip-archive `ZipSource`.
struct Source {
  // File or directory to read. nullopt adds only an (empty) directory entry called `name`.
  std::optional<std::string> path;
  // '/'-separated path inside the archive. Empty places a directory's contents at the root.
  std::string name;
  // Directories only: false adds the top-level files and skips subdirectories.
  bool recursive;
  // Directories only: when set, keep only files whose names end with one of these.
  std::optional<std::vector<std::string>> suffixes;
};
// Streams every source straight into one archive, without staging copies. Parent
// directory entries are implied and de-duplicated; duplicate files fail. Symbolic links
// and junctions are followed (a directory link back to one of its ancestors fails).
void zipSources(const std::vector<Source> &sources, const std::string &target, int level,
                const Progress &progress);
}
