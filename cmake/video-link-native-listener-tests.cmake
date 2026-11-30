if(BUILD_TESTING)
  add_executable(video-link-native-listener-test tests/video-link-native-listener-test.cpp
    src/rtc-host/native-listener.cpp src/rtc-host/native-listener.hpp)
  target_include_directories(video-link-native-listener-test PRIVATE src/rtc-host)
  target_compile_definitions(video-link-native-listener-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(video-link-native-listener-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  add_test(NAME video-link-native-listener COMMAND video-link-native-listener-test)
  set_tests_properties(video-link-native-listener PROPERTIES TIMEOUT 15)
endif()
