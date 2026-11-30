if(BUILD_TESTING)
  add_executable(video-link-session-test tests/video-link-session-test.cpp
    src/video-link-session.cpp src/video-link-session.hpp src/protocol.cpp src/protocol.hpp)
  target_include_directories(video-link-session-test PRIVATE src)
  target_link_libraries(video-link-session-test PRIVATE Qt6::Core Qt6::Network)
  target_compile_options(video-link-session-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  add_test(NAME video-link-session COMMAND video-link-session-test)
  set_tests_properties(video-link-session PROPERTIES TIMEOUT 20
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
endif()
