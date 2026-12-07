#include "agent/AgentApp.hpp"

#include "agent/BluezControl.hpp"
#include "agent/Session.hpp"
#include "common/BTermProtocol.hpp"

#include <QBluetoothLocalDevice>
#include <QBluetoothServer>
#include <QBluetoothServiceInfo>
#include <QBluetoothSocket>
#include <QDBusConnection>
#include <QDBusServiceWatcher>
#include <QSysInfo>
#include <QTimer>
#include <QDebug>

#include <unistd.h>

AgentApp::AgentApp(AgentConfig config, QObject *parent)
    : QObject(parent), m_config(std::move(config))
{
}

AgentApp::~AgentApp()
{
    // Sessions hold references to m_hostKey and m_throttle; as children they
    // would only be deleted after those members are gone.
    const QList<QPointer<Session>> sessions = m_sessions;
    m_sessions.clear();
    for (const QPointer<Session> &session : sessions)
        delete session.data();
    stopListening();
}

QString AgentApp::defaultAlias() const
{
    QString host = QSysInfo::machineHostName();
    if (host.isEmpty())
        host = QStringLiteral("bterm");

    // Hostnames on freshly flashed boxes are all "ubuntu"; the tail of the
    // adapter address is what makes the entry identifiable in a scan list.
    QString suffix = m_local ? m_local->address().toString().remove(QLatin1Char(':')).right(4)
                             : QString();
    return suffix.isEmpty() ? host : QStringLiteral("%1-%2").arg(host, suffix);
}

bool AgentApp::start(QString *error)
{
    // The host key is the box's identity: clients pin it on first sign-in and
    // refuse to talk to anything else afterwards. Created on first start.
    QString keyError;
    bool    created = false;
    if (!bterm::HostKey::loadOrCreate(m_config.hostKeyPath, &m_hostKey, &created, &keyError)) {
        if (::geteuid() == 0) {
            if (error) *error = QStringLiteral("host key: %1").arg(keyError);
            return false;
        }
        // --allow-nonroot test runs usually cannot touch /var/lib.
        qWarning().noquote() << "host key:" << keyError
                             << "- using a throwaway key, clients will see a new identity every start";
        if (!bterm::HostKey::generate(&m_hostKey, error))
            return false;
    } else if (created) {
        qInfo().noquote() << "created host key" << m_config.hostKeyPath;
    }
    qInfo().noquote() << "host key fingerprint" << m_hostKey.fingerprint();

    m_local = new QBluetoothLocalDevice(this);
    if (!m_local->isValid()) {
        if (error) *error = QStringLiteral("no usable Bluetooth adapter (is the module present "
                                           "and bluetooth.service running?)");
        return false;
    }
    m_local->powerOn();

    m_bluez = new BluezControl(this);
    connect(m_bluez, &BluezControl::message, this, [](const QString &text) { qInfo().noquote() << text; });

    QString bluezError;
    if (!m_bluez->initialise(m_config.adapterAddress, &bluezError)) {
        if (error) *error = bluezError;
        return false;
    }
    if (!m_bluez->registerPairingAgent(&bluezError))
        qWarning().noquote() << "pairing agent:" << bluezError; // pairing may still work via another agent

    m_bluez->setAlias(m_config.alias.isEmpty() ? defaultAlias() : m_config.alias);
    m_local->setHostMode(QBluetoothLocalDevice::HostDiscoverable);
    m_bluez->enforceVisibility();

    // A leftover inquiry - the desktop Bluetooth panel is the usual culprit -
    // keeps the controller busy scanning and silently makes this box
    // unreachable, so clear it before announcing ourselves.
    if (m_config.keepDiscoveryOff && m_bluez->isDiscovering()) {
        qInfo().noquote() << "adapter is in discovery at startup, clearing it";
        m_bluez->requestDiscoveryOff();
    }

    connect(m_bluez, &BluezControl::adapterReset, this, [this]() {
        if (m_local)
            m_local->setHostMode(QBluetoothLocalDevice::HostDiscoverable);
        QString error;
        if ((!m_server || !m_server->isListening()) && !startListening(&error))
            qWarning().noquote() << "cannot re-publish after the adapter reset:" << error;
    });

    if (!startListening(error))
        return false;

    // bluetoothd restarting drops our agent registration and the SDP record.
    auto *watcher = new QDBusServiceWatcher(QStringLiteral("org.bluez"), QDBusConnection::systemBus(),
                                            QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceRegistered, this, [this]() { onBluezRestarted(); });

    m_watchdog = new QTimer(this);
    m_watchdog->setInterval(15000);
    connect(m_watchdog, &QTimer::timeout, this, &AgentApp::watchdog);
    m_watchdog->start();

    qInfo().noquote() << QStringLiteral("BTermAgent %1 ready on %2 as \"%3\", RFCOMM channel %4")
                             .arg(QStringLiteral(BTERM_VERSION), m_local->address().toString(),
                                  m_bluez->alias())
                             .arg(m_server->serverPort());
    return true;
}

