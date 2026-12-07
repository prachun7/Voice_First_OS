add_executable(voice-trace main.cpp)
target_link_libraries(voice-trace PRIVATE voiceos_core)
install(TARGETS voice-trace RUNTIME DESTINATION bin COMPONENT runtime)
