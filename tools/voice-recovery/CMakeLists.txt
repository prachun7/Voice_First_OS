add_executable(voice-recovery main.cpp)
target_link_libraries(voice-recovery PRIVATE voiceos_core)
install(TARGETS voice-recovery RUNTIME DESTINATION bin COMPONENT runtime)
