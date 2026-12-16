/**
 * @file src/velvet_clipboard.cpp
 * @brief Windows session-scoped host clipboard monitor for Velvet Clipboard Sync v1.
 */

// local includes
#include "velvet_clipboard.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

// local includes
#include "logging.h"
#include "platform/common.h"
#include "utility.h"

#ifdef _WIN32
  #include <Windows.h>
  #include "platform/windows/misc.h"
#endif

using namespace std::literals;

namespace velvet_clipboard {

#ifdef _WIN32
  namespace {

    /**
     * @brief Identify clipboard entries installed by a client paste request.
     */
    UINT client_text_format() {
      static const UINT format = RegisterClipboardFormatW(L"Velvet Client Clipboard Text");
      return format;
    }

    /**
     * @brief Allocate a movable data block that can be transferred to the Windows clipboard.
     * @param data Bytes to copy.
     * @param size Number of bytes to copy.
     * @return Clipboard data handle, or null if allocation failed.
     */
    HGLOBAL make_clipboard_data(const void *data, std::size_t size) {
      const HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, size);
      if (!handle) {
        return nullptr;
      }
      void *memory = GlobalLock(handle);
      if (!memory) {
        GlobalFree(handle);
        return nullptr;
      }
      std::memcpy(memory, data, size);
      GlobalUnlock(handle);
      return handle;
    }

    enum class read_status_e {
      unavailable_transient,
      no_text,
      ok,
    };

    read_status_e read_windows_clipboard_utf8(std::shared_ptr<const clipboard_snapshot_t> &out_snap) {
      if (!OpenClipboard(nullptr)) {
        return read_status_e::unavailable_transient;
      }
      auto close_guard = util::fail_guard([]() {
        CloseClipboard();
      });

      // A client paste should never be sent back through host clipboard synchronization.
      const UINT source_format = client_text_format();
      if ((source_format != 0 && IsClipboardFormatAvailable(source_format)) || !IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        return read_status_e::no_text;
      }

      HANDLE hdata = GetClipboardData(CF_UNICODETEXT);
      if (!hdata) {
        return read_status_e::no_text;
      }

      const auto *wstr = static_cast<LPCWSTR>(GlobalLock(hdata));
      if (!wstr) {
        return read_status_e::unavailable_transient;
      }
      auto unlock_guard = util::fail_guard([hdata]() {
        GlobalUnlock(hdata);
      });

      const std::size_t wlen_raw = std::char_traits<wchar_t>::length(wstr);
      if (wlen_raw == 0) {
        return read_status_e::no_text;
      }

      const int wlen = static_cast<int>(std::min<std::size_t>(wlen_raw, 65536u));
      const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, nullptr, 0, nullptr, nullptr);
      if (needed <= 0) {
        return read_status_e::no_text;
      }

      std::string utf8(static_cast<std::size_t>(needed), '\0');
      const int written = WideCharToMultiByte(CP_UTF8, 0, wstr, wlen, utf8.data(), needed, nullptr, nullptr);
      if (written <= 0) {
        return read_status_e::no_text;
      }
      utf8.resize(static_cast<std::size_t>(written));

      auto snap = std::make_shared<clipboard_snapshot_t>();
      snap->utf8_text = truncate_utf8_to_limit(utf8, max_text_bytes, snap->truncated);
      if (snap->utf8_text.empty()) {
        return read_status_e::no_text;
      }

