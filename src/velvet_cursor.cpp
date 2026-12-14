/**
 * @file src/velvet_cursor.cpp
 * @brief Windows/Duo host-side cursor suppression and shape capture service for the Velvet Local Cursor Protocol.
 */

// local includes
#include "velvet_cursor.h"

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

// local includes
#include "logging.h"
#include "platform/common.h"
#include "utility.h"

#ifdef _WIN32
  #include <Windows.h>
  #include <wtsapi32.h>
  #include "platform/windows/misc.h"
#endif

using namespace std::literals;

namespace velvet_cursor {

#ifdef _WIN32
  namespace {

    using MagInitializeFn = BOOL(WINAPI *)();
    using MagUninitializeFn = BOOL(WINAPI *)();
    using MagShowSystemCursorFn = BOOL(WINAPI *)(BOOL);

    /**
     * @brief Dynamic loader and RAII wrapper for `Magnification.dll` cursor suppression.
     *
     * All calls (`init`, `set_hidden`, `uninit`) MUST be invoked from the same desktop-synced thread.
     */
    class magnification_cursor_suppressor_t {
    public:
      ~magnification_cursor_suppressor_t() {
        uninit();
        if (module_) {
          FreeLibrary(module_);
          module_ = nullptr;
        }
      }

      bool ensure_loaded() {
        if (load_attempted_) {
          return mag_init_ != nullptr && mag_uninit_ != nullptr && mag_show_cursor_ != nullptr;
        }
        load_attempted_ = true;

        module_ = LoadLibraryW(L"Magnification.dll");
        if (!module_) {
          BOOST_LOG(warning) << "Velvet cursor: Failed to load Magnification.dll [0x"sv
                             << util::hex(GetLastError()).to_string_view() << ']';
          return false;
        }

        mag_init_ = reinterpret_cast<MagInitializeFn>(reinterpret_cast<void *>(GetProcAddress(module_, "MagInitialize")));
        mag_uninit_ = reinterpret_cast<MagUninitializeFn>(reinterpret_cast<void *>(GetProcAddress(module_, "MagUninitialize")));
        mag_show_cursor_ = reinterpret_cast<MagShowSystemCursorFn>(reinterpret_cast<void *>(GetProcAddress(module_, "MagShowSystemCursor")));

        if (!mag_init_ || !mag_uninit_ || !mag_show_cursor_) {
          BOOST_LOG(warning) << "Velvet cursor: Magnification.dll missing required exports"sv;
          FreeLibrary(module_);
          module_ = nullptr;
          mag_init_ = nullptr;
          mag_uninit_ = nullptr;
          mag_show_cursor_ = nullptr;
          return false;
        }

        return true;
      }

      bool init() {
        if (initialized_) {
          return true;
        }
        if (!ensure_loaded()) {
          return false;
        }
        if (!mag_init_()) {
          BOOST_LOG(warning) << "Velvet cursor: MagInitialize() failed [0x"sv
                             << util::hex(GetLastError()).to_string_view() << ']';
          return false;
        }
        initialized_ = true;
        return true;
      }

      bool set_hidden(bool hidden) {
        if (!init()) {
          return false;
        }
        const BOOL show = hidden ? FALSE : TRUE;
        if (!mag_show_cursor_(show)) {
          BOOST_LOG(warning) << "Velvet cursor: MagShowSystemCursor("sv << (show ? "TRUE"sv : "FALSE"sv)
                             << ") failed [0x"sv << util::hex(GetLastError()).to_string_view() << ']';
          return false;
        }
        currently_hidden_ = hidden;
        return true;
      }

      void refresh_hidden() {
        if (initialized_ && currently_hidden_ && mag_show_cursor_) {
          mag_show_cursor_(TRUE);
          mag_show_cursor_(FALSE);
        }
      }

      void uninit() {
        if (!initialized_) {
          return;
        }
        if (currently_hidden_ && mag_show_cursor_) {
          if (!mag_show_cursor_(TRUE)) {
            BOOST_LOG(warning) << "Velvet cursor: Failed to restore host cursor via MagShowSystemCursor(TRUE) [0x"sv
                               << util::hex(GetLastError()).to_string_view() << ']';
          }
          currently_hidden_ = false;
        }
        if (mag_uninit_) {
          mag_uninit_();
        }
        initialized_ = false;
      }

