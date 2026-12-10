#include "pch.h"
#include "ZipArchiveWindows.h"
#include "../cpp/ArchiveEngine.h"
#include <ReactContext.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace winrt::ZipArchiveWindows {
struct ArchiveQueue {
  std::shared_ptr<std::atomic<bool>> alive{std::make_shared<std::atomic<bool>>(true)};
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<std::function<void()>> jobs;
  std::thread worker;
  ArchiveQueue() : worker([this] {
    for (;;) {
      std::function<void()> job;
      {
        std::unique_lock lock(mutex);
        ready.wait(lock, [this] { return !*alive || !jobs.empty(); });
        if (!*alive) return;
        job = std::move(jobs.front()); jobs.pop_front();
      }
      job();
    }
  }) {}
  ~ArchiveQueue() {
    *alive = false;
    { std::lock_guard lock(mutex); jobs.clear(); }
    ready.notify_one();
    // Engine checks cancellation every I/O chunk; never waits for JS/UI callbacks.
    worker.join();
  }
  void push(std::function<void()> job) {
    { std::lock_guard lock(mutex); jobs.push_back(std::move(job)); }
    ready.notify_one();
  }
};

namespace {
template<class T> void unsupported(React::ReactPromise<T> &promise) noexcept {
  promise.Reject(React::ReactError{"ERR_UNSUPPORTED", "This ZIP API is not supported on Windows"});
}
void run(ArchiveQueue &queue, React::ReactContext context, std::string eventPath, std::string resultPath,
         React::ReactPromise<std::string> promise, std::function<void(const layla::archive::Progress &)> operation) {
  auto alive = queue.alive;
  auto completion = std::make_shared<React::ReactPromise<std::string>>(std::move(promise));
  queue.push([alive, context, eventPath = std::move(eventPath), resultPath = std::move(resultPath), completion,
              operation = std::move(operation)] {
    // The engine reports every chunk and every scanned entry (tens of thousands for a node_modules
    // backup); JS hears at most one event per 100 ms, plus the switch from scanning and the end.
    auto lastTime = std::chrono::steady_clock::time_point{};
    bool emitted = false, lastScanning = false, finished = false;
    auto progress = [&](const layla::archive::Update &update) {
      if (!*alive) throw std::runtime_error("ZIP operation cancelled during reload");
      const auto now = std::chrono::steady_clock::now();
      const bool final = update.fraction >= 1 && !update.scanning;
      if (finished || (emitted && update.scanning == lastScanning && !final &&
                       now - lastTime < std::chrono::milliseconds(100)))
        return;
      lastTime = now; emitted = true; lastScanning = update.scanning; finished = final;
      if (auto invoker = context.CallInvoker()) {
        invoker->invokeAsync([context, alive, eventPath, value = update.fraction, entry = std::string(update.entry),
                              scanning = update.scanning, entries = static_cast<double>(update.entries)](
                                 facebook::jsi::Runtime &) {
          if (!*alive) return;
          // filePath keeps upstream's meaning on Windows (the archive); archive is the same on every platform.
          context.EmitJSEvent(L"RCTDeviceEventEmitter", L"zipArchiveProgressEvent",
                             React::JSValueObject{{"progress", value}, {"filePath", eventPath}, {"archive", eventPath},
                                                  {"entry", entry}, {"scanning", scanning}, {"entries", entries}});
        });
      }
    };
    try {
      operation(progress);
      if (auto invoker = context.CallInvoker()) {
        invoker->invokeAsync([alive, completion, resultPath](facebook::jsi::Runtime &) {
          if (*alive) completion->Resolve(resultPath);
        });
      }
    } catch (const std::exception &error) {
      std::string message = error.what();
      if (auto invoker = context.CallInvoker()) {
        invoker->invokeAsync([alive, completion, message](facebook::jsi::Runtime &) {
          if (*alive) completion->Reject(React::ReactError{
              message.starts_with("ERR_UNSUPPORTED:") ? "ERR_UNSUPPORTED" : "RNZipArchiveError", message});
        });
      }
    }
  });
}
}

