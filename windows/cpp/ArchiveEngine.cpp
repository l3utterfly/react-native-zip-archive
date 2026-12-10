#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include "ArchiveEngine.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>
#include "mz.h"
#include "mz_strm.h"
#include "mz_zip.h"
#include "mz_zip_rw.h"

namespace layla::archive {
namespace {
namespace fs = std::filesystem;
constexpr size_t Chunk = 256 * 1024;

[[noreturn]] void fail(const std::string &message) { throw std::runtime_error(message); }
void check(int32_t result, const char *action) {
  if (result != MZ_OK) fail(std::string(action) + " (ZIP error " + std::to_string(result) + ")");
}
std::string utf8(const fs::path &path) {
  const auto value = path.u8string();
  return {reinterpret_cast<const char *>(value.data()), value.size()};
}
fs::path fromUtf8(const std::string &value) {
  if (value.empty() || value.find('\0') != std::string::npos) fail("Empty or invalid path");
  int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
  if (!size) fail("Path is not valid UTF-8");
  std::wstring wide(size, 0);
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), wide.data(), size);
  return fs::path(wide);
}
fs::path absolute(const std::string &value) {
  auto path = fs::absolute(fromUtf8(value)).lexically_normal();
  path.make_preferred();
  auto wide = path.native();
  if (wide.starts_with(L"\\\\?\\")) return path;
  if (wide.starts_with(L"\\\\")) return fs::path(L"\\\\?\\UNC\\" + wide.substr(2));
  return fs::path(L"\\\\?\\" + wide);
}
// Never follow junctions/symlinks in archive inputs or extraction destinations.
void noReparse(const fs::path &path) {
  // std::filesystem treats the extended prefix as the root name; remove it for
  // ancestor enumeration so we stop at D:\\ or the UNC share, not at \\?\D:.
  auto normal = path.native();
  if (normal.starts_with(L"\\\\?\\UNC\\")) normal = L"\\\\" + normal.substr(8);
  else if (normal.starts_with(L"\\\\?\\")) normal = normal.substr(4);
  for (auto current = fs::path(normal); !current.empty() && current != current.root_path(); current = current.parent_path()) {
    DWORD attrs = GetFileAttributesW(absolute(utf8(current)).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
      const auto error = GetLastError();
      if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
        fail("Cannot inspect path (Windows error " + std::to_string(error) + ")");
    } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
      fail("Archive paths must not contain symbolic links or junctions");
    }
  }
}
void mkdir(const fs::path &path) {
  noReparse(path);
  fs::create_directories(path);
  noReparse(path);
}

// Error-message spelling of a path, without the extended-length prefix.
std::string display(const fs::path &path) {
  auto text = utf8(path);
  if (text.starts_with("\\\\?\\UNC\\")) return "\\\\" + text.substr(8);
  if (text.starts_with("\\\\?\\")) return text.substr(4);
  return text;
}
// True when `path` is `root` or lies beneath it (Windows casing rules).
bool inside(const fs::path &path, const fs::path &root) {
  const auto rootText = root.native() + (root.native().back() == L'\\' ? L"" : L"\\");
  return CompareStringOrdinal(path.c_str(), -1, root.c_str(), -1, TRUE) == CSTR_EQUAL ||
         (path.native().size() >= rootText.size() &&
          CompareStringOrdinal(path.c_str(), static_cast<int>(rootText.size()), rootText.c_str(),
                               static_cast<int>(rootText.size()), TRUE) == CSTR_EQUAL);
}