      out_snap = std::move(snap);
      return read_status_e::ok;
    }

    class clipboard_monitor_t {
    public:
      ~clipboard_monitor_t() {
        shutdown();
      }

      void acquire() {
        std::lock_guard lifecycle_lk(lifecycle_mutex_);
        std::unique_lock lk(mutex_);
        ++active_sessions_;
        if (!worker_.joinable()) {
          worker_stop_ = false;
          worker_ = std::thread([this]() {
            run();
          });
        }
        cv_.notify_all();
      }

      void release() {
        std::lock_guard lifecycle_lk(lifecycle_mutex_);
        std::thread to_join;
        {
          std::unique_lock lk(mutex_);
          if (active_sessions_ > 0) {
            --active_sessions_;
          }
          if (active_sessions_ == 0 && worker_.joinable()) {
            worker_stop_ = true;
            to_join = std::move(worker_);
          }
          cv_.notify_all();
        }
        if (to_join.joinable()) {
          to_join.join();
        }
      }

      std::uint64_t current_sequence() const noexcept {
        return sequence_.load(std::memory_order_acquire);
      }

      std::shared_ptr<const clipboard_snapshot_t> latest_snapshot() const {
        std::lock_guard lk(mutex_);
        return latest_;
      }

      void shutdown() {
        std::lock_guard lifecycle_lk(lifecycle_mutex_);
        std::thread to_join;
        {
          std::unique_lock lk(mutex_);
          active_sessions_ = 0;
          worker_stop_ = true;
          if (worker_.joinable()) {
            to_join = std::move(worker_);
          }
          cv_.notify_all();
        }
        if (to_join.joinable()) {
          to_join.join();
        }
      }

    private:
      void publish(std::shared_ptr<const clipboard_snapshot_t> snap) {
        std::lock_guard lk(mutex_);
        latest_ = std::move(snap);
        sequence_.fetch_add(1u, std::memory_order_release);
      }

      void run() {
        platf::set_thread_name("velvet::clipboard");
        platf::syncThreadDesktop();

        DWORD last_clip_seq = GetClipboardSequenceNumber();
        int transient_retries = 0;

        constexpr auto poll_interval = 80ms;
        constexpr int max_transient_retries = 6;

        while (true) {
          {
            std::unique_lock lk(mutex_);
            if (worker_stop_ || active_sessions_ == 0) {
              break;
            }
          }

          const DWORD clip_seq = GetClipboardSequenceNumber();
          if (clip_seq != last_clip_seq) {
            if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
              // Wait briefly on transient empty clipboard between Cut/Clear+SetData transitions on some apps
              if (transient_retries < 2) {
                ++transient_retries;
              } else {
                last_clip_seq = clip_seq;
                transient_retries = 0;
              }
            } else {
              std::shared_ptr<const clipboard_snapshot_t> snap;
              const auto status = read_windows_clipboard_utf8(snap);
              if (status == read_status_e::ok && snap) {
                last_clip_seq = clip_seq;
                transient_retries = 0;
                publish(std::move(snap));
              } else if (status == read_status_e::no_text) {
                last_clip_seq = clip_seq;
                transient_retries = 0;
              } else {
                ++transient_retries;
                if (transient_retries == 2) {
                  platf::syncThreadDesktop();
                } else if (transient_retries >= max_transient_retries) {
                  last_clip_seq = clip_seq;
                  transient_retries = 0;
                }
              }
            }
          }

          std::unique_lock lk(mutex_);
          if (worker_stop_ || active_sessions_ == 0) {
            break;
          }
          cv_.wait_for(lk, poll_interval, [&]() {
            return worker_stop_ || active_sessions_ == 0;
          });
        }
      }

      std::mutex lifecycle_mutex_;
      mutable std::mutex mutex_;
      std::condition_variable cv_;
      std::thread worker_;
      std::size_t active_sessions_ = 0;
      bool worker_stop_ = false;
      std::shared_ptr<const clipboard_snapshot_t> latest_;
      std::atomic<std::uint64_t> sequence_ {0};
    };

    clipboard_monitor_t &monitor() {
      static clipboard_monitor_t instance;
      return instance;
    }

  }  // namespace

  bool write_client_text(std::string_view text) {
    if (!valid_paste_text(text)) {
      return false;
    }

    const int length = static_cast<int>(text.size());
    const int wide_length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    if (wide_length <= 0) {
      return false;
    }
    std::wstring wide_text(static_cast<std::size_t>(wide_length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, wide_text.data(), wide_length) != wide_length) {
      return false;
    }

    // CF_UNICODETEXT uses CRLF for line endings, including text sent by Linux and macOS.
    std::wstring clipboard_text;
    clipboard_text.reserve(wide_text.size());
    for (std::size_t i = 0; i < wide_text.size(); ++i) {
      if (wide_text[i] == L'\n' && (i == 0 || wide_text[i - 1] != L'\r')) {
        clipboard_text.push_back(L'\r');
      }
      clipboard_text.push_back(wide_text[i]);
    }

    const UINT format = client_text_format();
    if (!format) {
      return false;
    }
    const std::uint8_t client_paste = 1;
    HGLOBAL marker = make_clipboard_data(&client_paste, sizeof(client_paste));
    HGLOBAL data = make_clipboard_data(clipboard_text.c_str(), (clipboard_text.size() + 1) * sizeof(wchar_t));
    auto free_data = util::fail_guard([&]() {
      if (marker) {
        GlobalFree(marker);
      }
      if (data) {
        GlobalFree(data);
      }
    });
    if (!marker || !data) {
      return false;
    }

    platf::syncThreadDesktop();
    // An explicit owner is required so SetClipboardData can follow EmptyClipboard.
    const HWND owner = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    if (!owner) {
      return false;
    }
    auto destroy_owner = util::fail_guard([owner]() {
      DestroyWindow(owner);
    });

    constexpr int open_attempts = 4;
    for (int attempt = 1; !OpenClipboard(owner); ++attempt) {
      if (attempt == open_attempts) {
        return false;
      }
      std::this_thread::sleep_for(5ms);
    }
    auto close_clipboard = util::fail_guard([]() {
      CloseClipboard();
    });
    if (!EmptyClipboard() || !SetClipboardData(format, marker)) {
      return false;
    }
    marker = nullptr;
    if (!SetClipboardData(CF_UNICODETEXT, data)) {
      return false;
    }
    data = nullptr;
    return true;
  }

  void acquire_clipboard_sync() {
    monitor().acquire();
  }

  void release_clipboard_sync() {
    monitor().release();
  }

  std::uint64_t current_sequence() noexcept {
    return monitor().current_sequence();
  }

  std::shared_ptr<const clipboard_snapshot_t> latest_snapshot() {
    return monitor().latest_snapshot();
  }

  void shutdown() {
    monitor().shutdown();
  }

#else

  bool write_client_text(std::string_view) {
    return false;
  }

  void acquire_clipboard_sync() {}

  void release_clipboard_sync() {}

  std::uint64_t current_sequence() noexcept {
    return 0;
  }

  std::shared_ptr<const clipboard_snapshot_t> latest_snapshot() {
    return nullptr;
  }

  void shutdown() {}

#endif

}  // namespace velvet_clipboard
