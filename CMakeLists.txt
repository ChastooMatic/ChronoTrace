cmake_minimum_required(VERSION 3.25)

project(ChronoTrace
  VERSION 1.0.0
  DESCRIPTION "100 Hz system & GPU telemetry profiler with a 60 fps canvas dashboard"
  LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(CHRONOTRACE_BUILD_APP "Build the chronotrace executable" ON)
option(CHRONOTRACE_BUILD_TESTS "Build the Catch2 unit tests (downloads Catch2)" ON)
option(CHRONOTRACE_BUILD_WEB "Build the TypeScript dashboard with npm and embed it" ON)
option(CHRONOTRACE_ENABLE_ASAN_UBSAN "Enable AddressSanitizer + UBSan (GCC/Clang)" OFF)
option(CHRONOTRACE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

# ------------------------------------------------------------------------------
# Shared compiler options (applied through an INTERFACE target)
# ------------------------------------------------------------------------------
add_library(chronotrace_options INTERFACE)
target_compile_features(chronotrace_options INTERFACE cxx_std_23)

if(MSVC)
  target_compile_options(chronotrace_options INTERFACE /W4 /permissive- /utf-8 /Zc:__cplusplus /wd4324)
  target_compile_definitions(chronotrace_options INTERFACE
    NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WINSOCK_DEPRECATED_NO_WARNINGS _WIN32_WINNT=0x0A00)
  if(CHRONOTRACE_WARNINGS_AS_ERRORS)
    target_compile_options(chronotrace_options INTERFACE /WX)
  endif()
  if(CHRONOTRACE_ENABLE_ASAN_UBSAN)
    message(WARNING "CHRONOTRACE_ENABLE_ASAN_UBSAN is only wired for GCC/Clang; ignored for MSVC")
  endif()
else()
  target_compile_options(chronotrace_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor)
  if(CHRONOTRACE_WARNINGS_AS_ERRORS)
    target_compile_options(chronotrace_options INTERFACE -Werror)
  endif()
  if(CHRONOTRACE_ENABLE_ASAN_UBSAN)
    target_compile_options(chronotrace_options INTERFACE
      -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    target_link_options(chronotrace_options INTERFACE -fsanitize=address,undefined)
  endif()
endif()

# ------------------------------------------------------------------------------
# Frontend (Vite) + asset embedding
# ------------------------------------------------------------------------------
set(CT_WEB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/web")
set(CT_WEB_DIST "${CT_WEB_DIR}/dist")
set(CT_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(CT_ASSETS_CPP "${CT_GENERATED_DIR}/chronotrace_assets.cpp")
file(MAKE_DIRECTORY "${CT_GENERATED_DIR}")

if(CHRONOTRACE_BUILD_WEB AND EXISTS "${CT_WEB_DIR}/package.json")
  find_program(CT_NPM NAMES npm npm.cmd)
  if(CT_NPM)
    file(GLOB_RECURSE CT_WEB_SOURCES CONFIGURE_DEPENDS "${CT_WEB_DIR}/src/*")
    set(CT_WEB_DEPS "")
    foreach(candidate package.json index.html vite.config.ts tsconfig.json)
      if(EXISTS "${CT_WEB_DIR}/${candidate}")
        list(APPEND CT_WEB_DEPS "${CT_WEB_DIR}/${candidate}")
      endif()
    endforeach()
    add_custom_command(
      OUTPUT "${CT_WEB_DIST}/index.html"
      COMMAND "${CT_NPM}" install --no-audit --no-fund
      COMMAND "${CT_NPM}" run build
      WORKING_DIRECTORY "${CT_WEB_DIR}"
      DEPENDS ${CT_WEB_DEPS} ${CT_WEB_SOURCES}
      COMMENT "Building the ChronoTrace dashboard (npm + Vite)"
      VERBATIM)
    add_custom_target(chronotrace_web ALL DEPENDS "${CT_WEB_DIST}/index.html")
  else()
    message(WARNING "npm not found - the dashboard will not be rebuilt. "
                    "Install Node.js 18+ or pass -DCHRONOTRACE_BUILD_WEB=OFF.")
  endif()
endif()

# Always-run (cheap, content-compared) step that regenerates the assets source.
add_custom_target(chronotrace_embed_assets
  COMMAND "${CMAKE_COMMAND}" "-DINPUT_DIR=${CT_WEB_DIST}" "-DOUTPUT_FILE=${CT_ASSETS_CPP}"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedAssets.cmake"
  BYPRODUCTS "${CT_ASSETS_CPP}"
  COMMENT "Embedding dashboard assets"
  VERBATIM)
if(TARGET chronotrace_web)
  add_dependencies(chronotrace_embed_assets chronotrace_web)
endif()
set_source_files_properties("${CT_ASSETS_CPP}" PROPERTIES GENERATED TRUE)

# ------------------------------------------------------------------------------
# Core library: wire protocol, ring buffer, anomaly engine, NVML loader, assets
# ------------------------------------------------------------------------------
add_library(chronotrace_core STATIC
  src/protocol.cpp
  src/anomaly.cpp
  src/nvml_loader.cpp
  src/assets.cpp
  "${CT_ASSETS_CPP}")
add_library(chronotrace::core ALIAS chronotrace_core)
target_include_directories(chronotrace_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(chronotrace_core PUBLIC CHRONOTRACE_VERSION_STRING="${PROJECT_VERSION}")
target_link_libraries(chronotrace_core PUBLIC chronotrace_options ${CMAKE_DL_LIBS})
add_dependencies(chronotrace_core chronotrace_embed_assets)

# ------------------------------------------------------------------------------
# Application: providers, sampler, hub, server, run mode, CLI
# ------------------------------------------------------------------------------
if(CHRONOTRACE_BUILD_APP)
  find_package(Threads REQUIRED)

  # Everything except main.cpp goes into a library so the unit tests can link it.
  set(CT_APP_LIB_SOURCES
    src/session.cpp
    src/sampler.cpp
    src/hub.cpp
    src/server.cpp
    src/trace_file.cpp
    src/run_mode.cpp)
  if(WIN32)
    list(APPEND CT_APP_LIB_SOURCES src/provider_windows.cpp)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND CT_APP_LIB_SOURCES src/provider_linux.cpp)
  else()
    message(WARNING "ChronoTrace has telemetry providers for Windows and Linux only; "
                    "building the core library without the application.")
    set(CT_APP_LIB_SOURCES "")
  endif()

  # Sources are listed explicitly (no globbing). If some are not present the
  # core library still builds.
  set(CT_APP_MISSING "")
  foreach(src IN LISTS CT_APP_LIB_SOURCES ITEMS src/main.cpp)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${src}")
      list(APPEND CT_APP_MISSING "${src}")
    endif()
  endforeach()

  if(CT_APP_LIB_SOURCES AND NOT CT_APP_MISSING)
    add_library(chronotrace_app STATIC ${CT_APP_LIB_SOURCES})
    target_link_libraries(chronotrace_app PUBLIC chronotrace::core Threads::Threads)
    if(WIN32)
      target_link_libraries(chronotrace_app PUBLIC pdh ws2_32 winmm advapi32)
    endif()

    add_executable(chronotrace src/main.cpp)
    target_link_libraries(chronotrace PRIVATE chronotrace_app)
    set_target_properties(chronotrace PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    install(TARGETS chronotrace RUNTIME DESTINATION bin)
  elseif(CT_APP_MISSING)
    message(STATUS "ChronoTrace: application sources not present (${CT_APP_MISSING}); "
                   "building the core library only")
  endif()
endif()

# ------------------------------------------------------------------------------
# Tests (Catch2 via FetchContent)
# ------------------------------------------------------------------------------
if(CHRONOTRACE_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
  include(FetchContent)
  set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(Catch2)
  list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
  enable_testing()
  add_subdirectory(tests)
endif()
