add_executable(voice-dispatch main.cpp)
target_link_libraries(voice-dispatch PRIVATE voiceos_core)
install(TARGETS voice-dispatch RUNTIME DESTINATION bin COMPONENT runtime)
