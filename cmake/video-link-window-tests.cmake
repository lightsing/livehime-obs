if(BUILD_TESTING)
  add_executable(video-link-window-test tests/video-link-window-test.cpp
    src/video-link-window.cpp src/video-link-window.hpp src/video-link-session.cpp src/video-link-session.hpp
    src/video-link-friends.cpp src/video-link-friends.hpp
    src/protocol.cpp src/protocol.hpp)
  target_include_directories(video-link-window-test PRIVATE src)
  target_link_libraries(video-link-window-test PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network)
  target_compile_options(video-link-window-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  add_test(NAME video-link-window COMMAND video-link-window-test)
  set_tests_properties(video-link-window PROPERTIES TIMEOUT 30
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit"
    ENVIRONMENT "QT_QPA_PLATFORM=minimal;QT_QPA_PLATFORM_PLUGIN_PATH=${LIVEHIME_DEPS_ROOT}/qt6-2026-10-23/plugins/platforms")
endif()
