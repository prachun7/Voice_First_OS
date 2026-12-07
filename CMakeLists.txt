cmake_minimum_required(VERSION 3.25)
project(VoiceOS VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(VOICEOS_WITH_ALSA     "Build ALSA capture backend" ON)
option(VOICEOS_WITH_SYSTEMD  "Build sd_notify / sd-bus / journald integration" ON)
option(VOICEOS_WITH_ESPEAK   "Build eSpeak NG feedback backend" ON)
option(VOICEOS_WITH_SECCOMP  "Build seccomp filter for voice-lab" ON)
option(VOICEOS_BUILD_TESTS   "Build tests" ON)
option(VOICEOS_SANITIZE      "Build with ASan/UBSan" OFF)

set(VOICEOS_SHERPA_ROOT "${CMAKE_SOURCE_DIR}/third_party/sherpa-onnx" CACHE PATH
    "Prebuilt sherpa-onnx (lib/ + include/), fetched by scripts/fetch-models.sh")

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow
                    -Wformat=2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE)
add_link_options(-pie -Wl,-z,relro,-z,now)
if(VOICEOS_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)
pkg_check_modules(TOMLPP REQUIRED IMPORTED_TARGET tomlplusplus)

# --- sherpa-onnx (prebuilt shared library, pinned in models/manifest.json) ---
find_library(SHERPA_C_API NAMES sherpa-onnx-c-api PATHS "${VOICEOS_SHERPA_ROOT}/lib" NO_DEFAULT_PATH)
find_path(SHERPA_INCLUDE sherpa-onnx/c-api/c-api.h PATHS "${VOICEOS_SHERPA_ROOT}/include" NO_DEFAULT_PATH)
if(NOT SHERPA_C_API OR NOT SHERPA_INCLUDE)
  message(FATAL_ERROR "sherpa-onnx not found under ${VOICEOS_SHERPA_ROOT}; run scripts/fetch-models.sh")
endif()
add_library(sherpa_onnx SHARED IMPORTED)
set_target_properties(sherpa_onnx PROPERTIES IMPORTED_LOCATION "${SHERPA_C_API}"
                      INTERFACE_INCLUDE_DIRECTORIES "${SHERPA_INCLUDE}")
# Installed binaries find the bundled libs relative to themselves.
set(CMAKE_BUILD_RPATH "${VOICEOS_SHERPA_ROOT}/lib")
set(CMAKE_INSTALL_RPATH "/usr/lib/voiceos")

if(VOICEOS_WITH_ALSA)
  pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
endif()
if(VOICEOS_WITH_SYSTEMD)
  pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
endif()
if(VOICEOS_WITH_ESPEAK)
  find_path(ESPEAK_INCLUDE espeak-ng/speak_lib.h)
  find_library(ESPEAK_LIB espeak-ng)
  if(NOT ESPEAK_INCLUDE OR NOT ESPEAK_LIB)
    message(WARNING "espeak-ng not found; TTS feedback disabled")
    set(VOICEOS_WITH_ESPEAK OFF)
  endif()
endif()
if(VOICEOS_WITH_SECCOMP)
  pkg_check_modules(SECCOMP IMPORTED_TARGET libseccomp)
  if(NOT SECCOMP_FOUND)
    set(VOICEOS_WITH_SECCOMP OFF)
  endif()
endif()

configure_file(include/voiceos/build_config.hpp.in
               ${CMAKE_BINARY_DIR}/generated/voiceos/build_config.hpp)