struct File {
  HANDLE handle{INVALID_HANDLE_VALUE};
  // `follow` opens what a symbolic link or junction points at instead of refusing it.
  File(const fs::path &path, bool write, bool follow = false) {
    handle = CreateFileW(path.c_str(), write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ, nullptr,
                        write ? CREATE_NEW : OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
    if (handle == INVALID_HANDLE_VALUE) fail("Cannot open file (Windows error " + std::to_string(GetLastError()) + ")");
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info) || (!follow && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))) {
      CloseHandle(handle); handle = INVALID_HANDLE_VALUE;
      fail("Cannot use reparse point or inspect file");
    }
  }
  File(const File &) = delete;
  ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
  void close() {
    auto closing = handle; handle = INVALID_HANDLE_VALUE;
    if (!CloseHandle(closing)) fail("Cannot close file");
  }
  DWORD read(void *data, DWORD length) {
    DWORD count{};
    if (!ReadFile(handle, data, length, &count, nullptr)) fail("Cannot read archive input");
    return count;
  }
  void write(const void *data, DWORD length) {
    DWORD count{};
    if (!WriteFile(handle, data, length, &count, nullptr) || count != length)
      fail("Cannot write extracted file (check available disk space)");
  }
};
// A file being written that is removed unless commit() is reached, so a failed or cancelled write
// leaves nothing behind. Normally a uniquely named sibling renamed over the destination at commit.
struct Temporary {
  fs::path path;
  bool inPlace = false;
  bool committed = false;
  // Writes a destination that does not exist yet directly (File opens it with CREATE_NEW, so it
  // cannot replace anything that appears meanwhile): one file creation instead of a create plus a
  // rename, which antivirus filters make expensive across tens of thousands of entries.
  struct InPlace {};
  Temporary(InPlace, const fs::path &destination) : path(destination), inPlace(true) {}
  explicit Temporary(const fs::path &directory) {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) fail("Cannot create temporary filename");
    wchar_t name[40]{};
    StringFromGUID2(guid, name, 40);
    path = directory / (std::wstring(L".layla-zip-") + name + L".tmp");
  }
  ~Temporary() { if (!committed) { std::error_code ignored; fs::remove(path, ignored); } }
  // The caller has checked `destination` for links (noReparse or Checked::noLinks).
  void commit(const fs::path &destination) {
    if (inPlace) { committed = true; return; }
    if (!MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
      fail("Cannot replace destination (Windows error " + std::to_string(GetLastError()) + ")");
    committed = true;
  }
};
struct Reader {
  void *handle{mz_zip_reader_create()};
  explicit Reader(const fs::path &source) {
    if (!handle) fail("Cannot allocate ZIP reader");
    // A damaged central directory must fail, not silently recover an incomplete backup.
    mz_zip_reader_set_recover(handle, 0);
    auto result = mz_zip_reader_open_file(handle, utf8(source).c_str());
    if (result != MZ_OK) { mz_zip_reader_delete(&handle); check(result, "Cannot open ZIP archive"); }
  }
  ~Reader() { mz_zip_reader_delete(&handle); }
};
struct Writer {
  void *handle{mz_zip_writer_create()};
  Writer(const fs::path &destination, int level) {
    if (!handle) fail("Cannot allocate ZIP writer");
    mz_zip_writer_set_compress_level(handle, static_cast<int16_t>(level));
    mz_zip_writer_set_zip_cd(handle, 0);
    auto result = mz_zip_writer_open_file(handle, utf8(destination).c_str(), 0, 0);
    if (result != MZ_OK) { mz_zip_writer_delete(&handle); check(result, "Cannot create ZIP archive"); }
  }
  ~Writer() { mz_zip_writer_delete(&handle); }
};
struct LessInsensitive {
  bool operator()(const std::wstring &a, const std::wstring &b) const {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
  }
};
bool isEmptyOrMissing(const fs::path &directory) {
  WIN32_FIND_DATAW data{};
  HANDLE find = FindFirstFileExW((directory / L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
  if (find == INVALID_HANDLE_VALUE) {
    const auto error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return true;
    fail("Cannot list " + display(directory) + " (Windows error " + std::to_string(error) + ")");
  }
  bool empty = true;
  do {
    const std::wstring_view name = data.cFileName;
    if (name != L"." && name != L"..") { empty = false; break; }
  } while (FindNextFileW(find, &data));
  FindClose(find);
  return empty;
}

// noReparse and mkdir for many paths under one root, inspecting each folder once instead of once per
// entry beneath it. A node_modules backup has tens of thousands of entries a dozen folders deep, and
// under an antivirus file-system filter every inspection costs far more than the write itself.
struct Checked {
  std::set<std::wstring, LessInsensitive> directories; // plain folders: exist, are not links
  std::set<std::wstring, LessInsensitive> missing;     // absent; only valid until something is created

  // `root` must have passed noReparse; every later path must lie at or beneath it.
  explicit Checked(const fs::path &root) {
    // The spelling parent_path() gives for (root / child): no trailing separator.
    const auto key = root.has_filename() ? root : root.parent_path();
    const auto attributes = GetFileAttributesW(key.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) directories.insert(key.native());
  }
  // Fails if `path` or one of its folders up to the root is a link; also if one of those folders is a file.
  void noLinks(const fs::path &path) {
    bool leaf = true;
    for (auto current = path; !directories.contains(current.native()) && !missing.contains(current.native());
         current = current.parent_path(), leaf = false) {
      if (current == current.parent_path()) fail("Path is outside the archive root: " + display(path));
      const DWORD attributes = GetFileAttributesW(current.c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
          fail("Cannot inspect path (Windows error " + std::to_string(error) + ")");
        missing.insert(current.native());
      } else if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        fail("Archive paths must not contain symbolic links or junctions");
      } else if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
        directories.insert(current.native());
      } else if (!leaf) {
        fail("Existing file conflicts with a ZIP directory: " + display(current));
      } // else an existing file at `path` itself, which extraction replaces
    }
  }
  bool isDirectory(const fs::path &path) const { return directories.contains(path.native()); }
  void mkdir(const fs::path &path) {
    if (directories.contains(path.native())) return;
    missing.clear(); // creating folders invalidates what was absent
    noLinks(path);
    fs::create_directories(path);
    missing.clear();
    noLinks(path);
    if (!directories.contains(path.native())) fail("Cannot create directory: " + display(path));
  }
};

