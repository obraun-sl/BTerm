find_package(Qt5 REQUIRED COMPONENTS Core Gui Widgets Bluetooth)

set(CMAKE_AUTORCC ON)

add_executable(BTermUI
    main.cpp
    resources/bterm.qrc
    MainWindow.cpp      MainWindow.hpp
    DeviceScanner.cpp   DeviceScanner.hpp
    BTermConnection.cpp BTermConnection.hpp
    LoginDialog.cpp     LoginDialog.hpp
    FileTransfer.cpp    FileTransfer.hpp
    SendFileDialog.cpp  SendFileDialog.hpp
    terminal/Terminal.cpp       terminal/Terminal.hpp
    terminal/TerminalBuffer.cpp terminal/TerminalBuffer.hpp
    terminal/TerminalTypes.cpp  terminal/TerminalTypes.hpp
    terminal/TerminalWidget.cpp terminal/TerminalWidget.hpp
    terminal/VtParser.cpp       terminal/VtParser.hpp
)
target_include_directories(BTermUI PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(BTermUI PRIVATE bterm_common Qt5::Core Qt5::Gui Qt5::Widgets Qt5::Bluetooth)

install(TARGETS BTermUI RUNTIME DESTINATION bin)
