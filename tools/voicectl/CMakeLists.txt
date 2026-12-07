add_executable(voicectl main.cpp)
target_link_libraries(voicectl PRIVATE voiceos_core)
install(TARGETS voicectl RUNTIME DESTINATION bin COMPONENT runtime)
