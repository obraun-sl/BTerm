cmake_minimum_required(VERSION 3.16)
project(BTerm VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# The UI runs on the operator's machine, the agent on the aarch64 device. They
# are almost never built together, so each half can be switched off.
option(BTERM_BUILD_UI    "Build BTermUI (desktop client)"  ON)
option(BTERM_BUILD_AGENT "Build BTermAgent (device service)"  ON)

add_compile_definitions(BTERM_VERSION="${PROJECT_VERSION}")

# --- shared wire protocol and session encryption -------------------------
find_package(Qt5 REQUIRED COMPONENTS Core Bluetooth)
# X25519 and ChaCha20-Poly1305. 1.1.1 is the oldest release with the raw-key
# API, and the oldest the AppImage's Ubuntu 20.04 build environment ships.
find_package(OpenSSL 1.1.1 REQUIRED COMPONENTS Crypto)

add_library(bterm_common STATIC
    common/BTermProtocol.cpp
    common/BTermProtocol.hpp
    common/SecureChannel.cpp
    common/SecureChannel.hpp
)
target_include_directories(bterm_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(bterm_common PUBLIC Qt5::Core Qt5::Bluetooth OpenSSL::Crypto)

if(BTERM_BUILD_AGENT)
    add_subdirectory(agent)
endif()
if(BTERM_BUILD_UI)
    add_subdirectory(ui)
endif()

option(BTERM_BUILD_TESTS "Build the terminal self-test and the headless session driver" OFF)
if(BTERM_BUILD_TESTS)
    add_subdirectory(tests)
endif()