// ZIP separators are '/', but treat '\\' as a separator too when validating Windows paths.
fs::path safeEntry(std::string name) {
  std::replace(name.begin(), name.end(), '\\', '/');
  if (name.empty() || name.front() == '/') fail("Absolute or empty ZIP entry");
  if (name.back() == '/') name.pop_back();
  fs::path result;
  size_t start = 0;
  do {
    const auto end = name.find('/', start);
    const auto part = name.substr(start, end == std::string::npos ? end : end - start);
    if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ' ||
        part.find_first_of("<>:\"|?*") != std::string::npos ||
        std::any_of(part.begin(), part.end(), [](unsigned char c) { return c < 32; }))
      fail("Unsafe ZIP entry: " + name);
    const auto component = fromUtf8(part);
    auto stem = component.native().substr(0, component.native().find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    for (auto &c : stem) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        ((stem.starts_with(L"COM") || stem.starts_with(L"LPT")) && stem.size() == 4 &&
         (std::wstring(L"123456789\u00b9\u00b2\u00b3").find(stem[3]) != std::wstring::npos)))
      fail("Reserved Windows filename in ZIP: " + name);
    result /= component;
    if (end == std::string::npos) break;
    start = end + 1;
  } while (true);
  return result;
}
struct Entry { std::string name; fs::path relative; bool directory; uint64_t size; };
void addSize(uint64_t &total, uint64_t size) {
  if (size > std::numeric_limits<uint64_t>::max() - total) fail("ZIP size overflow");
  total += size;
}
double fraction(uint64_t done, uint64_t total) {
  return total ? std::min(0.999, static_cast<double>(done) / static_cast<double>(total)) : 0;
}

// One entry to write: its '/'-separated archive name and, for files, where to read it.
struct Item { std::string name; fs::path source; bool directory; uint64_t size; };

// Writes `items` to a temporary sibling of `destination`, then replaces it.
void writeArchive(const std::vector<Item> &items, uint64_t total, const fs::path &destination, int level,
                  bool followLinks, const Progress &progress) {
  mkdir(destination.parent_path());
  Temporary temporary(destination.parent_path());
  {
    Writer writer(temporary.path, level);
    std::vector<char> buffer(Chunk);
    uint64_t done = 0;
    for (const auto &item : items) {
      progress({fraction(done, total), item.name, false, items.size()});
      const std::string name = item.name + (item.directory ? "/" : "");
      mz_zip_file info{};
      info.filename = name.c_str();
      info.flag = MZ_ZIP_FLAG_UTF8;
      info.compression_method = item.directory || level == 0 ? MZ_COMPRESS_METHOD_STORE : MZ_COMPRESS_METHOD_DEFLATE;
      info.uncompressed_size = static_cast<int64_t>(item.size);
      info.external_fa = item.directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
      info.version_madeby = (MZ_HOST_SYSTEM_WINDOWS_NTFS << 8) | 63;
      info.modified_date = std::time(nullptr);
      check(mz_zip_writer_entry_open(writer.handle, &info), "Cannot create ZIP entry");
      if (!item.directory) {
        if (!followLinks) noReparse(item.source);
        File input(item.source, false, followLinks);
        uint64_t size = 0;
        for (DWORD count; (count = input.read(buffer.data(), static_cast<DWORD>(buffer.size()))) != 0;) {
          const auto written = mz_zip_writer_entry_write(writer.handle, buffer.data(), count);
          if (written != static_cast<int32_t>(count)) fail("Cannot write ZIP entry");
          size += count; done += count;
          progress({fraction(done, total), item.name, false, items.size()});
        }
        if (size != item.size) fail("Source changed while creating ZIP archive: " + display(item.source));
      }
      check(mz_zip_writer_entry_close(writer.handle), "Cannot finish ZIP entry");
    }
    check(mz_zip_writer_close(writer.handle), "Cannot finish ZIP archive");
  }
  noReparse(destination);
  temporary.commit(destination);
  progress({1, {}, false, items.size()});
}

