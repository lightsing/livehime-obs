if(BUILD_TESTING)
  add_executable(video-link-audio-test tests/video-link-audio-test.cpp
    src/video-link-audio.cpp src/video-link-audio.hpp)
  target_include_directories(video-link-audio-test PRIVATE src)
  target_link_libraries(video-link-audio-test PRIVATE Qt6::Core OBS::libobs)
  target_compile_definitions(video-link-audio-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN LIVEHIME_AUDIO_OFFLINE_TEST)
  target_compile_options(video-link-audio-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  add_test(NAME video-link-audio-isolation COMMAND video-link-audio-test
    "${OBS_ROOT}/data/libobs" "${OBS_ROOT}/bin/64bit/libobs-d3d11.dll")
  set_tests_properties(video-link-audio-isolation PROPERTIES TIMEOUT 40 SKIP_RETURN_CODE 77
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
endif()