ZipArchiveWindows::ZipArchiveWindows() : m_queue(std::make_unique<ArchiveQueue>()) {}
ZipArchiveWindows::~ZipArchiveWindows() = default;
void ZipArchiveWindows::Initialize(React::ReactContext const &context) noexcept { m_context = context; }
void ZipArchiveWindows::unzip(std::string source, std::string target, std::string charset,
                             React::ReactPromise<std::string> promise) noexcept {
  run(*m_queue, m_context, source, target, std::move(promise), [source, target, charset](const auto &progress) {
    layla::archive::unzip(source, target, charset, progress);
  });
}
void ZipArchiveWindows::zipFolder(std::string source, std::string target, double level,
                                 React::ReactPromise<std::string> promise) noexcept {
  if (!std::isfinite(level) || level < -1 || level > 9 || std::floor(level) != level) {
    promise.Reject(React::ReactError{"RNZipArchiveError", "Compression level must be -1 or 0..9"});
    return;
  }
  run(*m_queue, m_context, target, target, std::move(promise), [source, target, level](const auto &progress) {
    layla::archive::zipFolder(source, target, static_cast<int>(level), progress);
  });
}
void ZipArchiveWindows::zipSources(React::JSValueArray sources, std::string target, double level,
                                  React::ReactPromise<std::string> promise) noexcept {
  if (!std::isfinite(level) || level < -1 || level > 9 || std::floor(level) != level) {
    promise.Reject(React::ReactError{"RNZipArchiveError", "Compression level must be -1 or 0..9"});
    return;
  }
  std::vector<layla::archive::Source> parsed;
  for (const auto &value : sources) {
    const auto *object = value.TryGetObject();
    const auto *name = object ? value.TryGetObjectProperty("name") : nullptr;
    const auto *path = object ? value.TryGetObjectProperty("path") : nullptr;
    const auto *recursive = object ? value.TryGetObjectProperty("recursive") : nullptr;
    const auto *suffixes = object ? value.TryGetObjectProperty("suffixes") : nullptr;
    if (!name || !name->TryGetString() || !path || (!path->IsNull() && !path->TryGetString()) || !recursive ||
        !recursive->TryGetBoolean() || !suffixes || (!suffixes->IsNull() && !suffixes->TryGetArray())) {
      promise.Reject(React::ReactError{"RNZipArchiveError",
                                       "Each ZIP source needs name, path (string|null), recursive and suffixes (string[]|null)"});
      return;
    }
    layla::archive::Source source{std::nullopt, *name->TryGetString(), *recursive->TryGetBoolean(), std::nullopt};
    if (!path->IsNull()) source.path = *path->TryGetString();
    if (!suffixes->IsNull()) {
      source.suffixes.emplace();
      for (const auto &suffix : *suffixes->TryGetArray()) {
        if (!suffix.TryGetString()) {
          promise.Reject(React::ReactError{"RNZipArchiveError", "ZIP source suffixes must be strings"});
          return;
        }
        source.suffixes->push_back(*suffix.TryGetString());
      }
    }
    parsed.push_back(std::move(source));
  }
  run(*m_queue, m_context, target, target, std::move(promise), [parsed = std::move(parsed), target, level](const auto &progress) {
    layla::archive::zipSources(parsed, target, static_cast<int>(level), progress);
  });
}
void ZipArchiveWindows::zipFiles(std::vector<std::string>, std::string, double, React::ReactPromise<std::string> p) noexcept { unsupported(p); }
void ZipArchiveWindows::unzipAssets(std::string, std::string, React::ReactPromise<std::string> p) noexcept { unsupported(p); }
void ZipArchiveWindows::unzipWithPassword(std::string, std::string, std::string, React::ReactPromise<std::string> p) noexcept { unsupported(p); }
void ZipArchiveWindows::zipFolderWithPassword(std::string, std::string, std::string, std::string, double, React::ReactPromise<std::string> p) noexcept { unsupported(p); }
void ZipArchiveWindows::zipFilesWithPassword(std::vector<std::string>, std::string, std::string, std::string, double, React::ReactPromise<std::string> p) noexcept { unsupported(p); }
void ZipArchiveWindows::isPasswordProtected(std::string, React::ReactPromise<bool> p) noexcept { unsupported(p); }
void ZipArchiveWindows::getUncompressedSize(std::string, std::string, React::ReactPromise<double> p) noexcept { unsupported(p); }
}
