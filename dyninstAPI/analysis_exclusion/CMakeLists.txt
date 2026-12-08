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
# The copy made in each test directory must load the libtoc.so beside it, and
# in particular the *rewritten* one.  CMake would otherwise bake the build tree
# into RPATH, and DT_RPATH is searched before LD_LIBRARY_PATH, so the pristine
# library would win and the rewriting tests would silently prove nothing.
set_target_properties(
  exclusion_mutatee
  PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN"
)

# For a run of every scenario from the command line; ctest skips the
# live-process tests itself (REQUIRES live_process below)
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

# create, attach and dlopen drive a live process and so need ProcControl.
# rewrite, rewrite-dep and reopen only open and rewrite files on disk.
# When dynamic tests are off, the live-process tests are still registered and
# report themselves skipped (REQUIRES live_process).
set(_file_scenarios rewrite rewrite-dep reopen)
set(_live_scenarios create attach dlopen)
foreach(_s IN LISTS _file_scenarios _live_scenarios)
  set(_requires)
  if(_s IN_LIST _live_scenarios)
    set(_requires live_process)
  endif()
  # Ask the imported target for the runtime library rather than deriving a
  # path from Dyninst_DIR: the library directory is not always two levels
  # above the config directory, and the unversioned .so symlink is not always
  # installed.
  dyninst_add_test(
    dyninstAPI_analysis_exclusion_${_s}
    COMMAND exclusion_test ${_s}
    REQUIRES ${_requires}
    PROPERTIES
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
      ENVIRONMENT "DYNINSTAPI_RT_LIB=$<TARGET_FILE:Dyninst::dyninstAPI_RT>"
  )
endforeach()
