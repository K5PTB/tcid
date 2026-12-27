cmake_minimum_required(VERSION 3.16)
project(tcid VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(TCID_SANITIZE "Build with the address and undefined-behavior sanitizers" OFF)
option(TCID_SANITIZE_THREAD "Build with the thread sanitizer" OFF)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(HAMLIB REQUIRED IMPORTED_TARGET hamlib>=4.7.2)
pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)
# Its headers may include OpenSSL's, whose place only its CMake package knows.
find_package(libwebsockets CONFIG QUIET)

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-Wall -Wextra -Wshadow)
endif()
add_compile_definitions(_GNU_SOURCE)
if(APPLE)
  add_compile_definitions(_DARWIN_C_SOURCE)
endif()
if(TCID_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(TCID_SANITIZE_THREAD)
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

# Everything but the network and main(), so that the tests can use it.
add_library(tcidcore STATIC
  src/config.c src/cw.c src/map.c src/origin.c src/proto.c src/radio.c
  src/state.c src/tci.c src/txlock.c src/util.c)
target_include_directories(tcidcore PUBLIC src)
target_link_libraries(tcidcore PUBLIC PkgConfig::HAMLIB Threads::Threads)
if(UNIX)
  target_link_libraries(tcidcore PUBLIC m)
endif()

add_executable(tcid src/main.c src/server.c)
target_compile_definitions(tcid PRIVATE TCID_VERSION="${PROJECT_VERSION}")
target_link_libraries(tcid PRIVATE tcidcore PkgConfig::LWS)
target_include_directories(tcid SYSTEM PRIVATE ${LIBWEBSOCKETS_INCLUDE_DIRS})
install(TARGETS tcid RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