bool AgentApp::startListening(QString *error)
{
    stopListening();

    m_server = new QBluetoothServer(QBluetoothServiceInfo::RfcommProtocol, this);
    m_server->setMaxPendingConnections(m_config.maxSessions);
    // Asks BlueZ for an encrypted link. It is not enough on its own, which is
    // why Session also checks the Paired flag before taking a password.
    m_server->setSecurityFlags(QBluetooth::Encryption);
    connect(m_server, &QBluetoothServer::newConnection, this, &AgentApp::onNewConnection);

    const QString serviceName = QStringLiteral("BTerm Agent on %1").arg(QSysInfo::machineHostName());
    const QBluetoothServiceInfo info = m_server->listen(bterm::serviceUuid(), serviceName);

    if (!m_server->isListening() || !info.isRegistered()) {
        if (error) {
            *error = QStringLiteral("cannot publish the BTerm RFCOMM service "
                                    "(listening=%1, sdp=%2)")
                         .arg(m_server->isListening()).arg(info.isRegistered());
        }
        stopListening();
        return false;
    }
    m_serviceRegistered = true;
    return true;
}

void AgentApp::stopListening()
{
    if (m_server) {
        m_server->close();
        m_server->deleteLater();
        m_server = nullptr;
    }
    m_serviceRegistered = false;
}

void AgentApp::onNewConnection()
{
    while (QBluetoothSocket *socket = m_server->nextPendingConnection()) {
        m_sessions.removeAll(QPointer<Session>());

        // One connection per device that has not signed in yet: the newest
        // wins, so a client that crashed mid-sign-in can reconnect at once,
        // and one device cannot fill every slot with idle connections.
        const QString peer = socket->peerAddress().toString();
        const QList<QPointer<Session>> current = m_sessions;
        for (const QPointer<Session> &existing : current) {
            if (existing && !existing->signedIn() && existing->peerAddress() == peer) {
                qInfo().noquote() << "[" + peer + "] replaced by a newer connection";
                existing->rejectAndClose(QStringLiteral("Replaced by a newer connection from this device"));
            }
        }
        m_sessions.removeAll(QPointer<Session>());

        if (m_sessions.size() >= m_config.maxSessions) {
            qWarning().noquote() << "refusing" << socket->peerAddress().toString()
                                 << ": session limit reached";
            socket->write(bterm::encodeJson(bterm::MsgType::Exit,
                                            {{QStringLiteral("code"), -1},
                                             {QStringLiteral("reason"),
                                              QStringLiteral("The box already has the maximum "
                                                             "number of BTerm sessions open")}}));
            socket->disconnectFromService();
            socket->deleteLater();
            continue;
        }

        auto *session = new Session(socket, m_config, m_bluez, m_hostKey, &m_throttle, this);
        connect(session, &Session::message, this, [](const QString &text) { qInfo().noquote() << text; });
        connect(session, &Session::closed, session, [this, session]() {
            m_sessions.removeAll(QPointer<Session>(session));
            session->deleteLater();
        });
        m_sessions.append(QPointer<Session>(session));
        session->begin();
    }
}

void AgentApp::watchdog()
{
    m_sessions.removeAll(QPointer<Session>());

    if (m_bluez)
        m_bluez->enforceVisibility();

    if (m_local && m_local->hostMode() != QBluetoothLocalDevice::HostDiscoverable)
        m_local->setHostMode(QBluetoothLocalDevice::HostDiscoverable);

    // A short inquiry is legitimate - somebody may be pairing a device on the
    // box itself - so only step in once it has clearly been left running.
    if (m_config.keepDiscoveryOff && m_bluez && !m_bluez->discoveryOffInProgress()) {
        if (!m_bluez->isDiscovering()) {
            m_discoveringSince.invalidate();
        } else if (!m_discoveringSince.isValid()) {
            m_discoveringSince.start();
        } else if (m_discoveringSince.elapsed() > 60000) {
            qWarning().noquote() << "the adapter has been discovering for over a minute; "
                                    "clearing it so the box stays reachable";
            m_discoveringSince.invalidate();
            m_bluez->requestDiscoveryOff();
        }
    }

    if (!m_server || !m_server->isListening()) {
        QString error;
        qWarning().noquote() << "RFCOMM listener is down, restarting it";
        if (!startListening(&error))
            qWarning().noquote() << "restart failed:" << error;
        else
            qInfo().noquote() << "RFCOMM listener back on channel" << m_server->serverPort();
    }
}

void AgentApp::onBluezRestarted()
{
    qInfo().noquote() << "bluetoothd reappeared on the bus, re-publishing everything";
    QString error;
    if (!m_bluez->initialise(m_config.adapterAddress, &error)) {
        qWarning().noquote() << "adapter lookup failed:" << error;
        return;
    }
    if (!m_bluez->registerPairingAgent(&error))
        qWarning().noquote() << "pairing agent:" << error;
    m_bluez->setAlias(m_config.alias.isEmpty() ? defaultAlias() : m_config.alias);
    m_bluez->enforceVisibility();
    if (m_local)
        m_local->setHostMode(QBluetoothLocalDevice::HostDiscoverable);
    if (!startListening(&error))
        qWarning().noquote() << "cannot re-publish the service:" << error;
}
