target_link_libraries(livehime-obs PRIVATE wintrust)
if(BUILD_TESTING)
  add_executable(video-link-runtime-test tests/video-link-runtime-test.cpp
    src/video-link-runtime-acquisition.cpp src/video-link-runtime-acquisition.hpp)
  target_include_directories(video-link-runtime-test PRIVATE src "${GOIM_DEPS}/zlib-1.4" "${CMAKE_BINARY_DIR}/goim-zlib")
  target_link_libraries(video-link-runtime-test PRIVATE Qt6::Core Qt6::Network zlibstatic crypt32 wintrust)
  target_compile_definitions(video-link-runtime-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(video-link-runtime-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  add_test(NAME video-link-runtime-acquisition COMMAND video-link-runtime-test)
  set_tests_properties(video-link-runtime-acquisition PROPERTIES TIMEOUT 40
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
endif()
