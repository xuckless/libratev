# libratev with CMake: add_subdirectory(libratev) and link ratev, or install it and
# find it with pkg-config. The Makefile has the tests and the proofs. The library has the
# work-stealing deque too (deque.c, ratev_deque.h; docs/DEQUE.md).
cmake_minimum_required(VERSION 3.16)

# The version is ratev.h's.
file(STRINGS ratev.h major REGEX "^#define RATEV_DRIVER_VERSION_MAJOR")
file(STRINGS ratev.h minor REGEX "^#define RATEV_DRIVER_VERSION_MINOR")
string(REGEX MATCH "[0-9]+$" major "${major}")
string(REGEX MATCH "[0-9]+$" minor "${minor}")
project(libratev VERSION ${major}.${minor} LANGUAGES C)

option(BUILD_SHARED_LIBS "Build libratev as a shared library" OFF)

# The backend by OS, as the Makefile picks it.
if(WIN32)
    set(backend iocp.c)
    set(libs ws2_32 ntdll)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(backend uring.c epoll.c posix.c)
elseif(CMAKE_SYSTEM_NAME MATCHES "Darwin|BSD")
    set(backend kqueue.c posix.c)
else()
    message(FATAL_ERROR "no libratev backend for ${CMAKE_SYSTEM_NAME} yet (docs/CONTRACT.md, \"Writing a backend\")")
endif()

find_package(Threads REQUIRED)
add_library(ratev common.c socket.c version.c deque.c ${backend})
set_target_properties(ratev PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON PUBLIC_HEADER "ratev.h;ratev_deque.h"
    VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR})
target_compile_options(ratev PRIVATE -Wall -Wextra)
target_include_directories(ratev PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}> $<INSTALL_INTERFACE:include>)
target_link_libraries(ratev PUBLIC Threads::Threads ${libs})
add_library(libratev::ratev ALIAS ratev)

include(GNUInstallDirs)
install(TARGETS ratev)
set(LIBDIR ${CMAKE_INSTALL_FULL_LIBDIR})
set(INCLUDEDIR ${CMAKE_INSTALL_FULL_INCLUDEDIR})
set(VERSION ${PROJECT_VERSION})
list(TRANSFORM libs PREPEND "-l" OUTPUT_VARIABLE LIBS)
list(JOIN LIBS " " LIBS)
configure_file(libratev.pc.in libratev.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/libratev.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
