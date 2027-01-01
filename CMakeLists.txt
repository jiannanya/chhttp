cmake_minimum_required(VERSION 3.25)
# The vcpkg toolchain resolves manifest features during project().
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND CHTCP_BACKEND STREQUAL "native"
   AND NOT DEFINED VCPKG_MANIFEST_NO_DEFAULT_FEATURES)
  set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON)
endif()
project(chhttp VERSION 0.4.0 LANGUAGES CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(CHHTTP_BUILD_TESTS "Build the chhttp test suite" ON)
option(CHHTTP_BUILD_EXAMPLES "Build chhttp examples" ON)
option(CHHTTP_BUILD_BENCHMARKS "Build repeatable performance/memory benchmarks" OFF)
option(CHHTTP_ENABLE_TLS "Enable TLS through OpenSSL" ON)
option(CHHTTP_ENABLE_COMPRESSION "Enable gzip/deflate, Brotli and Zstd" ON)
option(CHHTTP_ENABLE_LTO "Compile the static library with link-time optimization" OFF)

# Use the exact transport revision tested with this checkout by default.
# Offline builds can provide FETCHCONTENT_SOURCE_DIR_CHTCP or an installed package.
option(CHHTTP_USE_SYSTEM_CHTCP "Use an installed chtcp package" OFF)
if(NOT TARGET chtcp::chtcp)
  if(CHHTTP_USE_SYSTEM_CHTCP)
    find_package(chtcp 0.2.0 CONFIG REQUIRED)
  else()
    include(FetchContent)
    # Preserve chhttp's default backend independently of standalone chtcp.
    set(CHTCP_BACKEND "libuv" CACHE STRING "Event backend (libuv or native)")
    set(CHTCP_ENABLE_TLS ${CHHTTP_ENABLE_TLS})
    FetchContent_Declare(chtcp
      GIT_REPOSITORY https://github.com/jiannanya/chtcp.git
      GIT_TAG 16632ecd43f6ca35a94cdcce483818949a35a746)
    FetchContent_MakeAvailable(chtcp)
  endif()
endif()
get_target_property(chtcp_definitions chtcp::chtcp INTERFACE_COMPILE_DEFINITIONS)
if(CHHTTP_ENABLE_TLS AND NOT "CHTCP_HAS_TLS=1" IN_LIST chtcp_definitions)
  message(FATAL_ERROR "CHHTTP_ENABLE_TLS requires chtcp built with CHTCP_ENABLE_TLS=ON")
endif()
# The protocol adapter embeds transport handles. Record the backend so the
# installed archive cannot silently link to a different handle layout.
set(chhttp_tcp_backend libuv)
if("CHTCP_NATIVE=1" IN_LIST chtcp_definitions)
  set(chhttp_tcp_backend native)
endif()
if(DEFINED CHTCP_BACKEND AND NOT CHTCP_BACKEND STREQUAL chhttp_tcp_backend)
  message(FATAL_ERROR "Selected chtcp uses ${chhttp_tcp_backend}, requested ${CHTCP_BACKEND}")
endif()
find_package(OpenSSL REQUIRED)

if(CHHTTP_ENABLE_COMPRESSION)
  find_package(ZLIB REQUIRED)
  find_package(zstd CONFIG REQUIRED)
  include(cmake/chhttpFindBrotli.cmake)
  if(NOT chhttp_BROTLI_FOUND)
    message(FATAL_ERROR
      "Brotli was not found. Install Brotli, set CHHTTP_ENABLE_COMPRESSION=OFF, "
      "or provide its installation through CMAKE_PREFIX_PATH or vcpkg.")
  endif()
endif()

add_library(chhttp STATIC
  src/common.cpp
  src/runtime.cpp
  src/protocol.cpp
  src/streaming_body.cpp
  src/server.cpp
  src/client.cpp
  src/sse.cpp
)
add_library(chhttp::chhttp ALIAS chhttp)

target_compile_features(chhttp PUBLIC cxx_std_20)
target_include_directories(chhttp
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(chhttp PUBLIC
  chtcp::chtcp
  OpenSSL::Crypto
)
target_compile_definitions(chhttp PUBLIC CHHTTP_HAS_CRYPTO=1)

if(CHHTTP_ENABLE_TLS)
  target_compile_definitions(chhttp PUBLIC CHHTTP_HAS_TLS=1)
  target_link_libraries(chhttp PUBLIC OpenSSL::SSL)
endif()

if(CHHTTP_ENABLE_COMPRESSION)
  target_compile_definitions(chhttp PUBLIC CHHTTP_HAS_COMPRESSION=1)
  target_link_libraries(chhttp PRIVATE
    ZLIB::ZLIB
    unofficial::brotli::brotlidec
    unofficial::brotli::brotlienc
    zstd::libzstd
  )
endif()

if(WIN32)
  target_compile_definitions(chhttp PUBLIC _WIN32_WINNT=0x0A00)
  target_compile_definitions(chhttp PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
  target_link_libraries(chhttp PUBLIC ws2_32 crypt32)
endif()

if(MSVC)
  target_compile_options(chhttp PRIVATE /W4 /permissive- /utf-8 /Zc:preprocessor)
else()
  target_compile_options(chhttp PRIVATE -Wall -Wextra -Wpedantic)
endif()

set_target_properties(chhttp PROPERTIES
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR}
  EXPORT_NAME chhttp
)

# Portable LTO: CMake maps this to MSVC /GL+/LTCG and GCC/Clang -flto, so no
# architecture- or compiler-specific flags are needed.
if(CHHTTP_ENABLE_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT CHHTTP_IPO_SUPPORTED OUTPUT CHHTTP_IPO_ERROR)
  if(CHHTTP_IPO_SUPPORTED)
    set_property(TARGET chhttp PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    message(WARNING "Link-time optimization was requested but is unsupported: ${CHHTTP_IPO_ERROR}")
  endif()
endif()

if(CHHTTP_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

if(CHHTTP_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(CHHTTP_BUILD_BENCHMARKS)
  add_executable(chhttp_benchmarks benchmarks/benchmark.cpp)
  target_link_libraries(chhttp_benchmarks PRIVATE chhttp::chhttp)
  # Keep allocation instrumentation out of the timing executable.
  add_executable(chhttp_allocations EXCLUDE_FROM_ALL benchmarks/allocations.cpp)
  target_link_libraries(chhttp_allocations PRIVATE chhttp::chhttp)
  if(WIN32)
    target_link_libraries(chhttp_benchmarks PRIVATE psapi)
    target_compile_definitions(chhttp_benchmarks PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()
endif()

install(TARGETS chhttp EXPORT chhttpTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT chhttpTargets
  FILE chhttpTargets.cmake
  NAMESPACE chhttp::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/chhttp
)
configure_package_config_file(cmake/chhttpConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/chhttpConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/chhttp
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/chhttpConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/chhttpConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/chhttpConfigVersion.cmake
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/chhttpFindBrotli.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/chhttp
)
