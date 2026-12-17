cmake_minimum_required(VERSION 3.24)
project(vmbridge VERSION 0.1.0 LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Global settings
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

if(MSVC)
  add_compile_options(/W4 /utf-8 /permissive- /Zc:__cplusplus)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
else()
  add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()

# ---------------------------------------------------------------------------
# Vendored SQLite (C)
# ---------------------------------------------------------------------------
add_library(vmb_sqlite STATIC third_party/sqlite/sqlite3.c)
target_include_directories(vmb_sqlite PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite)
target_compile_definitions(vmb_sqlite PRIVATE
  SQLITE_THREADSAFE=1
  SQLITE_DEFAULT_FOREIGN_KEYS=1
  SQLITE_OMIT_LOAD_EXTENSION=1)
if(MSVC)
  target_compile_options(vmb_sqlite PRIVATE /w)
else()
  target_compile_options(vmb_sqlite PRIVATE -w)
endif()

# ---------------------------------------------------------------------------
# Layers
#
# vmb_core_objects  platform-neutral domain/extension code (no OS headers)
# vmb_platform_win  Windows execution layer: process, HTTP, credentials, native
#                   backends, CLI entry wiring and the shared-library loader.
#
# The INTERFACE target `vmb_core` composes both layers; existing consumers keep
# linking `vmb_core`. A future POSIX platform layer only needs to replace
# vmb_platform_win and implement src/platform/platform.hpp.
# ---------------------------------------------------------------------------
set(VMB_CORE_SOURCES
  src/util/error.cpp
  src/util/args.cpp
  src/util/sqlite.cpp
  src/rfb/frame.cpp
  src/rfb/keysym.cpp
  src/rfb/client.cpp
  src/core/i18n.cpp
  src/core/janitor.cpp
  src/core/store.cpp
  src/core/backends.cpp
  src/core/backend_extensions.cpp
  src/backends/mock.cpp
  src/backends/vnc.cpp
  src/backends/probes.cpp
  src/mcp/tools.cpp
)

set(VMB_PLATFORM_WIN_SOURCES
  src/util/text.cpp
  src/util/process.cpp
  src/util/net.cpp
  src/util/hash.cpp
  src/util/credentials.cpp
  src/util/png.cpp
  src/rfb/socket.cpp
  src/rfb/server.cpp
  src/core/paths.cpp
  src/core/privilege.cpp
  src/core/elevation.cpp
  src/core/presets.cpp
  src/core/session.cpp
  src/backends/probe_util.cpp
  src/backends/windows_sandbox.cpp
  src/backends/qemu.cpp
  src/backends/vmware.cpp
  src/backends/virtualbox.cpp
  src/backends/hyperv.cpp
  src/backends/pve.cpp
  src/agent/client.cpp
  src/mcp/server.cpp
  src/cli/dispatch.cpp
)

if(WIN32)
  list(APPEND VMB_PLATFORM_WIN_SOURCES src/platform/win/dynamic_library.cpp)
else()
  set(VMB_PLATFORM_POSIX_SOURCES src/platform/posix/dynamic_library.cpp)
endif()

add_library(vmb_core_objects STATIC ${VMB_CORE_SOURCES})
if(WIN32)
  add_library(vmb_platform_win STATIC ${VMB_PLATFORM_WIN_SOURCES})
  set(VMB_PLATFORM_TARGET vmb_platform_win)
else()
  add_library(vmb_platform_posix STATIC ${VMB_PLATFORM_POSIX_SOURCES})
  set(VMB_PLATFORM_TARGET vmb_platform_posix)
endif()

foreach(vmb_layer_target vmb_core_objects ${VMB_PLATFORM_TARGET})
  target_include_directories(${vmb_layer_target} PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite)
endforeach()

add_library(vmb_core INTERFACE)
target_include_directories(vmb_core INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/include)
target_link_libraries(vmb_core INTERFACE
  vmb_core_objects ${VMB_PLATFORM_TARGET} vmb_sqlite)

if(WIN32)
  target_link_libraries(vmb_core INTERFACE
    advapi32 ole32 oleaut32 uuid winhttp windowscodecs shell32 user32 shlwapi bcrypt
    ws2_32 version crypt32)
else()
  target_link_libraries(vmb_core INTERFACE ${CMAKE_DL_LIBS})
endif()

# ---------------------------------------------------------------------------
# CLI executable
# ---------------------------------------------------------------------------
add_executable(vmbridge src/main.cpp)
target_link_libraries(vmbridge PRIVATE vmb_core)

# Reference backend extension: an ordinary shared library using the public C
# ABI in include/vmbridge/backend_plugin.h. It is copied beside the executable
# into `backends/` so `vmbridge backend list` discovers it at runtime.
add_library(vmbridge_backend_example SHARED
  extensions/example/example_backend.cpp)
target_include_directories(vmbridge_backend_example PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/include)
set_target_properties(vmbridge_backend_example PROPERTIES
  OUTPUT_NAME "vmbridge-backend-example"
  PREFIX "")
add_custom_command(TARGET vmbridge_backend_example POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:vmbridge>/backends
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          $<TARGET_FILE:vmbridge_backend_example>
          $<TARGET_FILE_DIR:vmbridge>/backends/$<TARGET_FILE_NAME:vmbridge_backend_example>
  COMMENT "Staging the example backend extension")

# Test fixture: claims an incompatible ABI version; never staged into the
# normal backends directory, only used by extension_smoke to verify rejection.
add_library(vmbridge_backend_bad_abi SHARED
  extensions/example/bad_abi_backend.cpp)
target_include_directories(vmbridge_backend_bad_abi PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(vmbridge_backend_bad_abi PROPERTIES
  OUTPUT_NAME "vmbridge-backend-bad-abi"
  PREFIX "")

# Ship i18n resources next to the executable.
add_custom_command(TARGET vmbridge POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory
          ${CMAKE_CURRENT_SOURCE_DIR}/res
          $<TARGET_FILE_DIR:vmbridge>/res
  COMMENT "Copying i18n resources")

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
enable_testing()

add_executable(vmbridge_tests
  tests/test_main.cpp
  tests/test_args.cpp
  tests/test_text.cpp
  tests/test_store.cpp
  tests/test_privilege.cpp
  tests/test_janitor.cpp
  tests/test_presets.cpp
  tests/test_rfb.cpp
  tests/test_mcp.cpp
  tests/test_mock_backend.cpp
  tests/test_windows_sandbox.cpp
  tests/test_qemu.cpp
  tests/test_vmware.cpp
  tests/test_process.cpp)
target_link_libraries(vmbridge_tests PRIVATE vmb_core)
add_test(NAME unit COMMAND vmbridge_tests)

if(WIN32)
  add_test(NAME cli_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke.ps1
            -Exe $<TARGET_FILE:vmbridge>)

  add_test(NAME extension_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/extension_smoke.ps1
            -Exe $<TARGET_FILE:vmbridge>
            -BadAbi $<TARGET_FILE:vmbridge_backend_bad_abi>)

  # Test doubles for QEMU so the backend's process handling, RFB capture/input
  # and QMP pause/resume can be verified without QEMU installed.
  add_executable(fake_qemu_img tests/fake_qemu/fake_qemu_img.cpp)
  target_link_libraries(fake_qemu_img PRIVATE vmb_core)
  set_target_properties(fake_qemu_img PROPERTIES
    OUTPUT_NAME "qemu-img"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-qemu/$<CONFIG>")

  add_executable(fake_qemu_system tests/fake_qemu/fake_qemu_system.cpp)
  target_link_libraries(fake_qemu_system PRIVATE vmb_core)
  set_target_properties(fake_qemu_system PROPERTIES
    OUTPUT_NAME "qemu-system-x86_64"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake-qemu/$<CONFIG>")

  add_test(NAME qemu_fake_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/qemu_fake_smoke.ps1
            -Exe $<TARGET_FILE:vmbridge>
            -FakeDir $<TARGET_FILE_DIR:fake_qemu_system>)

  add_test(NAME vmware_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/vmware_smoke.ps1
            -Exe $<TARGET_FILE:vmbridge>)

  add_test(NAME qemu_real_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/qemu_real_smoke.ps1
            -Exe $<TARGET_FILE:vmbridge>)

  add_test(NAME virtualbox_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/virtualbox_smoke.ps1
            -Exe $<TARGET_FILE:vmbridge>)
endif()

# The MCP server is exercised by a real stdio client (Node is present wherever the
# harness itself runs).
find_program(NODE_EXECUTABLE node)
if(NODE_EXECUTABLE)
  add_test(NAME mcp_client
    COMMAND ${NODE_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/mcp-client.mjs
            $<TARGET_FILE:vmbridge>)

  if(WIN32)
    add_test(NAME pve_fake_smoke
      COMMAND powershell -NoProfile -ExecutionPolicy Bypass
              -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/pve_fake_smoke.ps1
              -Exe $<TARGET_FILE:vmbridge>
              -ServerScript ${CMAKE_CURRENT_SOURCE_DIR}/tests/pve_fake_server.mjs)
  endif()
endif()

# ---------------------------------------------------------------------------
# M8 guest agent (vmbr-agent)
#
# Standalone Windows executable that runs inside a guest VM and exposes the
# HTTP JSON API (screenshot, input, exec, upload/download). It intentionally
# does not link vmb_core: only util/png.cpp (+ util/error.cpp for its failure
# path) is reused so the agent stays a small, self-contained binary.
# ---------------------------------------------------------------------------
if(WIN32)
  add_executable(vmbr-agent
    src/agent/main.cpp
    src/agent/common.cpp
    src/agent/http.cpp
    src/agent/capture.cpp
    src/agent/input.cpp
    src/agent/exec.cpp
    src/agent/files.cpp
    src/util/png.cpp
    src/util/error.cpp)
  target_include_directories(vmbr-agent PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/include)
  target_link_libraries(vmbr-agent PRIVATE
    ws2_32 user32 gdi32 ole32 oleaut32 uuid windowscodecs advapi32)
  # Self-contained guest binary: statically link the MSVC runtime so preset
  # images do not need the VC++ redistributable installed.
  if(MSVC)
    set_target_properties(vmbr-agent PROPERTIES
      MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  endif()

  add_test(NAME agent_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_smoke.ps1
            -Exe $<TARGET_FILE:vmbr-agent>)

  add_test(NAME agent_host_smoke
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File ${CMAKE_CURRENT_SOURCE_DIR}/tests/agent_host_smoke.ps1
            -Exe $<TARGET_FILE:vmbridge>
            -AgentExe $<TARGET_FILE:vmbr-agent>)
endif()
