/**
 * @file src/platform/windows/webrtc_mic_loader.cpp
 * @brief Dynamic loader for `sunshine_webrtc_mic.dll` across MinGW-w64 Sunshine binaries.
 */

// standard includes
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>

// platform includes
#include <windows.h>

// local includes
#include "src/logging.h"
#include "src/platform/windows/webrtc_mic_loader.h"

namespace webrtc_mic {
  namespace {
    using namespace std::literals;

    constexpr wchar_t dll_filename[] = L"sunshine_webrtc_mic.dll";

    std::once_flag g_load_once;
    bool g_loaded = false;
    capi_table_t g_table {};

    template<typename Fn>
    bool resolve(HMODULE mod, const char *name, Fn &out) {
      out = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(mod, name)));
      return out != nullptr;
    }

    HMODULE load_adjacent_dll() {
      wchar_t exe_path[MAX_PATH] {};
      const DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
      if (len > 0 && len < MAX_PATH) {
        std::filesystem::path dir = std::filesystem::path(exe_path).parent_path();
        const auto candidate = dir / dll_filename;
        if (std::filesystem::exists(candidate)) {
          if (HMODULE mod = LoadLibraryExW(candidate.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            return mod;
          }
        }
        // In unit tests (`build/tests/test_sunshine.exe`), the DLL may reside one level up in `build/`.
        const auto parent_candidate = dir.parent_path() / dll_filename;
        if (std::filesystem::exists(parent_candidate)) {
          if (HMODULE mod = LoadLibraryExW(parent_candidate.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            return mod;
          }
        }
      }
      return LoadLibraryExW(dll_filename, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    }

    void ensure_loaded() {
      std::call_once(g_load_once, [] {
        HMODULE mod = load_adjacent_dll();
        if (!mod) {
          BOOST_LOG(info) << "WebRTC microphone runtime ("sv << "sunshine_webrtc_mic.dll"sv << ") not found; WebRTC mic disabled"sv;
          return;
        }

        capi_table_t table {};
        const bool ok =
          resolve(mod, "swm_abi_version", table.abi_version) &&
          resolve(mod, "swm_session_create", table.session_create) &&
          resolve(mod, "swm_session_destroy", table.session_destroy) &&
          resolve(mod, "swm_session_set_remote_offer", table.set_remote_offer) &&
          resolve(mod, "swm_session_add_ice_candidate", table.add_ice_candidate) &&
          resolve(mod, "swm_session_pull_pcm_10ms", table.pull_pcm_10ms) &&
          resolve(mod, "swm_session_get_stats_json", table.get_stats_json);

        if (!ok) {
          BOOST_LOG(warning) << "sunshine_webrtc_mic.dll is missing required exports; WebRTC mic disabled"sv;
          FreeLibrary(mod);
          return;
        }

        const int abi = table.abi_version();
        if (abi != SWM_ABI_VERSION) {
          BOOST_LOG(warning) << "sunshine_webrtc_mic.dll ABI mismatch ("sv << abi << " != "sv << SWM_ABI_VERSION << "); WebRTC mic disabled"sv;
          FreeLibrary(mod);
          return;
        }

        g_table = table;
        g_loaded = true;
        BOOST_LOG(info) << "Loaded WebRTC NetEq microphone runtime (ABI v"sv << abi << ')';
      });
    }
  }  // namespace

  bool runtime_available() {
    ensure_loaded();
    return g_loaded;
  }

  const capi_table_t *runtime_api() {
    ensure_loaded();
    return g_loaded ? &g_table : nullptr;
  }
}  // namespace webrtc_mic