    private:
      bool load_attempted_ = false;
      bool initialized_ = false;
      bool currently_hidden_ = false;
      HMODULE module_ = nullptr;
      MagInitializeFn mag_init_ = nullptr;
      MagUninitializeFn mag_uninit_ = nullptr;
      MagShowSystemCursorFn mag_show_cursor_ = nullptr;
    };

    bool read_bitmap_bgra(HDC screen_dc, HBITMAP hbm, int width, int height, std::vector<std::uint32_t> &pixels) {
      if (!hbm || width <= 0 || height <= 0 || width > 1024 || height > 2048) {
        return false;
      }

      pixels.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));

      BITMAPINFO bmi {};
      bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      bmi.bmiHeader.biWidth = width;
      bmi.bmiHeader.biHeight = -height;  // top-down DIB
      bmi.bmiHeader.biPlanes = 1;
      bmi.bmiHeader.biBitCount = 32;
      bmi.bmiHeader.biCompression = BI_RGB;

      const int lines = GetDIBits(
        screen_dc,
        hbm,
        0,
        static_cast<UINT>(height),
        pixels.data(),
        &bmi,
        DIB_RGB_COLORS
      );
      return lines == height;
    }

    /**
     * @brief Extract a Windows `HCURSOR` into a normalized, <=96x96 RGBA8888 `cursor_image_t`.
     */
    bool extract_cursor_bitmap(HCURSOR hcursor, cursor_image_t &out) {
      if (!hcursor) {
        return false;
      }

      ICONINFO ii {};
      if (!GetIconInfo(hcursor, &ii)) {
        return false;
      }
      auto cleanup_icon = util::fail_guard([&ii]() {
        if (ii.hbmMask) {
          DeleteObject(ii.hbmMask);
        }
        if (ii.hbmColor) {
          DeleteObject(ii.hbmColor);
        }
      });

      HDC screen_dc = GetDC(nullptr);
      if (!screen_dc) {
        return false;
      }
      auto cleanup_dc = util::fail_guard([screen_dc]() {
        ReleaseDC(nullptr, screen_dc);
      });

      int src_w = 0;
      int src_h = 0;
      std::vector<std::uint8_t> rgba;

      if (ii.hbmColor != nullptr) {
        BITMAP bm_color {};
        if (GetObjectW(ii.hbmColor, sizeof(BITMAP), &bm_color) == 0 ||
            bm_color.bmWidth <= 0 || bm_color.bmHeight == 0) {
          return false;
        }
        src_w = bm_color.bmWidth;
        src_h = std::abs(bm_color.bmHeight);

        std::vector<std::uint32_t> color_bgra;
        if (!read_bitmap_bgra(screen_dc, ii.hbmColor, src_w, src_h, color_bgra)) {
          return false;
        }

        std::vector<std::uint32_t> mask_bgra;
        if (ii.hbmMask != nullptr) {
          BITMAP bm_mask {};
          if (GetObjectW(ii.hbmMask, sizeof(BITMAP), &bm_mask) != 0 &&
              bm_mask.bmWidth == src_w && std::abs(bm_mask.bmHeight) >= src_h) {
            const int mask_h = std::abs(bm_mask.bmHeight);
            std::vector<std::uint32_t> full_mask;
            if (read_bitmap_bgra(screen_dc, ii.hbmMask, src_w, mask_h, full_mask)) {
              full_mask.resize(static_cast<std::size_t>(src_w) * static_cast<std::size_t>(src_h));
              mask_bgra = std::move(full_mask);
            }
          }
        }

        rgba = convert_color_bgra_to_rgba(src_w, src_h, color_bgra, mask_bgra);
      } else if (ii.hbmMask != nullptr) {
        BITMAP bm_mask {};
        if (GetObjectW(ii.hbmMask, sizeof(BITMAP), &bm_mask) == 0 ||
            bm_mask.bmWidth <= 0 || bm_mask.bmHeight == 0) {
          return false;
        }
        src_w = bm_mask.bmWidth;
        const int full_h = std::abs(bm_mask.bmHeight);
        if (full_h < 2 || (full_h % 2) != 0) {
          return false;
        }
        src_h = full_h / 2;

        std::vector<std::uint32_t> mask_bgra;
        if (!read_bitmap_bgra(screen_dc, ii.hbmMask, src_w, full_h, mask_bgra)) {
          return false;
        }

        const std::size_t half_pixels = static_cast<std::size_t>(src_w) * static_cast<std::size_t>(src_h);
        const std::span<const std::uint32_t> and_span(mask_bgra.data(), half_pixels);
        const std::span<const std::uint32_t> xor_span(mask_bgra.data() + half_pixels, half_pixels);
        rgba = convert_monochrome_masks_to_rgba(src_w, src_h, and_span, xor_span);
      } else {
        return false;
      }

      if (rgba.size() != static_cast<std::size_t>(src_w) * static_cast<std::size_t>(src_h) * 4u) {
        return false;
      }

      auto final_w = static_cast<std::uint16_t>(src_w);
      auto final_h = static_cast<std::uint16_t>(src_h);
      auto final_hx = static_cast<std::int16_t>(
        std::clamp<long>(static_cast<long>(ii.xHotspot), 0L, static_cast<long>(src_w - 1))
      );
      auto final_hy = static_cast<std::int16_t>(
        std::clamp<long>(static_cast<long>(ii.yHotspot), 0L, static_cast<long>(src_h - 1))
      );

      downscale_if_needed(final_w, final_h, final_hx, final_hy, rgba);

      out.visible = true;
      out.width = final_w;
      out.height = final_h;
      out.hotspot_x = final_hx;
      out.hotspot_y = final_hy;
      out.shape_hash = compute_shape_hash(final_w, final_h, final_hx, final_hy, rgba);
      out.rgba = std::move(rgba);
      return true;
    }

    HCURSOR create_transparent_cursor() {
      constexpr int cw = 32;
      constexpr int ch = 32;
      constexpr std::size_t mask_bytes = ((cw + 15) / 16) * 2u * ch;
      std::array<std::uint8_t, mask_bytes> and_mask {};
      std::array<std::uint8_t, mask_bytes> xor_mask {};
      and_mask.fill(0xFFu);
      xor_mask.fill(0x00u);
      return CreateCursor(GetModuleHandleW(nullptr), 0, 0, cw, ch, and_mask.data(), xor_mask.data());
    }

    /**
     * @brief Temporarily impersonates the active session's interactive user when running as SYSTEM.
     */
    class session_user_impersonation_t {
    public:
      session_user_impersonation_t() {
        DWORD session_id = 0xFFFFFFFFu;
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id) || session_id == 0u || session_id == 0xFFFFFFFFu) {
          return;
        }
        if (!WTSQueryUserToken(session_id, &token_)) {
          token_ = nullptr;
          return;
        }
        if (!ImpersonateLoggedOnUser(token_)) {
          CloseHandle(token_);
          token_ = nullptr;
          return;
        }
        impersonated_ = true;
      }

      session_user_impersonation_t(const session_user_impersonation_t &) = delete;
      session_user_impersonation_t &operator=(const session_user_impersonation_t &) = delete;

      ~session_user_impersonation_t() {
        if (impersonated_) {
          RevertToSelf();
        }
        if (token_) {
          CloseHandle(token_);
          token_ = nullptr;
        }
      }

    private:
      HANDLE token_ = nullptr;
      bool impersonated_ = false;
    };

    /**
     * @brief Restores system cursors for the session user, including custom .cur/.ani schemes in HKCU.
     */
    void restore_session_user_cursors() {
      session_user_impersonation_t impersonation;

      if (!SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0)) {
        BOOST_LOG(warning) << "Velvet cursor: SystemParametersInfoW(SPI_SETCURSORS) failed [0x"sv
                           << util::hex(GetLastError()).to_string_view() << ']';
      }

      HKEY hkcu = nullptr;
      if (RegOpenCurrentUser(KEY_READ, &hkcu) != ERROR_SUCCESS || !hkcu) {
        return;
      }
      auto close_hkcu = util::fail_guard([hkcu]() {
        RegCloseKey(hkcu);
      });

      HKEY cursors_key = nullptr;
      if (RegOpenKeyExW(hkcu, L"Control Panel\\Cursors", 0, KEY_READ, &cursors_key) != ERROR_SUCCESS || !cursors_key) {
        return;
      }
      auto close_cursors_key = util::fail_guard([cursors_key]() {
        RegCloseKey(cursors_key);
      });

      int desired_size = 0;
      DWORD base_size = 0;
      DWORD base_type = 0;
      DWORD base_bytes = sizeof(base_size);
      if (RegQueryValueExW(cursors_key, L"CursorBaseSize", nullptr, &base_type, reinterpret_cast<LPBYTE>(&base_size), &base_bytes) == ERROR_SUCCESS &&
          base_type == REG_DWORD &&
          base_size >= 16u &&
          base_size <= 256u) {
        desired_size = static_cast<int>(base_size);
      }

      for (const auto &entry : kSystemCursorMappings) {
        std::wstring value_name(entry.reg_value);
        DWORD val_type = 0;
        DWORD val_bytes = 0;
        const LONG size_status = RegQueryValueExW(cursors_key, value_name.c_str(), nullptr, &val_type, nullptr, &val_bytes);
        if (size_status != ERROR_SUCCESS || (val_type != REG_SZ && val_type != REG_EXPAND_SZ) || val_bytes <= sizeof(wchar_t)) {
          continue;
        }

        std::wstring raw_path(val_bytes / sizeof(wchar_t), L'\0');
        DWORD read_bytes = val_bytes;
        if (RegQueryValueExW(cursors_key, value_name.c_str(), nullptr, &val_type, reinterpret_cast<LPBYTE>(raw_path.data()), &read_bytes) != ERROR_SUCCESS) {
          continue;
        }
        const auto nul_pos = raw_path.find(L'\0');
        if (nul_pos != std::wstring::npos) {
          raw_path.resize(nul_pos);
        }
        if (raw_path.empty()) {
          continue;
        }

        std::wstring expanded_path = raw_path;
        const DWORD needed = ExpandEnvironmentStringsW(raw_path.c_str(), nullptr, 0);
        if (needed > 0) {
          std::wstring buf(needed, L'\0');
          const DWORD written = ExpandEnvironmentStringsW(raw_path.c_str(), buf.data(), needed);
          if (written > 0 && written <= needed) {
            buf.resize(written - 1);
            expanded_path = std::move(buf);
          }
        }
        if (expanded_path.empty()) {
          continue;
        }

        HCURSOR loaded = nullptr;
        if (desired_size > 0) {
          loaded = static_cast<HCURSOR>(
            LoadImageW(nullptr, expanded_path.c_str(), IMAGE_CURSOR, desired_size, desired_size, LR_LOADFROMFILE)
          );
        }
        if (!loaded) {
          loaded = static_cast<HCURSOR>(
            LoadImageW(nullptr, expanded_path.c_str(), IMAGE_CURSOR, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE)
          );
        }
        if (!loaded) {
          continue;
        }

        if (!SetSystemCursor(loaded, entry.ocr_id)) {
          DestroyCursor(loaded);
        }
      }
    }

    /**
     * @brief Temporarily replaces standard Win32 system cursors with 100% transparent cursors while
     *        caching their real RGBA8888 bitmaps so DWM/DuoIdd never stamps frozen ghost shapes.
     */
    class system_cursor_blanker_t {
    public:
      ~system_cursor_blanker_t() {
        restore();
      }

      bool apply() {
        if (applied_) {
          return true;
        }

        // Recover session user's cursors first if a previous process crashed while blanked.
        if (auto probe_handle = static_cast<HCURSOR>(LoadImageW(nullptr, MAKEINTRESOURCEW(32512u), IMAGE_CURSOR, 0, 0, LR_SHARED | LR_DEFAULTSIZE))) {
          cursor_image_t probe_img;
          if (!extract_cursor_bitmap(probe_handle, probe_img) || !has_any_visible_alpha(probe_img)) {
            restore_session_user_cursors();
          }
        } else {
          restore_session_user_cursors();
        }

        cached_cursors_.clear();

        struct cached_entry_t {
          UINT id;
          HCURSOR pre_handle;
          std::shared_ptr<const cursor_image_t> snap;
        };

        std::vector<cached_entry_t> entries;
        entries.reserve(kSystemCursorMappings.size());

        for (const auto &mapping : kSystemCursorMappings) {
          const UINT id = mapping.ocr_id;
          HCURSOR pre_handle = static_cast<HCURSOR>(
            LoadImageW(nullptr, MAKEINTRESOURCEW(id), IMAGE_CURSOR, 0, 0, LR_SHARED | LR_DEFAULTSIZE)
          );
          if (!pre_handle) {
            continue;
          }
          auto snap = std::make_shared<cursor_image_t>();
          if (!extract_cursor_bitmap(pre_handle, *snap) || !has_any_visible_alpha(*snap)) {
            continue;
          }
          cached_cursors_[pre_handle] = snap;
          entries.push_back({id, pre_handle, std::move(snap)});
        }

        for (const auto &entry : entries) {
          HCURSOR blank = create_transparent_cursor();
          if (!blank) {
            continue;
          }
          if (!SetSystemCursor(blank, entry.id)) {
            DestroyCursor(blank);
            continue;
          }
          applied_ = true;

          HCURSOR post_handle = static_cast<HCURSOR>(
            LoadImageW(nullptr, MAKEINTRESOURCEW(entry.id), IMAGE_CURSOR, 0, 0, LR_SHARED | LR_DEFAULTSIZE)
          );
          if (post_handle && post_handle != entry.pre_handle) {
            cached_cursors_[post_handle] = entry.snap;
          }
        }

        return applied_;
      }

      /**
       * @brief Detects if Windows or the interactive user replaced system cursors while blanked,
       *        updating cached bitmaps and re-blanking modified slots on the fly.
       */
      bool refresh_if_system_cursors_changed(HCURSOR active_hcursor) {
        if (!applied_) {
          return false;
        }

        bool changed = false;
        if (auto normal_handle = static_cast<HCURSOR>(LoadImageW(nullptr, MAKEINTRESOURCEW(32512u), IMAGE_CURSOR, 0, 0, LR_SHARED | LR_DEFAULTSIZE))) {
          cursor_image_t probe_img;
          if (extract_cursor_bitmap(normal_handle, probe_img) && has_any_visible_alpha(probe_img)) {
            changed = true;
          }
        }
        if (!changed && active_hcursor && cached_cursors_.find(active_hcursor) != cached_cursors_.end()) {
          cursor_image_t probe_img;
          if (extract_cursor_bitmap(active_hcursor, probe_img) && has_any_visible_alpha(probe_img)) {
            changed = true;
          }
        }
        if (!changed) {
          return false;
        }

        bool updated = false;
        for (const auto &mapping : kSystemCursorMappings) {
          const UINT id = mapping.ocr_id;
          HCURSOR cur_handle = static_cast<HCURSOR>(
            LoadImageW(nullptr, MAKEINTRESOURCEW(id), IMAGE_CURSOR, 0, 0, LR_SHARED | LR_DEFAULTSIZE)
          );
          if (!cur_handle) {
            continue;
          }
          auto snap = std::make_shared<cursor_image_t>();
          if (!extract_cursor_bitmap(cur_handle, *snap) || !has_any_visible_alpha(*snap)) {
            continue;
          }

          cached_cursors_[cur_handle] = snap;
          HCURSOR blank = create_transparent_cursor();
          if (!blank) {
            continue;
          }
          if (!SetSystemCursor(blank, id)) {
            DestroyCursor(blank);
            continue;
          }
          updated = true;

          HCURSOR post_handle = static_cast<HCURSOR>(
            LoadImageW(nullptr, MAKEINTRESOURCEW(id), IMAGE_CURSOR, 0, 0, LR_SHARED | LR_DEFAULTSIZE)
          );
          if (post_handle && post_handle != cur_handle) {
            cached_cursors_[post_handle] = snap;
          }
        }

        return updated;
      }

      std::shared_ptr<const cursor_image_t> find_cached(HCURSOR hcursor) const {
        if (!hcursor) {
          return nullptr;
        }
        auto it = cached_cursors_.find(hcursor);
        if (it != cached_cursors_.end()) {
          return it->second;
        }
        return nullptr;
      }

      void restore() {
        if (!applied_) {
          return;
        }
        restore_session_user_cursors();
        cached_cursors_.clear();
        applied_ = false;
      }

    private:
      bool applied_ = false;
      std::unordered_map<HCURSOR, std::shared_ptr<const cursor_image_t>> cached_cursors_;
    };

    class cursor_monitor_t {
    public:
      ~cursor_monitor_t() {
        shutdown();
      }

      void acquire() {
        std::lock_guard lifecycle_lk(lifecycle_mutex_);
        std::unique_lock lk(mutex_);
        ++active_sessions_;
        force_refresh_ = true;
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

      void request_immediate_capture() {
        std::unique_lock lk(mutex_);
        force_refresh_ = true;
        cv_.notify_all();
      }

      std::shared_ptr<const cursor_image_t> wait_for_snapshot(
        std::uint64_t min_sequence,
        std::chrono::milliseconds timeout,
        std::uint64_t *out_sequence
      ) {
        std::unique_lock lk(mutex_);
        snapshot_cv_.wait_for(lk, timeout, [&]() {
          return sequence_.load(std::memory_order_acquire) >= min_sequence || worker_stop_ || active_sessions_ == 0;
        });
        if (out_sequence) {
          *out_sequence = sequence_.load(std::memory_order_acquire);
        }
        return latest_;
      }

      std::uint64_t current_sequence() const noexcept {
        return sequence_.load(std::memory_order_acquire);
      }

      std::shared_ptr<const cursor_image_t> latest_snapshot() const {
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
          snapshot_cv_.notify_all();
        }
        if (to_join.joinable()) {
          to_join.join();
        }
      }

    private:
      void publish(std::shared_ptr<const cursor_image_t> snap) {
        {
          std::lock_guard lk(mutex_);
          latest_ = std::move(snap);
          sequence_.fetch_add(1u, std::memory_order_release);
        }
        snapshot_cv_.notify_all();
      }

      void run() {
        platf::set_thread_name("velvet::cursor");

        // Attach this dedicated worker thread to the active input desktop before initializing Magnification.
        platf::syncThreadDesktop();

        system_cursor_blanker_t blanker;
        blanker.apply();

        magnification_cursor_suppressor_t suppressor;
        suppressor.set_hidden(true);

        auto restore_guard = util::fail_guard([&blanker, &suppressor]() {
          suppressor.uninit();
          blanker.restore();
        });

        HCURSOR last_hcursor = nullptr;
        bool has_published = false;
        bool last_visible = false;
        auto last_extract_time = std::chrono::steady_clock::time_point {};

        constexpr auto poll_interval = 16ms;
        constexpr auto periodic_recheck_interval = 150ms;

        while (true) {
          bool do_force = false;
          {
            std::unique_lock lk(mutex_);
            if (worker_stop_ || active_sessions_ == 0) {
              break;
            }
            do_force = force_refresh_;
            force_refresh_ = false;
          }

          CURSORINFO ci {};
          ci.cbSize = sizeof(CURSORINFO);
          BOOL got_info = GetCursorInfo(&ci);
          if (!got_info) {
            const DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED || err == ERROR_INVALID_HANDLE) {
              // Desktop transition (e.g. UAC prompt, lock screen, session reconnect):
              // restore system cursors & uninitialize Magnification, re-sync to input desktop, and re-apply suppression.
              suppressor.uninit();
              blanker.restore();
              if (platf::syncThreadDesktop() != nullptr) {
                blanker.apply();
                suppressor.set_hidden(true);
                ci = {};
                ci.cbSize = sizeof(CURSORINFO);
                got_info = GetCursorInfo(&ci);
              }
            }
          }

          const auto now = std::chrono::steady_clock::now();
          const bool visible = got_info && ((ci.flags & CURSOR_SHOWING) != 0) && (ci.hCursor != nullptr);

          if (visible) {
            const bool handle_changed = (ci.hCursor != last_hcursor);
            const bool visibility_changed = !has_published || !last_visible;
            const bool periodic_due = (now - last_extract_time) >= periodic_recheck_interval;

            if (do_force || handle_changed || visibility_changed || periodic_due) {
              if (blanker.refresh_if_system_cursors_changed(ci.hCursor)) {
                do_force = true;
                suppressor.refresh_hidden();
              }
            }

            if (auto cached = blanker.find_cached(ci.hCursor)) {
              if (handle_changed && last_hcursor != nullptr && !blanker.find_cached(last_hcursor)) {
                suppressor.refresh_hidden();
              }
              if (do_force || handle_changed || visibility_changed) {
                last_hcursor = ci.hCursor;
                last_visible = true;
                has_published = true;
                last_extract_time = now;
                publish(std::move(cached));
              } else if (periodic_due) {
                last_extract_time = now;
              }
            } else if (do_force || handle_changed || visibility_changed || periodic_due) {
              if (handle_changed) {
                suppressor.refresh_hidden();
              }
              auto snap = std::make_shared<cursor_image_t>();
              if (extract_cursor_bitmap(ci.hCursor, *snap)) {
                last_hcursor = ci.hCursor;
                last_visible = true;
                has_published = true;
                last_extract_time = now;
                publish(std::move(snap));
              } else if (do_force && !has_published) {
                // Avoid stalling wait_for_snapshot indefinitely if icon extraction transiently fails
                auto empty_hidden = std::make_shared<cursor_image_t>();
                empty_hidden->visible = false;
                publish(std::move(empty_hidden));
              }
            }
          } else {
            if (do_force || !has_published || last_visible) {
              last_hcursor = nullptr;
              last_visible = false;
              has_published = true;
              auto hidden_snap = std::make_shared<cursor_image_t>();
              hidden_snap->visible = false;
              publish(std::move(hidden_snap));
            }
          }

          std::unique_lock lk(mutex_);
          if (worker_stop_ || active_sessions_ == 0) {
            break;
          }
          if (!force_refresh_) {
            cv_.wait_for(lk, poll_interval, [&]() {
              return worker_stop_ || active_sessions_ == 0 || force_refresh_;
            });
          }
        }
      }

      std::mutex lifecycle_mutex_;
      mutable std::mutex mutex_;
      std::condition_variable cv_;
      std::condition_variable snapshot_cv_;
      std::thread worker_;
      std::size_t active_sessions_ = 0;
      bool worker_stop_ = false;
      bool force_refresh_ = false;
      std::shared_ptr<const cursor_image_t> latest_;
      std::atomic<std::uint64_t> sequence_ {0};
    };

    cursor_monitor_t &monitor() {
      static cursor_monitor_t instance;
      return instance;
    }

  }  // namespace

  void restore_host_cursor_on_startup() {
    // Run on a dedicated short-lived thread so SetThreadDesktop() never touches the caller's thread
    // and Magnification init/uninit stay strictly on the same thread.
    std::thread([]() {
      platf::set_thread_name("velvet::cursor_restore");
      platf::syncThreadDesktop();
      restore_session_user_cursors();
      magnification_cursor_suppressor_t suppressor;
      if (suppressor.init()) {
        suppressor.set_hidden(false);
        suppressor.uninit();
      }
    }).join();
  }

  void acquire_local_cursor() {
    monitor().acquire();
  }

  void release_local_cursor() {
    monitor().release();
  }

  void request_immediate_capture() {
    monitor().request_immediate_capture();
  }

  std::shared_ptr<const cursor_image_t> wait_for_snapshot(
    std::uint64_t min_sequence,
    std::chrono::milliseconds timeout,
    std::uint64_t *out_sequence
  ) {
    return monitor().wait_for_snapshot(min_sequence, timeout, out_sequence);
  }

  std::uint64_t current_sequence() noexcept {
    return monitor().current_sequence();
  }

  std::shared_ptr<const cursor_image_t> latest_snapshot() {
    return monitor().latest_snapshot();
  }

  void shutdown() {
    monitor().shutdown();
  }

#else

  void restore_host_cursor_on_startup() {}

  void acquire_local_cursor() {}

  void release_local_cursor() {}

  void request_immediate_capture() {}

  std::shared_ptr<const cursor_image_t> wait_for_snapshot(
    std::uint64_t,
    std::chrono::milliseconds,
    std::uint64_t *out_sequence
  ) {
    if (out_sequence) {
      *out_sequence = 0;
    }
    return nullptr;
  }

  std::uint64_t current_sequence() noexcept {
    return 0;
  }

  std::shared_ptr<const cursor_image_t> latest_snapshot() {
    return nullptr;
  }

  void shutdown() {}

#endif

}  // namespace velvet_cursor
