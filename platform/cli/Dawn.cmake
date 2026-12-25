# Dawn (docs/DESIGN.md section 13, Tier 1; section 17), used unmodified:
# one release of github.com/google/dawn, pinned by tag, commit and SHA-256.
# Downloaded only with GPU_BACKEND=webgpu. To use a copy already on disk, set
# FETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT to its unpacked folder.
#
# Built and tested against only: do not distribute a voland-cli linked with
# Dawn before the maintainer has settled the licence question in section 17.
#
# To update: change the three values below and the four hashes (the release
# page lists them), then run the native-cli tests.
include(FetchContent)

set(VOLAND_DAWN_TAG v20261223.164059)
set(VOLAND_DAWN_COMMIT 5f44e9a4bbf8a56a2829486be47347f532fe0df6)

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
