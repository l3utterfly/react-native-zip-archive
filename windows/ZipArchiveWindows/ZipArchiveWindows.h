#pragma once
#include "NativeModules.h"
#include <memory>
#include <string>
#include <vector>

namespace winrt::ZipArchiveWindows {
namespace React = Microsoft::ReactNative;
struct ArchiveQueue;

// Implements the installed react-native-zip-archive 9.0.2 native contract directly.
REACT_MODULE(ZipArchiveWindows, L"RNZipArchive")
struct ZipArchiveWindows {
  ZipArchiveWindows();
  ~ZipArchiveWindows();
  REACT_INIT(Initialize)
  void Initialize(React::ReactContext const &context) noexcept;
  REACT_METHOD(unzip)
  void unzip(std::string source, std::string target, std::string charset, React::ReactPromise<std::string> promise) noexcept;
  REACT_METHOD(zipFolder)
  void zipFolder(std::string source, std::string target, double level, React::ReactPromise<std::string> promise) noexcept;
  // Layla extension (shared with the react-native-zip-archive fork): zip several sources without staging.
  REACT_METHOD(zipSources)
  void zipSources(React::JSValueArray sources, std::string target, double level, React::ReactPromise<std::string> promise) noexcept;
  REACT_METHOD(addListener)
  void addListener(std::string) noexcept {}
  REACT_METHOD(removeListeners)
  void removeListeners(double) noexcept {}

  REACT_METHOD(zipFiles)
  void zipFiles(std::vector<std::string>, std::string, double, React::ReactPromise<std::string> promise) noexcept;
  REACT_METHOD(unzipAssets)
  void unzipAssets(std::string, std::string, React::ReactPromise<std::string> promise) noexcept;
  REACT_METHOD(unzipWithPassword)
  void unzipWithPassword(std::string, std::string, std::string, React::ReactPromise<std::string> promise) noexcept;
  REACT_METHOD(zipFolderWithPassword)
  void zipFolderWithPassword(std::string, std::string, std::string, std::string, double, React::ReactPromise<std::string> promise) noexcept;
  REACT_METHOD(zipFilesWithPassword)
  void zipFilesWithPassword(std::vector<std::string>, std::string, std::string, std::string, double, React::ReactPromise<std::string> promise) noexcept;
  REACT_METHOD(isPasswordProtected)
  void isPasswordProtected(std::string, React::ReactPromise<bool> promise) noexcept;
  REACT_METHOD(getUncompressedSize)
  void getUncompressedSize(std::string, std::string, React::ReactPromise<double> promise) noexcept;
private:
  React::ReactContext m_context{nullptr};
  std::unique_ptr<ArchiveQueue> m_queue;
};
}
