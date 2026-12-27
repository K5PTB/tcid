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
pkg_check_modules(HAMLIB REQUIRED IMPORTED_TARGET hamlib>=4.6.2)
pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)
# Its headers may include OpenSSL's, whose place only its CMake package knows.
find_package(libwebsockets CONFIG QUIET)

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-Wall -Wextra -Wshadow)
endif()
add_compile_definitions(_GNU_SOURCE)
if(WIN32)
  # Windows 10, for WSAPoll and the keepalive settings.
  add_compile_definitions(_WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN)
endif()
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

# Sound devices. The parts of miniaudio that tcid doesn't use are left out; it
# loads the system's sound libraries itself when it runs.
add_library(miniaudio STATIC third_party/miniaudio/miniaudio.c)
target_include_directories(miniaudio SYSTEM PUBLIC third_party/miniaudio)
target_compile_definitions(miniaudio PUBLIC
  MA_NO_DECODING MA_NO_ENCODING MA_NO_GENERATION MA_NO_RESOURCE_MANAGER
  MA_NO_NODE_GRAPH MA_NO_ENGINE MA_ENABLE_ONLY_SPECIFIC_BACKENDS
  MA_ENABLE_COREAUDIO MA_ENABLE_WASAPI MA_ENABLE_ALSA MA_ENABLE_PULSEAUDIO)
target_compile_options(miniaudio PRIVATE -w)
target_link_libraries(miniaudio PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
if(UNIX)
  target_link_libraries(miniaudio PUBLIC m)
endif()

# Everything but the network and main(), so that the tests can use it.
add_library(tcidcore STATIC
  src/audio.c src/config.c src/cw.c src/flex.c src/map.c src/net.c
  src/origin.c src/pipe.c src/proto.c src/radio.c src/resample.c src/sound.c src/state.c
  src/stream.c src/tci.c src/txlock.c src/util.c)
target_include_directories(tcidcore PUBLIC src)
target_link_libraries(tcidcore PUBLIC PkgConfig::HAMLIB Threads::Threads
  miniaudio)
if(UNIX)
  target_link_libraries(tcidcore PUBLIC m)
elseif(WIN32)
  target_link_libraries(tcidcore PUBLIC ws2_32 winmm)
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
