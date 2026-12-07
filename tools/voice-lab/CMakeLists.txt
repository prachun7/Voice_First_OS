add_executable(voice-lab main.cpp)
target_link_libraries(voice-lab PRIVATE voiceos_core)
# voice-dispatch looks for voice-lab next to itself.
set_target_properties(voice-lab PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/src/dispatcher)
install(TARGETS voice-lab RUNTIME DESTINATION bin COMPONENT runtime)
