add_executable(voice-bench main.cpp)
target_link_libraries(voice-bench PRIVATE voiceos_core)
install(TARGETS voice-bench RUNTIME DESTINATION bin COMPONENT runtime)