struct FileId {
  DWORD volume;
  uint64_t index;
  bool operator==(const FileId &other) const { return volume == other.volume && index == other.index; }
};
struct Found { bool exists; bool directory; uint64_t size; FileId id; };
// Inspects what `path` names, following symbolic links and junctions.
Found inspect(const fs::path &path) {
  HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const auto error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {false, false, 0, {}};
    fail("Cannot inspect " + display(path) + " (Windows error " + std::to_string(error) + ")");
  }
  BY_HANDLE_FILE_INFORMATION info{};
  const bool ok = GetFileInformationByHandle(handle, &info);
  const auto error = GetLastError();
  CloseHandle(handle);
  if (!ok) fail("Cannot inspect " + display(path) + " (Windows error " + std::to_string(error) + ")");
  return {true, (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
          (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow,
          {info.dwVolumeSerialNumber, (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow}};
}

// Collects the entries of zipSources. Uses one FindFirstFileEx pass per directory and opens
// only links, so large trees such as node_modules cost little more than the enumeration.
struct Planner {
  const Progress &progress;
  fs::path destination;
  std::vector<Item> items;
  std::map<std::wstring, bool, LessInsensitive> names; // name -> is directory
  uint64_t total = 0;
  struct Ancestor { fs::path path; std::optional<FileId> id; };

  void addDirectory(const std::string &name) {
    if (name.empty()) return;
    const auto key = fromUtf8(name).native();
    if (const auto found = names.find(key); found != names.end()) {
      if (!found->second) fail("ZIP entry is both a file and a directory: " + name);
      return;
    }
    addParents(name);
    names.emplace(key, true);
    items.push_back({name, {}, true, 0});
    progress({0, name, true, items.size()});
  }
  void addParents(const std::string &name) {
    for (auto slash = name.find('/'); slash != std::string::npos; slash = name.find('/', slash + 1))
      addDirectory(name.substr(0, slash));
  }
  void addFile(const std::string &name, const fs::path &source, uint64_t size) {
    addParents(name);
    // Case-insensitive, like extraction on Windows: refuse an archive that could not be restored.
    if (!names.emplace(fromUtf8(name).native(), false).second) fail("Duplicate ZIP entry: " + name);
    addSize(total, size);
    items.push_back({name, source, false, size});
    progress({0, name, true, items.size()});
  }
  static bool matches(const Source &source, const std::string &name) {
    if (!source.suffixes) return true;
    return std::any_of(source.suffixes->begin(), source.suffixes->end(),
                       [&](const std::string &suffix) { return name.ends_with(suffix); });
  }
  void walk(const fs::path &directory, const std::string &prefix, const Source &source, std::vector<Ancestor> &ancestors) {
    progress({0, prefix, true, items.size()});
    if (inside(destination, directory)) fail("ZIP destination must be outside the source folder");
    struct Child { std::wstring name; DWORD attributes; uint64_t size; };
    std::vector<Child> children;
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileExW((directory / L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                   FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE)
      fail("Cannot list " + display(directory) + " (Windows error " + std::to_string(GetLastError()) + ")");
    do {
      const std::wstring name = data.cFileName;
      if (name == L"." || name == L"..") continue;
      children.push_back({name, data.dwFileAttributes,
                          (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow});
    } while (FindNextFileW(find, &data));
    const auto error = GetLastError();
    FindClose(find);
    if (error != ERROR_NO_MORE_FILES)
      fail("Cannot list " + display(directory) + " (Windows error " + std::to_string(error) + ")");
    for (const auto &child : children) {
      const auto name = utf8(fs::path(child.name));
      safeEntry(name);
      const auto entry = prefix.empty() ? name : prefix + "/" + name;
      const auto path = directory / child.name;
      bool isDirectory = (child.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      uint64_t size = child.size;
      std::optional<FileId> link;
      if (child.attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        const auto target = inspect(path);
        if (!target.exists) fail("Broken link in ZIP source: " + display(path));
        isDirectory = target.directory;
        size = target.size;
        link = target.id;
      }
      if (isDirectory) {
        if (!source.recursive) continue;
        if (link) {
          for (auto &ancestor : ancestors) {
            if (!ancestor.id) ancestor.id = inspect(ancestor.path).id;
            if (*ancestor.id == *link) fail("Link loop in ZIP source: " + display(path));
          }
        }
        addDirectory(entry);
        ancestors.push_back({path, link});
        walk(path, entry, source, ancestors);
        ancestors.pop_back();
      } else if (matches(source, name)) {
        addFile(entry, path, size);
      }
    }
  }
};
}

void zipFolder(const std::string &source, const std::string &target, int level, const Progress &progress) {
  if (level < -1 || level > 9) fail("Compression level must be -1 or 0..9");
  const auto root = absolute(source), destination = absolute(target);
  noReparse(root); noReparse(destination);
  if (!fs::is_directory(root)) fail("ZIP source must be a directory");
  // Refuse an output within the source tree (including different Windows casing).
  if (inside(destination, root)) fail("ZIP destination must be outside the source folder");
  std::vector<Item> items;
  uint64_t total = 0;
  progress({0, {}, true, 0});
  for (const auto &item : fs::recursive_directory_iterator(root)) {
    noReparse(item.path());
    const bool directory = item.is_directory();
    if (!directory && !item.is_regular_file()) fail("Unsupported source file type");
    auto name = utf8(item.path().lexically_relative(root));
    safeEntry(name);
    std::replace(name.begin(), name.end(), '\\', '/');
    auto size = directory ? 0 : item.file_size();
    addSize(total, size);
    items.push_back({name, item.path(), directory, size});
    progress({0, items.back().name, true, items.size()});
  }
  writeArchive(items, total, destination, level, false, progress);
}

void zipSources(const std::vector<Source> &sources, const std::string &target, int level, const Progress &progress) {
  if (level < -1 || level > 9) fail("Compression level must be -1 or 0..9");
  const auto destination = absolute(target);
  noReparse(destination);
  Planner planner{progress, destination};
  progress({0, {}, true, 0});
  for (const auto &source : sources) {
    if (!source.name.empty()) {
      if (source.name.front() == '/' || source.name.back() == '/' || source.name.find('\\') != std::string::npos)
        fail("Invalid ZIP entry name: " + source.name);
      safeEntry(source.name);
    }
    if (!source.path) {
      if (source.name.empty()) fail("An empty ZIP directory needs a name");
      planner.addDirectory(source.name);
      continue;
    }
    const auto path = absolute(*source.path);
    const auto found = inspect(path);
    if (!found.exists) fail("ZIP source does not exist: " + *source.path);
    if (found.directory) {
      planner.addDirectory(source.name);
      std::vector<Planner::Ancestor> ancestors{{path, found.id}};
      planner.walk(path, source.name, source, ancestors);
    } else {
      if (source.name.empty()) fail("A ZIP file source needs a name");
      if (inside(destination, path)) fail("ZIP destination must not be one of its sources");
      planner.addFile(source.name, path, found.size);
    }
  }
  writeArchive(planner.items, planner.total, destination, level, true, progress);
}

void unzip(const std::string &source, const std::string &target, const std::string &charset, const Progress &progress) {
  if (charset != "UTF-8" && charset != "utf-8" && charset != "UTF8") fail("ERR_UNSUPPORTED: Only UTF-8 ZIP filenames are supported");
  const auto archive = absolute(source), root = absolute(target);
  noReparse(archive); noReparse(root);
  Reader reader(archive);
  std::vector<Entry> entries;
  std::map<std::wstring, bool, LessInsensitive> paths;
  uint64_t total = 0, done = 0;
  // Into a new or empty folder (a backup restore) nothing on disk can conflict with an entry or be a
  // link, so the planning pass skips the disk; merging into a populated folder checks each path.
  const bool fresh = isEmptyOrMissing(root);
  Checked checked(root);
  progress({0, {}, true, 0});
  auto status = mz_zip_reader_goto_first_entry(reader.handle);
  for (; status == MZ_OK; status = mz_zip_reader_goto_next_entry(reader.handle)) {
    mz_zip_file *info{};
    check(mz_zip_reader_entry_get_info(reader.handle, &info), "Cannot read ZIP directory");
    if (info->flag & MZ_ZIP_FLAG_ENCRYPTED) fail("ERR_UNSUPPORTED: Password-protected ZIP archives are not supported");
    if (info->compression_method != MZ_COMPRESS_METHOD_STORE && info->compression_method != MZ_COMPRESS_METHOD_DEFLATE)
      fail("ERR_UNSUPPORTED: ZIP compression method is not supported");
    void *zip{};
    check(mz_zip_reader_get_zip_handle(reader.handle, &zip), "Cannot inspect ZIP entry");
    if (mz_zip_entry_is_symlink(zip) == MZ_OK || (info->linkname && *info->linkname)) fail("Symbolic links in ZIP archives are not supported");
    if (info->uncompressed_size < 0 || !info->filename || std::strlen(info->filename) != info->filename_size)
      fail("Invalid ZIP entry metadata");
    const auto relative = safeEntry(info->filename);
    const bool directory = mz_zip_reader_entry_is_dir(reader.handle) == MZ_OK;
    if (!paths.emplace(relative.native(), directory).second) fail("Duplicate or case-colliding ZIP entry");
    const auto output = root / relative;
    if (CompareStringOrdinal(output.c_str(), -1, archive.c_str(), -1, TRUE) == CSTR_EQUAL)
      fail("ZIP entry would overwrite its own archive");
    if (!fresh) {
      // Also fails when one of the entry's folders is an existing file.
      checked.noLinks(output);
      const bool existing = !checked.missing.contains(output.native());
      if (existing && checked.isDirectory(output) != directory) fail("ZIP entry conflicts with an existing file or directory");
    }
    auto size = static_cast<uint64_t>(info->uncompressed_size);
    addSize(total, size);
    entries.push_back({info->filename, relative, directory, size});
    progress({0, entries.back().name, true, entries.size()});
  }
  if (status != MZ_END_OF_LIST) check(status, "Cannot read ZIP directory");
  for (const auto &entry : entries) {
    for (auto parent = entry.relative.parent_path(); !parent.empty(); parent = parent.parent_path()) {
      const auto found = paths.find(parent.native());
      if (found != paths.end() && !found->second) fail("ZIP file conflicts with a parent directory");
    }
  }
  mkdir(root);
  checked = Checked(root);
  status = mz_zip_reader_goto_first_entry(reader.handle);
  std::vector<char> buffer(Chunk);
  for (const auto &entry : entries) {
    check(status, "Cannot locate ZIP entry");
    const auto destination = root / entry.relative;
    progress({fraction(done, total), entry.name, false, entries.size()});
    if (entry.directory) {
      checked.mkdir(destination);
    } else {
      checked.mkdir(destination.parent_path());
      checked.noLinks(destination);
      const bool replacing = !checked.missing.contains(destination.native());
      Temporary temporary = replacing ? Temporary(destination.parent_path()) : Temporary(Temporary::InPlace{}, destination);
      File output(temporary.path, true);
      check(mz_zip_reader_entry_open(reader.handle), "Cannot open ZIP entry");
      uint64_t size = 0;
      for (;;) {
        const auto count = mz_zip_reader_entry_read(reader.handle, buffer.data(), static_cast<int32_t>(buffer.size()));
        if (count < 0) check(count, "Cannot decompress ZIP entry");
        if (!count) break;
        size += count;
        if (size > entry.size) fail("ZIP entry exceeds its declared size");
        output.write(buffer.data(), count);
        done += count;
        progress({fraction(done, total), entry.name, false, entries.size()});
      }
      check(mz_zip_reader_entry_close(reader.handle), "ZIP entry failed CRC validation");
      if (size != entry.size) fail("ZIP entry is truncated");
      output.close();
      if (replacing) checked.noLinks(destination);
      temporary.commit(destination);
    }
    status = mz_zip_reader_goto_next_entry(reader.handle);
  }
  if (status != MZ_END_OF_LIST) check(status, "Cannot finish ZIP extraction");
  check(mz_zip_reader_close(reader.handle), "Cannot close ZIP archive");
  progress({1, {}, false, entries.size()});
}
}
