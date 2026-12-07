find_package(Qt5 REQUIRED COMPONENTS Core Gui Widgets Bluetooth)

# Terminal emulator checks - no display, no Bluetooth.
add_executable(bterm_selftest
    TerminalSelfTest.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/Terminal.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/TerminalBuffer.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/TerminalTypes.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/VtParser.cpp
)
target_include_directories(bterm_selftest PRIVATE ${CMAKE_SOURCE_DIR}/ui)
target_link_libraries(bterm_selftest PRIVATE Qt5::Core Qt5::Gui)

# Drives a real session against a box and prints the rendered screen.
add_executable(bterm_headless
    HeadlessSession.cpp
    ${CMAKE_SOURCE_DIR}/ui/BTermConnection.cpp
    ${CMAKE_SOURCE_DIR}/ui/DeviceScanner.cpp
    ${CMAKE_SOURCE_DIR}/ui/FileTransfer.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/Terminal.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/TerminalBuffer.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/TerminalTypes.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/VtParser.cpp
)
target_include_directories(bterm_headless PRIVATE ${CMAKE_SOURCE_DIR}/ui)
target_link_libraries(bterm_headless PRIVATE bterm_common Qt5::Core Qt5::Gui Qt5::Bluetooth)

# Renders a reference screen to a PNG so the painting code can be eyeballed.
add_executable(bterm_render
    RenderProbe.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/Terminal.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/TerminalBuffer.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/TerminalTypes.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/TerminalWidget.cpp
    ${CMAKE_SOURCE_DIR}/ui/terminal/VtParser.cpp
)
target_include_directories(bterm_render PRIVATE ${CMAKE_SOURCE_DIR}/ui)
target_link_libraries(bterm_render PRIVATE Qt5::Core Qt5::Gui Qt5::Widgets)

# Session encryption (with known-answer vectors), host key store, sign-in
# throttle, JSON number guard - no display, no Bluetooth, no PAM.
add_executable(bterm_unittest
    UnitTests.cpp
    ${CMAKE_SOURCE_DIR}/agent/AuthThrottle.cpp
)
# The host key race test uses std::thread: glibc before 2.34 keeps it in libpthread.
find_package(Threads REQUIRED)
target_link_libraries(bterm_unittest PRIVATE bterm_common Qt5::Core Threads::Threads)
