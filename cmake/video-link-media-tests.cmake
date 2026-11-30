if(BUILD_TESTING)
  add_executable(video-link-media-test tests/video-link-media-test.cpp
    src/video-link-media.cpp src/video-link-media.hpp)
  target_include_directories(video-link-media-test PRIVATE src)
  target_link_libraries(video-link-media-test PRIVATE Qt6::Core Qt6::Gui OBS::libobs)
  target_compile_definitions(video-link-media-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(video-link-media-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  add_test(NAME video-link-media-render COMMAND video-link-media-test
    "${OBS_ROOT}/data/libobs" "${OBS_ROOT}/bin/64bit/libobs-d3d11.dll")
  set_tests_properties(video-link-media-render PROPERTIES TIMEOUT 40 SKIP_RETURN_CODE 77
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
endif()
