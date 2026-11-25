# Writes a ctest include file that sets PROPERTIES on every doctest case of
# the named suites, after doctest_discover_tests() has registered them all.
# Run after the test binary is built:
#
#   cmake -D TEST_EXECUTABLE=... -D TEST_EXECUTOR=... -D SUITES=a,b
#         -D PROPERTIES=... -D CTEST_FILE=... -P suite_properties.cmake
#
# The cases are listed by the binary itself (--list-test-cases filtered by
# --test-suite), so a case is in a suite because its source says so, not
# because of its name.

execute_process(
  COMMAND ${TEST_EXECUTOR} "${TEST_EXECUTABLE}" --no-colors
          "--test-suite=${SUITES}" --list-test-cases
  OUTPUT_VARIABLE output
  RESULT_VARIABLE result)
if(NOT result EQUAL 0)
  message(FATAL_ERROR
    "suite_properties: '${TEST_EXECUTABLE} --list-test-cases' failed "
    "(${result}): ${output}")
endif()

string(REPLACE "\n" ";" lines "${output}")
list(JOIN PROPERTIES " " properties)
set(script "")
foreach(line IN LISTS lines)
  # The listing's frame, as doctestAddTests.cmake skips it.
  if(line STREQUAL "" OR line MATCHES "^=+$" OR line MATCHES "^\\[doctest\\] ")
    continue()
  endif()
  # The name as doctestAddTests.cmake registers it, in the bracket
  # argument it quotes it with.
  string(APPEND script
    "set_tests_properties([==[${line}]==] PROPERTIES ${properties})\n")
endforeach()
file(WRITE "${CTEST_FILE}" "${script}")
