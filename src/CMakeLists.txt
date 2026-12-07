# Core library: every component is a module of one static library; the
# executables in src/daemon, src/dispatcher and tools/ link it.
set(CORE_SOURCES
  common/common.cpp
  common/config.cpp
  audio/dsp.cpp
  audio/wav.cpp
  audio/alsa.cpp
  asr/sherpa_engines.cpp
  asr/text.cpp
)
file(GLOB EXTRA_CORE CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/intent/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/policy/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/syscall/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ipc/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/speaker/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/enrollment/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/bootstrap/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/feedback/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/health/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/recovery/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/telemetry/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/lab/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/dispatcher/*_lib.cpp
)
add_library(voiceos_core STATIC ${CORE_SOURCES} ${EXTRA_CORE})
target_include_directories(voiceos_core PUBLIC ${CMAKE_SOURCE_DIR}/include ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(voiceos_core PUBLIC sherpa_onnx nlohmann_json::nlohmann_json PkgConfig::TOMLPP Threads::Threads)
if(VOICEOS_WITH_ALSA)
  target_link_libraries(voiceos_core PUBLIC PkgConfig::ALSA)
endif()
if(VOICEOS_WITH_SYSTEMD)
  target_link_libraries(voiceos_core PUBLIC PkgConfig::SYSTEMD)
endif()
if(VOICEOS_WITH_ESPEAK)
  target_include_directories(voiceos_core PRIVATE ${ESPEAK_INCLUDE})
  target_link_libraries(voiceos_core PUBLIC ${ESPEAK_LIB})
endif()
if(VOICEOS_WITH_SECCOMP)
  target_link_libraries(voiceos_core PUBLIC PkgConfig::SECCOMP)
endif()

foreach(exe IN ITEMS daemon dispatcher)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${exe}/CMakeLists.txt)
    add_subdirectory(${exe})
  endif()
endforeach()
