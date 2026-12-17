cmake_minimum_required(VERSION 3.20)
project(sunshine_webrtc_mic LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(SWM_BUILD_TESTS "Build WebRTC NetEq loopback test executable" OFF)

if(NOT DEFINED WEBRTC_PREBUILT_DIR OR NOT EXISTS "${WEBRTC_PREBUILT_DIR}/include")
  message(FATAL_ERROR "WEBRTC_PREBUILT_DIR must point to extracted shiguredo webrtc-build (containing include/ and lib/webrtc.lib)")
endif()

set(WEBRTC_INCLUDE_DIR "${WEBRTC_PREBUILT_DIR}/include")
set(WEBRTC_ABSL_INCLUDE_DIR "${WEBRTC_PREBUILT_DIR}/include/third_party/abseil-cpp")
set(WEBRTC_LIB_PATH "${WEBRTC_PREBUILT_DIR}/lib/webrtc.lib")

if(NOT EXISTS "${WEBRTC_LIB_PATH}")
  message(FATAL_ERROR "Missing ${WEBRTC_LIB_PATH}")
endif()

set(WEBRTC_WIN_SYS_LIBS
  advapi32.lib
  amstrmid.lib
  avrt.lib
  bcrypt.lib
  comsuppw.lib
  crypt32.lib
  d3d11.lib
  dbghelp.lib
  dmoguids.lib
  dwmapi.lib
  dxgi.lib
  gdi32.lib
  iphlpapi.lib
  msdmo.lib
  ncrypt.lib
  ntdll.lib
  ole32.lib
  oleaut32.lib
  secur32.lib
  shcore.lib
  shell32.lib
  shlwapi.lib
  strmiids.lib
  synchronization.lib
  user32.lib
  userenv.lib
  uuid.lib
  winmm.lib
  wmcodecdspuuid.lib
  ws2_32.lib
)

add_library(sunshine_webrtc_mic SHARED
  webrtc_mic_dll.cpp
  ../src/webrtc_mic_capi.h
)

target_compile_definitions(sunshine_webrtc_mic PRIVATE
  SWM_BUILD_DLL
  WEBRTC_WIN
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  _CRT_SECURE_NO_WARNINGS
)

target_include_directories(sunshine_webrtc_mic PRIVATE
  "${WEBRTC_INCLUDE_DIR}"
  "${WEBRTC_ABSL_INCLUDE_DIR}"
)

target_link_libraries(sunshine_webrtc_mic PRIVATE
  "${WEBRTC_LIB_PATH}"
  ${WEBRTC_WIN_SYS_LIBS}
)

set_target_properties(sunshine_webrtc_mic PROPERTIES
  OUTPUT_NAME "sunshine_webrtc_mic"
  PREFIX ""
)

if(SWM_BUILD_TESTS)
  add_executable(test_webrtc_mic_loopback
    test_webrtc_mic_loopback.cpp
  )
  target_compile_definitions(test_webrtc_mic_loopback PRIVATE
    WEBRTC_WIN
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
  )
  target_include_directories(test_webrtc_mic_loopback PRIVATE
    "${WEBRTC_INCLUDE_DIR}"
    "${WEBRTC_ABSL_INCLUDE_DIR}"
  )
  target_link_libraries(test_webrtc_mic_loopback PRIVATE
    sunshine_webrtc_mic
    "${WEBRTC_LIB_PATH}"
    ${WEBRTC_WIN_SYS_LIBS}
  )
endif()
