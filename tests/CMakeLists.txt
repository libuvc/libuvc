add_executable(test_enumerating_devices)
target_sources(test_enumerating_devices PRIVATE test-enumerating-devices.c)
target_link_libraries(test_enumerating_devices uvc)

add_test(NAME test_enumerating_devices COMMAND test_enumerating_devices)

if(APPLE)
  add_executable(test_mach_time test-mach-time.c)
  target_include_directories(test_mach_time PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
  add_test(NAME test_mach_time COMMAND test_mach_time)
endif()
