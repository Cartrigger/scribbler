# Builds the picture test of the 3D view on its own: view3d-test ID OUT.png [ke|k1] [view] [bare] [height]
cmake_minimum_required(VERSION 3.21)
project(view3d-test LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets OpenGLWidgets)

# Qt (up to at least 6.8) links Apple's AGL framework, which current macOS SDKs no longer ship
if(APPLE AND TARGET WrapOpenGL::WrapOpenGL)
  get_target_property(_gl_libs WrapOpenGL::WrapOpenGL INTERFACE_LINK_LIBRARIES)
  if(_gl_libs)
    list(FILTER _gl_libs EXCLUDE REGEX "AGL")
    set_target_properties(WrapOpenGL::WrapOpenGL PROPERTIES INTERFACE_LINK_LIBRARIES "${_gl_libs}")
  endif()
endif()

# scribbler-core through its C interface (host/ffi); built by cargo beforehand, not from here
set(NVM_HOST ${CMAKE_SOURCE_DIR}/../../host)
set(NVM_FFI_LIB ${NVM_HOST}/target/release/${CMAKE_STATIC_LIBRARY_PREFIX}scribbler_ffi${CMAKE_STATIC_LIBRARY_SUFFIX})

qt_add_executable(view3d-test ../view3d_test.cpp ../view3d.h)
target_include_directories(view3d-test PRIVATE ${NVM_HOST}/ffi/include ${CMAKE_SOURCE_DIR}/..)
target_link_libraries(view3d-test PRIVATE Qt6::Widgets Qt6::OpenGLWidgets ${NVM_FFI_LIB})
if(APPLE)
  target_link_libraries(view3d-test PRIVATE "-framework IOKit" "-framework CoreFoundation" "-framework Security" objc iconv)
elseif(WIN32)
  target_link_libraries(view3d-test PRIVATE ws2_32 userenv ntdll bcrypt advapi32 synchronization dbghelp setupapi ole32 iphlpapi)
else()
  target_link_libraries(view3d-test PRIVATE usb-1.0 pthread dl m)
endif()
