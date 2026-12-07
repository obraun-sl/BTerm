#pragma once

// Owns the Bluetooth side of the agent: adapter visibility, the RFCOMM
// listener and its SDP record, and the live sessions.

#include "agent/AgentConfig.hpp"
#include "agent/AuthThrottle.hpp"
#include "common/SecureChannel.hpp"

#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QPointer>

class QBluetoothServer;
class QBluetoothLocalDevice;
class QBluetoothServiceInfo;
class QTimer;
class BluezControl;
class Session;

class AgentApp : public QObject
{
    Q_OBJECT

public:
    explicit AgentApp(AgentConfig config, QObject *parent = nullptr);
    ~AgentApp() override;

    bool start(QString *error);

private:
    bool startListening(QString *error);
    void stopListening();
    void onNewConnection();
    void watchdog();
    void onBluezRestarted();
    QString defaultAlias() const;

    AgentConfig             m_config;
    bterm::HostKey          m_hostKey;      // outlives every Session (they hold a reference)
    AuthThrottle            m_throttle;
    BluezControl           *m_bluez = nullptr;
    QBluetoothLocalDevice  *m_local = nullptr;
    QBluetoothServer       *m_server = nullptr;
    QTimer                 *m_watchdog = nullptr;
    QList<QPointer<Session>> m_sessions;
    bool                    m_serviceRegistered = false;
    QElapsedTimer           m_discoveringSince;
};
