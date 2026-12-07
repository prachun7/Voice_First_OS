find_package(GTest REQUIRED)
add_executable(voiceos-unit-tests unit/test_core.cpp)
target_link_libraries(voiceos-unit-tests PRIVATE voiceos_core GTest::gtest_main)
add_executable(voiceos-security-tests security/test_security.cpp)
target_link_libraries(voiceos-security-tests PRIVATE voiceos_core GTest::gtest_main)
include(GoogleTest)
gtest_discover_tests(voiceos-unit-tests DISCOVERY_TIMEOUT 30)
gtest_discover_tests(voiceos-security-tests DISCOVERY_TIMEOUT 30)

# Shell-level tests. Those needing synthetic speech fixtures are labelled
# "needs-data" (set VOICEOS_TEST_DATA, see tests/README.md).
foreach(t IN ITEMS fault-injection/test_fault_injection.sh boot/test_boot.sh audio/test_audio_backends.sh
                   integration/test_e2e_voice.sh integration/test_lab_trace.sh)
  get_filename_component(n ${t} NAME_WE)
  add_test(NAME ${n} COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/${t})
  set_tests_properties(${n} PROPERTIES ENVIRONMENT "VOICEOS_BUILD=${CMAKE_BINARY_DIR}" TIMEOUT 900)
endforeach()
set_tests_properties(test_e2e_voice test_boot PROPERTIES LABELS needs-data)
