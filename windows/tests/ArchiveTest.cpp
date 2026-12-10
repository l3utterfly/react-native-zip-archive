#include "../cpp/ArchiveEngine.h"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

std::string utf8(const wchar_t *text) {
  const int length = static_cast<int>(wcslen(text));
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
  std::string result(size, 0);
  WideCharToMultiByte(CP_UTF8, 0, text, length, result.data(), size, nullptr, nullptr);
  return result;
}
// Manifest lines: path<TAB>name<TAB>recursive(0|1)<TAB>suffixes, with "-" for a null path or
// null suffixes, and suffixes otherwise separated by ','. The file is UTF-8.
std::vector<layla::archive::Source> readSources(const std::wstring &manifest) {
  std::ifstream input{std::filesystem::path(manifest), std::ios::binary};
  if (!input) throw std::runtime_error("Cannot read manifest");
  std::vector<layla::archive::Source> sources;
  for (std::string line; std::getline(input, line);) {
    if (!line.empty() && line.back() == '') line.pop_back();
    if (line.empty()) continue;
    std::vector<std::string> fields;
    std::stringstream stream(line);
    for (std::string field; std::getline(stream, field, '	');) fields.push_back(field);
    if (fields.size() == 3) fields.emplace_back();
    if (fields.size() != 4) throw std::runtime_error("Bad manifest line: " + line);
    layla::archive::Source source{std::nullopt, fields[1], fields[2] == "1", std::nullopt};
    if (fields[0] != "-") source.path = fields[0];
    if (fields[3] != "-") {
      source.suffixes.emplace();
      std::stringstream suffixes(fields[3]);
      for (std::string suffix; std::getline(suffixes, suffix, ',');) source.suffixes->push_back(suffix);
    }
    sources.push_back(std::move(source));
  }
  return sources;
}
int wmain(int argc, wchar_t **argv) {
  try {
    if (argc < 4) throw std::runtime_error("Usage: zip-archive-test zip|unzip|cancel|cancelzip|sources source target [level]");
    double previous = -1;
    int events = 0;
    bool scanned = false, wasScanning = true;
    uint64_t scanCount = 0;
    std::set<std::string> named;
    const auto mode = utf8(argv[1]);
    auto progress = [&](const layla::archive::Update &update) {
      const double value = update.fraction;
      if (value < previous || value < 0 || value > 1) throw std::runtime_error("Invalid progress");
      // Scanning comes first, reports no fraction and counts entries up; it never resumes.
      if (update.scanning) {
        if (!wasScanning) throw std::runtime_error("Scanning after writing started");
        if (value != 0 || update.entries < scanCount) throw std::runtime_error("Invalid scanning progress");
        scanned = true; scanCount = update.entries;
      } else if (wasScanning) {
        wasScanning = false;
        if (update.entries != scanCount) throw std::runtime_error("Entry count changed after scanning");
      }
      if (!update.entry.empty()) named.emplace(update.entry);
      if ((mode == "cancel" || mode == "cancelzip") && value > 0) throw std::runtime_error("Cancelled");
      if (value != previous) ++events;
      previous = value;
    };
    if (mode == "zip" || mode == "cancelzip") layla::archive::zipFolder(utf8(argv[2]), utf8(argv[3]), argc > 4 ? std::stoi(utf8(argv[4])) : -1, progress);
    else if (mode == "sources") layla::archive::zipSources(readSources(argv[2]), utf8(argv[3]), argc > 4 ? std::stoi(utf8(argv[4])) : -1, progress);
    else layla::archive::unzip(utf8(argv[2]), utf8(argv[3]), "UTF-8", progress);
    if (previous != 1 || events < 2) throw std::runtime_error("Missing start/completion progress");
    if (!scanned) throw std::runtime_error("No scanning progress");
    std::cout << "OK progress_events=" << events << " scanned=" << scanCount << " named=" << named.size() << '\n';
    for (const auto &name : named) std::cout << "ENTRY " << name << '\n';
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
