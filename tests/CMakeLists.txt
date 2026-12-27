foreach(name text proto audio)
  add_executable(test_${name} test_${name}.c)
  target_link_libraries(test_${name} PRIVATE tcidcore)
  add_test(NAME ${name} COMMAND test_${name})
endforeach()

find_package(Python3 COMPONENTS Interpreter)
find_program(RIGCTLD rigctld)
if(Python3_Interpreter_FOUND)
  add_test(NAME server
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_server.py
            $<TARGET_FILE:tcid> ${RIGCTLD})
  set_tests_properties(server PROPERTIES TIMEOUT 300)

  # Every command of the specification. Only on request: ctest -C spec -R spec
  add_test(NAME spec CONFIGURATIONS spec
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_spec.py
            $<TARGET_FILE:tcid> ${RIGCTLD})
  set_tests_properties(spec PROPERTIES TIMEOUT 300)
endif()
