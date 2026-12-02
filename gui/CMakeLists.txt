cmake_minimum_required(VERSION 3.21)
project(nocry-vm-gui VERSION 0.1.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTORCC ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets Concurrent OpenGLWidgets)

# Qt (up to at least 6.8) links Apple's AGL framework, which current macOS SDKs no longer ship
if(APPLE AND TARGET WrapOpenGL::WrapOpenGL)
  get_target_property(_gl_libs WrapOpenGL::WrapOpenGL INTERFACE_LINK_LIBRARIES)
  if(_gl_libs)
    list(FILTER _gl_libs EXCLUDE REGEX "AGL")
    set_target_properties(WrapOpenGL::WrapOpenGL PROPERTIES INTERFACE_LINK_LIBRARIES "${_gl_libs}")
  endif()
endif()

# nocry-vm-core through its C interface (host/ffi), built by cargo
set(NVM_HOST ${CMAKE_SOURCE_DIR}/../host)
# (NVM_CARGO_TARGET: another cargo target directory, for a build that must not replace host/target's programs)
set(NVM_CARGO_TARGET ${NVM_HOST}/target CACHE PATH "cargo's target directory for the host library")
set(NVM_FFI_LIB ${NVM_CARGO_TARGET}/release/${CMAKE_STATIC_LIBRARY_PREFIX}nocry_vm_ffi${CMAKE_STATIC_LIBRARY_SUFFIX})
# always ask cargo (it is a no-op when nothing changed), so library edits reach the window
add_custom_target(nvm_ffi_build
  COMMAND cargo build --release --target-dir ${NVM_CARGO_TARGET} -p nocry-vm-ffi -p nocry-vm
  WORKING_DIRECTORY ${NVM_HOST}
  BYPRODUCTS ${NVM_FFI_LIB}
  COMMENT "cargo build nocry-vm-ffi" VERBATIM)

set(SOURCES main.cpp widgets.h view3d.h terminal.h files.h klipperlog.h tweaks.h resources.qrc)
if(WIN32)
  list(APPEND SOURCES packaging/nocry-vm.rc)
endif()
if(APPLE)
  # packaging/nocry-vm.icns is generated from nocry-vm-1024.png by the release workflow
  if(EXISTS ${CMAKE_SOURCE_DIR}/packaging/nocry-vm.icns)
    set(ICNS ${CMAKE_SOURCE_DIR}/packaging/nocry-vm.icns)
    set_source_files_properties(${ICNS} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    list(APPEND SOURCES ${ICNS})
  endif()
endif()

qt_add_executable(nocry-vm-gui WIN32 MACOSX_BUNDLE ${SOURCES})
add_dependencies(nocry-vm-gui nvm_ffi_build)
target_compile_definitions(nocry-vm-gui PRIVATE NOCRY_VM_VERSION="${PROJECT_VERSION}")
target_include_directories(nocry-vm-gui PRIVATE ${NVM_HOST}/ffi/include)
target_link_libraries(nocry-vm-gui PRIVATE Qt6::Widgets Qt6::Concurrent Qt6::OpenGLWidgets ${NVM_FFI_LIB})
if(APPLE)
  set_target_properties(nocry-vm-gui PROPERTIES
    OUTPUT_NAME nocry-vm
    MACOSX_BUNDLE_BUNDLE_NAME nocry-vm
    MACOSX_BUNDLE_GUI_IDENTIFIER io.github.destinal.nocry-vm
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE_ICON_FILE nocry-vm.icns)
  target_link_libraries(nocry-vm-gui PRIVATE "-framework IOKit" "-framework CoreFoundation" "-framework Security" objc iconv)
elseif(WIN32)
  target_link_libraries(nocry-vm-gui PRIVATE ws2_32 userenv ntdll bcrypt advapi32 synchronization dbghelp setupapi ole32 iphlpapi)
else()
  target_link_libraries(nocry-vm-gui PRIVATE usb-1.0 pthread dl m)
endif()
