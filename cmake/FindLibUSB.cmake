#[==============================================[
FindLibUSB
-----------

Searching libusb-1.0 library and creating imported
target LibUSB::LibUSB

pkg-config gives the hints when it is there; without it (Visual Studio),
set CMAKE_PREFIX_PATH, or LibUSB_INCLUDE_DIR and LibUSB_LIBRARY, to the
libusb headers and import library.

#]==============================================]

if (NOT TARGET LibUSB::LibUSB)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(PC_LibUSB QUIET libusb-1.0)
  endif()

  find_path(LibUSB_INCLUDE_DIR
    NAMES libusb.h
    HINTS ${PC_LibUSB_INCLUDE_DIRS}
    PATH_SUFFIXES libusb-1.0
  )
  find_library(LibUSB_LIBRARY
    NAMES ${PC_LibUSB_LIBRARIES} usb-1.0 libusb-1.0
    HINTS ${PC_LibUSB_LIBDIR} ${PC_LibUSB_LIBRARY_DIRS}
  )

  include(FindPackageHandleStandardArgs)
  find_package_handle_standard_args(LibUSB
    REQUIRED_VARS LibUSB_LIBRARY LibUSB_INCLUDE_DIR
    VERSION_VAR PC_LibUSB_VERSION
  )

  if(LibUSB_FOUND)
    add_library(LibUSB::LibUSB UNKNOWN IMPORTED)
    set_target_properties(LibUSB::LibUSB PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "${LibUSB_INCLUDE_DIR}"
      IMPORTED_LINK_INTERFACE_LANGUAGES "C"
      IMPORTED_LOCATION "${LibUSB_LIBRARY}"
    )
  endif()
endif()
