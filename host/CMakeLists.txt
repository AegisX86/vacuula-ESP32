# Vacuula ESP32, host (Linux/macOS) build of the core, for testing without a board
#
# Author: Aigis (P.R_Aigis), 2026
#
#   cmake -S host -B build-host -DMBEDTLS_ROOT=/path/to/mbedtls-3.6-install \
#         -DARDUINOJSON_INCLUDE=/path/to/ArduinoJson/src
#   cmake --build build-host
#   ./build-host/vacuula_host          # run from the project root
#
# Add -DVACUULA_SANITIZE=ON for AddressSanitizer + UndefinedBehaviorSanitizer
# builds (use a separate build directory). fuzz_core is meant for those.
#
# Use mbedTLS 3.6.x to match the ESP32 Arduino core 3.3.x (ESP-IDF 5.5).
cmake_minimum_required(VERSION 3.16)
project(vacuula_host CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(MBEDTLS_ROOT "" CACHE PATH "mbedTLS 3.6 install prefix")
set(ARDUINOJSON_INCLUDE "" CACHE PATH "ArduinoJson src/ directory")
option(VACUULA_SANITIZE "Build with ASan and UBSan" OFF)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

# -ffp-contract=off keeps float rounding identical to Pillow's (pildraw.cpp)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -ffp-contract=off)
if(VACUULA_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
  add_link_options(-fsanitize=address,undefined)
endif()

set(CORE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core)
set(CORE_SOURCES
  ${CORE}/api.cpp
  ${CORE}/gen4_server.cpp
  ${CORE}/headroom.cpp
  ${CORE}/jsonx.cpp
  ${CORE}/log.cpp
  ${CORE}/mapconv.cpp
  ${CORE}/packet.cpp
  ${CORE}/pildraw.cpp
  ${CORE}/promote.cpp
  ${CORE}/registry.cpp
  ${CORE}/rle_deflate.cpp
  ${CORE}/settings.cpp
  ${CORE}/sse.cpp
  ${CORE}/store.cpp
  ${CORE}/util.cpp
  ${CORE}/waiting.cpp
  ${CORE}/webapp.cpp
  platform_host.cpp
)
# Same as platformio.ini: strings over 64 KB (a robot's base64 maps)
add_compile_definitions(ARDUINOJSON_STRING_LENGTH_SIZE=4)
set(CORE_INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/../include ${CORE} ${MBEDTLS_ROOT}/include ${ARDUINOJSON_INCLUDE})
set(CORE_LIBRARIES mbedtls mbedx509 mbedcrypto ZLIB::ZLIB Threads::Threads)

# The server: the core with a small HTTP server in front
add_executable(vacuula_host main_host.cpp ${CORE_SOURCES})
target_include_directories(vacuula_host PRIVATE ${CORE_INCLUDES})
target_link_directories(vacuula_host PRIVATE ${MBEDTLS_ROOT}/lib)
target_link_libraries(vacuula_host PRIVATE ${CORE_LIBRARIES})

# Fuzz harness (host/fuzz.cpp)
add_executable(fuzz_core fuzz.cpp ${CORE_SOURCES})
target_include_directories(fuzz_core PRIVATE ${CORE_INCLUDES})
target_link_directories(fuzz_core PRIVATE ${MBEDTLS_ROOT}/lib)
target_link_libraries(fuzz_core PRIVATE ${CORE_LIBRARIES})

# Tools used by tests/compare_*.py
add_executable(tool_mapconv tool_mapconv.cpp platform_host.cpp ${CORE}/mapconv.cpp ${CORE}/jsonx.cpp)
target_include_directories(tool_mapconv PRIVATE ${CORE_INCLUDES})
target_link_libraries(tool_mapconv PRIVATE ZLIB::ZLIB)

add_executable(tool_raster tool_raster.cpp platform_host.cpp ${CORE}/pildraw.cpp)
target_include_directories(tool_raster PRIVATE ${CORE_INCLUDES})
target_link_libraries(tool_raster PRIVATE ZLIB::ZLIB)

# The firmware's settings parser, for tests/flasher/
add_executable(tool_settings tool_settings.cpp platform_host.cpp ${CORE}/settings.cpp ${CORE}/jsonx.cpp ${CORE}/log.cpp)
target_include_directories(tool_settings PRIVATE ${CORE_INCLUDES})
target_link_directories(tool_settings PRIVATE ${MBEDTLS_ROOT}/lib)
target_link_libraries(tool_settings PRIVATE ${CORE_LIBRARIES})
