# Helpers shared by every module.
#
#   monsoon_library(<name> DEPS <targets...> SYSLIBS_WIN <libs...> SYSLIBS_UNIX <libs...>)
#     Builds every .cpp/.c under src/<name>/ (recursively) into a static library
#     monsoon_<name> with alias mn::<name>. Include paths are rooted at src/, so
#     headers are included as "<module>/<file>.hpp".
#
#   monsoon_tests(<name> [extra link targets...])
#     Builds tests/<name>/*.cpp into monsoon_<name>_tests and registers it with CTest.

function(monsoon_library name)
  cmake_parse_arguments(A "" "" "DEPS;SYSLIBS_WIN;SYSLIBS_UNIX;EXCLUDE" ${ARGN})
  file(GLOB_RECURSE _srcs CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/*.c")
  foreach(_ex IN LISTS A_EXCLUDE)
    list(FILTER _srcs EXCLUDE REGEX "${_ex}")
  endforeach()
  add_library(monsoon_${name} STATIC ${_srcs})
  add_library(mn::${name} ALIAS monsoon_${name})
  target_include_directories(monsoon_${name} PUBLIC "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(monsoon_${name} PUBLIC ${A_DEPS})
  if(WIN32)
    target_link_libraries(monsoon_${name} PUBLIC ${A_SYSLIBS_WIN})
  else()
    target_link_libraries(monsoon_${name} PUBLIC ${A_SYSLIBS_UNIX})
  endif()
endfunction()

function(monsoon_tests name)
  if(NOT MONSOON_BUILD_TESTS)
    return()
  endif()
  file(GLOB _srcs CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/tests/${name}/*.cpp")
  if(NOT _srcs)
    return()
  endif()
  add_executable(monsoon_${name}_tests ${_srcs} "${PROJECT_SOURCE_DIR}/tests/test_main.cpp")
  target_link_libraries(monsoon_${name}_tests PRIVATE mn::${name} ${ARGN})
  add_test(NAME ${name} COMMAND monsoon_${name}_tests)
  set_tests_properties(${name} PROPERTIES TIMEOUT 300)
endfunction()
