project(dyninstAPI_analysis_exclusion)

# The library the tests exclude from analysis.  Every function in it reaches
# global data, so on ppc64 a call into it needs a correct TOC pointer.
add_library(exclusion_toc SHARED toclib.c)
set_target_properties(exclusion_toc PROPERTIES OUTPUT_NAME toc)

# dlopen'd after attach: A matches the exclusion pattern, B does not.
add_library(exclusion_plugA SHARED plugA.c)
set_target_properties(exclusion_plugA PROPERTIES OUTPUT_NAME plugA)
add_library(exclusion_plugB SHARED plugB.c)
set_target_properties(exclusion_plugB PROPERTIES OUTPUT_NAME plugB)

add_executable(exclusion_mutatee mutatee.c)
set_target_properties(exclusion_mutatee PROPERTIES OUTPUT_NAME mutatee)
target_link_libraries(exclusion_mutatee PRIVATE exclusion_toc ${CMAKE_DL_LIBS})
# Each test copies the mutatee into its own directory, where it must load the
# libtoc.so beside it: after a rewrite, that is the rewritten one.  A build-tree
# RPATH would load the original library instead.
set_target_properties(
  exclusion_mutatee
  PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN"
)

# So that a run by hand skips the live-process scenarios too; under ctest,
# REQUIRES live_process below skips them.
if(DYNINST_ENABLE_DYNAMIC_TESTS)
  set(_dynamic 1)
else()
  set(_dynamic 0)
endif()
dyninst_add_test_executable(
  exclusion_test
  SOURCE_FILES exclusion_test.cpp
  DEPS Dyninst::dyninstAPI Dyninst::parseAPI Dyninst::symtabAPI
  DEFINES
    ARTIFACT_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    DYNINST_ENABLE_DYNAMIC_TESTS=${_dynamic}
)
add_dependencies(
  exclusion_test
  exclusion_mutatee
  exclusion_toc
  exclusion_plugA
  exclusion_plugB
)

# create, attach and dlopen need a live process; the others only read and
# write files.
set(_file_scenarios rewrite rewrite-dep reopen callee)
set(_live_scenarios create attach dlopen)
foreach(_s IN LISTS _file_scenarios _live_scenarios)
  set(_requires)
  if(_s IN_LIST _live_scenarios)
    set(_requires live_process)
  endif()
  # Dyninst's runtime library, which every scenario needs.
  dyninst_add_test(
    dyninstAPI_analysis_exclusion_${_s}
    COMMAND exclusion_test ${_s}
    REQUIRES ${_requires}
    PROPERTIES
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ENVIRONMENT "DYNINSTAPI_RT_LIB=$<TARGET_FILE:Dyninst::dyninstAPI_RT>"
  )
endforeach()
