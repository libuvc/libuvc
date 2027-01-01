cmake_minimum_required(VERSION 3.21)
project(libuvc
  VERSION 0.0.10
  LANGUAGES C
)

# Additional search scripts path for libusb-1.0, libjpeg, OpenCV
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_LIST_DIR}/cmake)

# Xcode and Visual Studio do not using CMAKE_BUILD_TYPE cache variable
# so we use Release build type only with single configuration generators.
if (NOT CMAKE_CONFIGURATION_TYPES)
  if(NOT CMAKE_BUILD_TYPE)
    message(STATUS "No build type selected, default to Release")
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "" FORCE)
  endif()
endif()

if(NOT CMAKE_BUILD_TARGET)
    message(STATUS "No target type selected, default to both shared and static library")
    set(CMAKE_BUILD_TARGET "Both" CACHE STRING "" FORCE)
endif()

option(BUILD_EXAMPLE "Build example program" ON)
option(BUILD_TEST "Build test program" OFF)
option(ENABLE_UVC_DEBUGGING "Enable UVC debugging" OFF)
option(DISABLE_JPEG "Disable JPEG support" OFF)
option(ENABLE_WARNINGS "Build with a common set of compiler warnings enabled" ON)
option(WARNINGS_AS_ERRORS "Turn compiler warnings into errors (used by CI)" OFF)
option(BUILD_TESTING "Build the unit tests" OFF)
option(BUILD_FUZZERS "Build the libFuzzer targets (requires clang)" OFF)
option(ENABLE_SANITIZERS "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(LIBUVC_INSTALL "Generate the install rules" ON)
set(LIBUVC_NUM_TRANSFER_BUFS "" CACHE STRING
  "Number of transfers queued per stream (empty: 100, or 20 on macOS)")
set(LIBUVC_PACKETS_PER_TRANSFER_MAX "" CACHE STRING
  "Maximum isochronous packets per transfer (empty: 32); lower it if streaming fails with ENOMEM, e.g. on Android")

# Applied to every target defined below, including the example and test
# programs. Kept off for MSVC, which does not understand these flags.
if(ENABLE_WARNINGS AND NOT MSVC)
  add_compile_options(-Wall -Wextra)
endif()
if(WARNINGS_AS_ERRORS)
  if(MSVC)
    add_compile_options(/WX)
  else()
    add_compile_options(-Werror)
  endif()
endif()

# Applied to the whole build, not just the tests: an out-of-bounds read
# inside the library is only caught if the library itself is instrumented.
if(ENABLE_SANITIZERS)
  set(uvc_sanitizer_flags -fsanitize=address,undefined -fno-omit-frame-pointer)
  add_compile_options(${uvc_sanitizer_flags})
  add_link_options(${uvc_sanitizer_flags})
endif()

set(libuvc_DESCRIPTION "A cross-platform library for USB video devices")
set(libuvc_URL "https://github.com/libuvc/libuvc")

set(SOURCES 
  src/ctrl.c
  src/ctrl-gen.c
  src/device.c
  src/diag.c
  src/frame.c
  src/init.c
  src/stream.c
  src/misc.c
)

find_package(LibUSB REQUIRED)

if(DISABLE_JPEG)
  message(STATUS "libuvc will not support JPEG decoding.")
else()
  # JpegPkg name to differ from shipped with CMake
  find_package(JpegPkg QUIET)
  if(JPEG_FOUND)
    message(STATUS "Building libuvc with JPEG support.")
    set(LIBUVC_HAS_JPEG TRUE)
    list(APPEND SOURCES src/frame-mjpeg.c)
  else()
    message(WARNING "JPEG not found. libuvc will not support JPEG decoding.")
  endif()
endif()

# libuvc uses pthreads everywhere: on Windows, MinGW's winpthreads, or pthreads4w with
# Visual Studio (vcpkg's "pthreads").
if(MSVC)
  find_package(PThreads4W REQUIRED)
  set(threads PThreads4W::PThreads4W)
else()
  set(CMAKE_THREAD_PREFER_PTHREAD TRUE)
  set(THREADS_PREFER_PTHREAD_FLAG TRUE)
  find_package(Threads REQUIRED)
  set(threads Threads::Threads)
endif()

if(${CMAKE_BUILD_TARGET} MATCHES "Shared")
  set(BUILD_UVC_SHARED TRUE)
elseif(${CMAKE_BUILD_TARGET} MATCHES "Static")
  set(BUILD_UVC_STATIC TRUE)
elseif(${CMAKE_BUILD_TARGET} MATCHES "Both")
  set(BUILD_UVC_SHARED TRUE)
  set(BUILD_UVC_STATIC TRUE)
else()
  message(FATAL_ERROR "Invalid build type ${CMAKE_BUILD_TARGET}" )
endif()

if(BUILD_UVC_SHARED)
  add_library(uvc SHARED ${SOURCES})
  set_target_properties(uvc PROPERTIES
    VERSION ${libuvc_VERSION}
    SOVERSION ${libuvc_VERSION_MAJOR}
    # Exported name of target within namespace LibUVC
    EXPORT_NAME UVCShared
    # The sources mark no exports: a Windows DLL exports every function then, as on
    # other platforms.
    WINDOWS_EXPORT_ALL_SYMBOLS ON
  )
  if(MSVC)
    # libuvc.dll and its import library libuvc.lib, as MinGW names them
    # (libuvc.dll, libuvc.dll.a) and like libusb-1.0.dll.
    set_target_properties(uvc PROPERTIES PREFIX lib IMPORT_PREFIX lib)
  endif()
  list(APPEND UVC_TARGETS uvc)
  if(NOT LibUVC_STATIC)  
    add_library(LibUVC::UVC ALIAS uvc)
  endif()
  # Aliases defined here available only if project included 
  # via addsubdirectory
  add_library(LibUVC::UVCShared ALIAS uvc)
endif()

if(BUILD_UVC_STATIC)
  add_library(uvc_static STATIC ${SOURCES})
  set_target_properties(uvc_static PROPERTIES
    OUTPUT_NAME uvc
    # Exported name of target within namespace LibUVC
    EXPORT_NAME UVCStatic
  )
  if(MSVC)
    set_target_properties(uvc_static PROPERTIES PREFIX lib)
    if(BUILD_UVC_SHARED)
      # The DLL's import library is libuvc.lib already.
      set_target_properties(uvc_static PROPERTIES OUTPUT_NAME uvc_static)
    endif()
  endif()
  list(APPEND UVC_TARGETS uvc_static)
  add_library(LibUVC::UVCStatic ALIAS uvc_static)
  if(LibUVC_STATIC)
    add_library(LibUVC::UVC ALIAS uvc_static)
  endif()
endif()

configure_file(include/libuvc/libuvc_config.h.in
  include/libuvc/libuvc_config.h
  @ONLY
)

foreach(target_name IN LISTS UVC_TARGETS)
  target_include_directories(${target_name}
    PUBLIC
      # Different paths for includes for build and install phase supported 
      # via INSTALL_INTERFACE and BUILD_INTERFACE generator expressions.
      $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/include>
      $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
      $<INSTALL_INTERFACE:include>
  )
  target_link_libraries(${target_name}
    # libusb-1.0 used internally so we link to it privately.
    PRIVATE LibUSB::LibUSB ${threads}
  )
  if(JPEG_FOUND)
    target_link_libraries(${target_name}
      PRIVATE JPEG::JPEG
    )
  endif()
  set_target_properties(${target_name} PROPERTIES
      PUBLIC_HEADER "include/libuvc/libuvc.h;${CMAKE_CURRENT_BINARY_DIR}/include/libuvc/libuvc_config.h"
  )
  foreach(tuning IN ITEMS LIBUVC_NUM_TRANSFER_BUFS LIBUVC_PACKETS_PER_TRANSFER_MAX)
    if(NOT "${${tuning}}" STREQUAL "")
      target_compile_definitions(${target_name}
        PRIVATE
          ${tuning}=${${tuning}}
      )
    endif()
  endforeach()
  if(ENABLE_UVC_DEBUGGING)
    target_compile_definitions(${target_name}
      PRIVATE
        UVC_DEBUGGING
    )
    # UVC_DEBUG goes to logcat on Android and to stderr elsewhere, so only
    # Android needs liblog. Looking it up unconditionally left non-Android
    # builds linking against log-lib-NOTFOUND.
    if(ANDROID)
      find_library(
              log-lib
              log
      )
      target_link_libraries(
              ${target_name}
              PRIVATE
              ${log-lib}
      )
    endif()
  endif()
endforeach()

if(BUILD_EXAMPLE)
  add_executable(example src/example.c)
  target_link_libraries(example
    PRIVATE
      LibUVC::UVC
      ${threads}
  )
endif()

if(BUILD_TEST)
  # Only the test program is C++; the library itself is C, so do not
  # require a C++ compiler unless the test is actually built.
  enable_language(CXX)

  # OpenCV defines targets with transitive dependencies not with namespaces but using opencv_ prefix. 
  # This targets provide necessary include directories and linked flags.
  find_package(OpenCVPkg REQUIRED
    COMPONENTS
      opencv_core
      opencv_highgui
  )

  add_executable(uvc_test src/test.cxx)
  target_link_libraries(uvc_test
    PRIVATE
      LibUVC::UVC
      opencv_core
      opencv_highgui
  )
endif()

if(BUILD_TESTING)
  # enable_language(CXX) happens inside test/, so a build with
  # BUILD_TESTING=OFF never requires a C++ compiler.
  enable_testing()
  add_subdirectory(test)
endif()


# A parent project that uses libuvc with add_subdirectory() and builds libusb
# itself, providing it as a target of its own, has to turn LIBUVC_INSTALL off:
# the exported targets can only depend on IMPORTED targets, like the ones the
# find modules create, and CMake refuses to generate the build otherwise.
if(LIBUVC_INSTALL)
  include(GNUInstallDirs)
  set(CMAKE_INSTALL_CMAKEDIR ${CMAKE_INSTALL_LIBDIR}/cmake/libuvc)

  install(
    TARGETS ${UVC_TARGETS}
    EXPORT libuvcTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libuvc
  )

  install(EXPORT libuvcTargets
    FILE libuvcTargets.cmake
    NAMESPACE LibUVC::
    DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
  )

  install(FILES 
      cmake/FindLibUSB.cmake
      cmake/FindJpegPkg.cmake
    DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
  )

  include(CMakePackageConfigHelpers)
  write_basic_package_version_file(libuvcConfigVersion.cmake
    COMPATIBILITY AnyNewerVersion
  )

  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/libuvcConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
  )

  if(JPEG_FOUND)
    # If we have used JPEG library we need to 
    # add linker flag for it in config file for pkgconfig
    set(PKGCONFIG_JPEG_LDFLAG "-ljpeg")
  endif()

  configure_file(libuvc.pc.in
    ${PROJECT_BINARY_DIR}/libuvc.pc
    @ONLY
  )

  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/libuvc.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
  )

  install(FILES libuvcConfig.cmake
    DESTINATION ${CMAKE_INSTALL_CMAKEDIR}
  )
endif()