add_subdirectory(src)
add_subdirectory(tools)
if(VOICEOS_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

include(GNUInstallDirs)
# ---------------------------------------------------------------- install
# Installed layout: binaries /usr/bin, bundled runtime /usr/lib/voiceos,
# configuration /etc/voiceos, models /usr/share/voiceos/models,
# systemd user units /usr/lib/systemd/user, polkit action, docs.
file(READ config/voiceos.toml VOICEOS_TOML)
string(REPLACE "model_root = \"../models\"" "model_root = \"/usr/share/voiceos/models\"" VOICEOS_TOML "${VOICEOS_TOML}")
file(WRITE ${CMAKE_BINARY_DIR}/installed-config/voiceos.toml "${VOICEOS_TOML}")
install(FILES ${CMAKE_BINARY_DIR}/installed-config/voiceos.toml config/audio.toml config/policy.toml
              config/recovery.toml config/commands.json
        DESTINATION /etc/voiceos COMPONENT runtime)
install(DIRECTORY config/keywords DESTINATION /etc/voiceos COMPONENT runtime)
install(FILES systemd/voiceos.target systemd/voiced.service systemd/voice-dispatch.service
              systemd/voice-recovery.service systemd/voice-lab@.service
        DESTINATION lib/systemd/user COMPONENT runtime)
install(FILES distro/includes.chroot/usr/share/polkit-1/actions/org.voiceos.policy
        DESTINATION share/polkit-1/actions COMPONENT runtime)
install(FILES ${SHERPA_C_API} "${VOICEOS_SHERPA_ROOT}/lib/libonnxruntime.so"
        DESTINATION lib/voiceos COMPONENT runtime)
install(DIRECTORY docs/ DESTINATION share/doc/voiceos COMPONENT runtime)
install(FILES models/manifest.json DESTINATION share/voiceos/models COMPONENT models)
foreach(m IN ITEMS asr/sherpa-onnx-streaming-zipformer-en-2023-06-26 wakeword/sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01)
  if(EXISTS ${CMAKE_SOURCE_DIR}/models/${m})
    get_filename_component(parent ${m} DIRECTORY)
    install(DIRECTORY models/${m} DESTINATION share/voiceos/models/${parent} COMPONENT models
            PATTERN "test_wavs" EXCLUDE PATTERN "*.sh" EXCLUDE)
  endif()
endforeach()
foreach(f IN ITEMS speaker/wespeaker_en_voxceleb_resnet34_LM.onnx vad/silero_vad.onnx)
  if(EXISTS ${CMAKE_SOURCE_DIR}/models/${f})
    get_filename_component(parent ${f} DIRECTORY)
    install(FILES models/${f} DESTINATION share/voiceos/models/${parent} COMPONENT models)
  endif()
endforeach()

# ---------------------------------------------------------------- packages
set(CPACK_GENERATOR "DEB")
set(CPACK_PACKAGE_NAME "voiceos")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_CONTACT "VoiceOS maintainers <voiceos@localhost>")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Voice-first interface layer for Debian with a controlled system-call dispatcher")
set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE amd64)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_COMPONENTS_ALL runtime models)
set(CPACK_DEBIAN_RUNTIME_PACKAGE_NAME "voiceos")
set(CPACK_DEBIAN_MODELS_PACKAGE_NAME "voiceos-models")
set(CPACK_DEBIAN_RUNTIME_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_MODELS_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_MODELS_PACKAGE_ARCHITECTURE all)
set(CPACK_DEBIAN_RUNTIME_PACKAGE_DEPENDS
    "libasound2t64 | libasound2, libsystemd0, libespeak-ng1, espeak-ng-data, libseccomp2, libtomlplusplus3 | libtomlplusplus3t64, libstdc++6 (>= 13), polkitd | policykit-1, alsa-utils, strace, voiceos-models (= ${PROJECT_VERSION})")
set(CPACK_DEBIAN_RUNTIME_PACKAGE_RECOMMENDS "pipewire-alsa, trace-cmd, linux-perf, rt-tests")
set(CPACK_DEBIAN_RUNTIME_PACKAGE_SECTION "sound")
set(CPACK_DEBIAN_MODELS_PACKAGE_SECTION "sound")
set(CPACK_DEBIAN_RUNTIME_PACKAGE_CONTROL_EXTRA "${CMAKE_SOURCE_DIR}/distro/debian/postinst;${CMAKE_SOURCE_DIR}/distro/debian/prerm;${CMAKE_SOURCE_DIR}/distro/debian/conffiles")
set(CPACK_DEBIAN_RUNTIME_PACKAGE_CONTROL_STRICT_PERMISSION TRUE)
set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
set(CPACK_DEBIAN_COMPRESSION_TYPE zstd)
set(CPACK_THREADS 0)
include(CPack)
