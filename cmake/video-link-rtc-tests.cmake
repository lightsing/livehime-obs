# The official RTC module runs in a separate libobs frontend. Never place this
# frontend DLL beside obs64.exe or load it into the user's OBS process.
add_library(livehime-rtc-frontend SHARED src/rtc-host/frontend.cpp src/rtc-host/frontend.hpp)
target_link_libraries(livehime-rtc-frontend PRIVATE OBS::libobs)
target_include_directories(livehime-rtc-frontend PRIVATE "${OBS_SOURCE_ROOT}/frontend/api")
target_compile_definitions(livehime-rtc-frontend PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(livehime-rtc-frontend PROPERTIES OUTPUT_NAME obs-frontend-api PREFIX ""
  AUTOMOC OFF
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/rtc/$<CONFIG>")
add_executable(livehime-video-link-rtc-host src/rtc-host/main.cpp src/rtc-host/wire.hpp)
target_sources(livehime-video-link-rtc-host PRIVATE src/rtc-host/native-listener.cpp src/rtc-host/native-commands.cpp)
target_include_directories(livehime-video-link-rtc-host PRIVATE src/rtc-host "${OBS_SOURCE_ROOT}/frontend/api")
target_link_libraries(livehime-video-link-rtc-host PRIVATE livehime-rtc-frontend OBS::libobs Qt6::Core Qt6::Gui)
target_compile_definitions(livehime-video-link-rtc-host PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(livehime-video-link-rtc-host PROPERTIES
  AUTOMOC OFF
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/rtc/$<CONFIG>")
foreach(target IN ITEMS livehime-rtc-frontend livehime-video-link-rtc-host)
  target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /EHsc)
endforeach()
install(TARGETS livehime-rtc-frontend livehime-video-link-rtc-host
  RUNTIME DESTINATION data/obs-plugins/livehime-obs/rtc)
add_dependencies(livehime-obs livehime-video-link-rtc-host)

if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(LIVEHIME_RTC_TEST_RUNTIME "$ENV{LIVEHIME_RTC_TEST_RUNTIME}" CACHE PATH "Optional official Livehime 5.15.0.7025 runtime for offline RTC tests")
  set(LIVEHIME_RTC_TEST_CURRENT_RUNTIME "$ENV{LIVEHIME_RTC_TEST_CURRENT_RUNTIME}" CACHE PATH "Optional official Livehime 8.15.0.11311 runtime for native SDK initialization, media and lifecycle offline tests")
  add_executable(video-link-rtc-test tests/video-link-rtc-test.cpp src/video-link-rtc.cpp src/video-link-rtc.hpp)
  target_include_directories(video-link-rtc-test PRIVATE src)
  target_link_libraries(video-link-rtc-test PRIVATE OBS::libobs Qt6::Core Qt6::Gui)
  target_compile_definitions(video-link-rtc-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(video-link-rtc-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
  set_target_properties(video-link-rtc-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/rtc/$<CONFIG>")
  add_dependencies(video-link-rtc-test livehime-video-link-rtc-host)
  add_test(NAME video-link-rtc-grant COMMAND video-link-rtc-test)
  add_test(NAME video-link-rtc-runtime COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/video-link-rtc-host-test.py"
    "$<TARGET_FILE:livehime-video-link-rtc-host>" "${LIVEHIME_RTC_TEST_RUNTIME}" "${OBS_ROOT}")
  set_tests_properties(video-link-rtc-runtime PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
  add_test(NAME video-link-rtc-current-module COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/video-link-rtc-module-test.py"
    "$<TARGET_FILE:livehime-video-link-rtc-host>" "${LIVEHIME_RTC_TEST_CURRENT_RUNTIME}" "${OBS_ROOT}")
  set_tests_properties(video-link-rtc-current-module PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
  if(NOT LIVEHIME_RTC_TEST_CURRENT_RUNTIME STREQUAL "")
    add_test(NAME video-link-rtc-current-availability COMMAND video-link-rtc-test "${LIVEHIME_RTC_TEST_CURRENT_RUNTIME}")
    set_tests_properties(video-link-rtc-current-availability PROPERTIES TIMEOUT 20
      ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
  endif()
  set_tests_properties(video-link-rtc-grant PROPERTIES TIMEOUT 15
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
  if(NOT LIVEHIME_RTC_TEST_RUNTIME STREQUAL "")
    add_test(NAME video-link-rtc-availability COMMAND video-link-rtc-test "${LIVEHIME_RTC_TEST_RUNTIME}")
    set_tests_properties(video-link-rtc-availability PROPERTIES TIMEOUT 20
      ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${OBS_ROOT}/bin/64bit")
  endif()
endif()
