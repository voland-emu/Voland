# webgpu.h for the renderer (docs/DESIGN.md section 13, Tier 1; section 17),
# used unmodified: one release of github.com/google/dawn, pinned by tag,
# commit and SHA-256.
#
#   native   the prebuilt library, target dawn::webgpu_dawn. Downloaded only
#            with GPU_BACKEND=webgpu
#   web      emdawnwebgpu, Dawn's binding to the browser's WebGPU, as an
#            Emscripten port: VOLAND_EMDAWNWEBGPU_PORT is its flag, for
#            compiling and linking. Always downloaded. MIT/NCSA and BSD-3-Clause
#
# To use a copy already on disk, set FETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT or
# FETCHCONTENT_SOURCE_DIR_EMDAWNWEBGPU to its unpacked folder.
#
# The native library is for building and testing only: do not distribute a
# voland-cli linked with it before the maintainer has settled the licence
# question in section 17.
#
# To update: change the tag, the commit and the five hashes (the release page
# lists them), then run the native-cli and the browser tests.
include(FetchContent)

set(VOLAND_DAWN_TAG v20261223.164059)
set(VOLAND_DAWN_COMMIT 5f44e9a4bbf8a56a2829486be47347f532fe0df6)

if(EMSCRIPTEN)
  FetchContent_Declare(emdawnwebgpu
    URL https://github.com/google/dawn/releases/download/${VOLAND_DAWN_TAG}/emdawnwebgpu_pkg-${VOLAND_DAWN_TAG}.zip
    URL_HASH SHA256=a3ab78aca0360f4f06bdf50d43a9faa6787db3705668a381f7cfa94cffeb7a9e
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    INACTIVITY_TIMEOUT 30 # seconds; see below
  )
  FetchContent_MakeAvailable(emdawnwebgpu)
  # Voland is C: the C++ bindings stay out.
  set(VOLAND_EMDAWNWEBGPU_PORT
    "--use-port=${emdawnwebgpu_SOURCE_DIR}/emdawnwebgpu.port.py:cpp_bindings=false")
  return()
endif()

if(WIN32)
  set(dawn_host windows-latest)
  set(dawn_sha256 04a2b688d6a519cb5933f2b701697d2219d5230c32b1bc33da9662c753dd9b21)
elseif(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
  set(dawn_host macos-latest)
  set(dawn_sha256 984be03516fc108935e657d6dbdf998e9183c2317ebc526a50df4afd0c33dfb2)
elseif(APPLE)
  set(dawn_host macos-15-intel)
  set(dawn_sha256 1776a39fbd7c749cbd7bef695f1d8488d62eccc60904876cc6b9dc1919387ca3)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
  set(dawn_host ubuntu-latest)
  set(dawn_sha256 494fb97a073638089a12a6b0f0e5597023386c07781cd78b900cf196a8f24ce5)
else()
  message(FATAL_ERROR "GPU_BACKEND=webgpu: Dawn publishes no build for "
    "${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR}")
endif()

FetchContent_Declare(dawn_prebuilt
  URL https://github.com/google/dawn/releases/download/${VOLAND_DAWN_TAG}/Dawn-${VOLAND_DAWN_COMMIT}-${dawn_host}-Release.tar.gz
  URL_HASH SHA256=${dawn_sha256}
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  # Without this a stalled download hangs the configure step; with it CMake
  # gives up on the attempt and tries again.
  INACTIVITY_TIMEOUT 30 # seconds
)
FetchContent_MakeAvailable(dawn_prebuilt)

find_package(Threads REQUIRED) # its package names Threads::Threads
find_package(Dawn CONFIG REQUIRED NO_DEFAULT_PATH
  PATHS ${dawn_prebuilt_SOURCE_DIR}/lib/cmake/Dawn ${dawn_prebuilt_SOURCE_DIR}/lib64/cmake/Dawn)
