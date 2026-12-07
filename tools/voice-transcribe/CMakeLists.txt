add_executable(voice-transcribe main.cpp)
target_link_libraries(voice-transcribe PRIVATE voiceos_core)
install(TARGETS voice-transcribe RUNTIME DESTINATION bin COMPONENT runtime)
