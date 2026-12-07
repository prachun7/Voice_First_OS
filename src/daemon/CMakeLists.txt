add_executable(voiced voiced.cpp)
target_link_libraries(voiced PRIVATE voiceos_core)
install(TARGETS voiced RUNTIME DESTINATION bin COMPONENT runtime)
