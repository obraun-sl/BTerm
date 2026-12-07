find_package(Qt5 REQUIRED COMPONENTS Core Bluetooth DBus Concurrent)

find_path(PAM_INCLUDE_DIR security/pam_appl.h)
find_library(PAM_LIBRARY NAMES pam)
if(NOT PAM_INCLUDE_DIR OR NOT PAM_LIBRARY)
    message(FATAL_ERROR "libpam development files not found - install libpam0g-dev")
endif()

add_executable(BTermAgent
    main.cpp
    AgentApp.cpp        AgentApp.hpp
    AgentConfig.hpp
    AuthThrottle.cpp    AuthThrottle.hpp
    BluezControl.cpp    BluezControl.hpp
    PamAuthenticator.cpp PamAuthenticator.hpp
    PtySession.cpp      PtySession.hpp
    FileReceiver.cpp    FileReceiver.hpp
    Session.cpp         Session.hpp
    UserAccount.cpp     UserAccount.hpp
)
target_include_directories(BTermAgent PRIVATE ${PAM_INCLUDE_DIR})
target_link_libraries(BTermAgent PRIVATE
    bterm_common Qt5::Core Qt5::Bluetooth Qt5::DBus Qt5::Concurrent ${PAM_LIBRARY} util)

install(TARGETS BTermAgent RUNTIME DESTINATION sbin)
install(FILES packaging/bterm                DESTINATION /etc/pam.d)
install(FILES packaging/bterm-agent.service  DESTINATION /etc/systemd/system)
