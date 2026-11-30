if(BUILD_TESTING)
  add_executable(video-link-friends-test tests/video-link-friends-test.cpp
    src/video-link-friends.cpp src/video-link-friends.hpp src/protocol.cpp src/protocol.hpp)
  target_include_directories(video-link-friends-test PRIVATE src)
  target_link_libraries(video-link-friends-test PRIVATE Qt6::Core Qt6::Network)
  target_compile_options(video-link-friends-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  add_test(NAME video-link-friends COMMAND video-link-friends-test)
  set_tests_properties(video-link-friends PROPERTIES TIMEOUT 15
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
endif()
