#include "agent/BluezControl.hpp"

#include "common/BTermProtocol.hpp"

#include <QBluetoothUuid>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDebug>
#include <QTimer>

static const char *kBluezService = "org.bluez";
static const char *kRejected     = "org.bluez.Error.Rejected";
static const char *kAgentPath    = "/org/bterm/agent";

// ---------------------------------------------------------------- agent ----

BluezPairingAgent::BluezPairingAgent(QObject *parent) : QObject(parent) {}

void BluezPairingAgent::Release()
{
    emit pairingEvent(QStringLiteral("BlueZ released the pairing agent"));
}

QString BluezPairingAgent::RequestPinCode(const QDBusObjectPath &device)
{
    emit pairingEvent(QStringLiteral("refusing legacy PIN pairing from %1").arg(device.path()));
    if (calledFromDBus())
        sendErrorReply(QLatin1String(kRejected), QStringLiteral("Legacy PIN pairing is not supported"));
    return QString();
}

void BluezPairingAgent::DisplayPinCode(const QDBusObjectPath &device, const QString &pincode)
{
    emit pairingEvent(QStringLiteral("display PIN %1 for %2").arg(pincode, device.path()));
}

quint32 BluezPairingAgent::RequestPasskey(const QDBusObjectPath &device)
{
    emit pairingEvent(QStringLiteral("refusing passkey entry from %1").arg(device.path()));
    if (calledFromDBus())
        sendErrorReply(QLatin1String(kRejected), QStringLiteral("Passkey entry is not supported"));
    return 0;
}

void BluezPairingAgent::DisplayPasskey(const QDBusObjectPath &device, quint32 passkey, quint16)
{
    emit pairingEvent(QStringLiteral("display passkey %1 for %2")
                          .arg(passkey, 6, 10, QLatin1Char('0')).arg(device.path()));
}

// Returning without setting a D-Bus error is how an Agent1 says "accepted".
void BluezPairingAgent::RequestConfirmation(const QDBusObjectPath &device, quint32 passkey)
{
    emit pairingEvent(QStringLiteral("auto-confirming passkey %1 for %2")
                          .arg(passkey, 6, 10, QLatin1Char('0')).arg(device.path()));
}

void BluezPairingAgent::RequestAuthorization(const QDBusObjectPath &device)
{
    emit pairingEvent(QStringLiteral("auto-authorising pairing for %1").arg(device.path()));
}

void BluezPairingAgent::AuthorizeService(const QDBusObjectPath &device, const QString &uuid)
{
    if (QBluetoothUuid(uuid) == bterm::serviceUuid()) {
        emit pairingEvent(QStringLiteral("authorising the BTerm service for %1").arg(device.path()));
        return;
    }
    emit pairingEvent(QStringLiteral("refusing service %1 for %2: only BTerm is authorised for "
                                     "devices that paired through this agent")
                          .arg(uuid, device.path()));
    if (calledFromDBus())
        sendErrorReply(QLatin1String(kRejected), QStringLiteral("Only the BTerm service is authorised"));
}

void BluezPairingAgent::Cancel()
{
    emit pairingEvent(QStringLiteral("pairing cancelled by BlueZ"));
}

// -------------------------------------------------------------- control ----

BluezControl::BluezControl(QObject *parent) : QObject(parent) {}

bool BluezControl::initialise(const QString &adapterAddress, QString *error)
{
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        if (error) *error = QStringLiteral("cannot reach the system D-Bus: %1")
                                .arg(bus.lastError().message());
        return false;
    }

    // hciN enumeration rather than ObjectManager: no nested D-Bus metatypes to
    // register for what is, in practice, always hci0.
    for (int i = 0; i < 8; ++i) {
        const QString path = QStringLiteral("/org/bluez/hci%1").arg(i);
        QDBusInterface props(kBluezService, path, QStringLiteral("org.freedesktop.DBus.Properties"), bus);
        if (!props.isValid())
            continue;
        const QDBusReply<QVariant> reply =
            props.call(QStringLiteral("Get"), QStringLiteral("org.bluez.Adapter1"), QStringLiteral("Address"));
        if (!reply.isValid())
            continue;
        const QString addr = reply.value().toString();
        if (adapterAddress.isEmpty() || addr.compare(adapterAddress, Qt::CaseInsensitive) == 0) {
            m_adapterPath = path;
            emit message(QStringLiteral("using adapter %1 (%2)").arg(path, addr));
            return true;
        }
    }

    if (error) {
        *error = adapterAddress.isEmpty()
                     ? QStringLiteral("no Bluetooth adapter exposed by BlueZ")
                     : QStringLiteral("adapter %1 not found").arg(adapterAddress);
    }
    return false;
}

QString BluezControl::adapterAddress() const
{
    return adapterProperty(QStringLiteral("Address")).toString();
}

QVariant BluezControl::adapterProperty(const QString &name) const
{
    if (m_adapterPath.isEmpty())
        return {};
    QDBusInterface props(kBluezService, m_adapterPath,
                         QStringLiteral("org.freedesktop.DBus.Properties"), QDBusConnection::systemBus());
    const QDBusReply<QVariant> reply =
        props.call(QStringLiteral("Get"), QStringLiteral("org.bluez.Adapter1"), name);
    return reply.isValid() ? reply.value() : QVariant();
}

void BluezControl::setAdapterProperty(const QString &name, const QVariant &value)
{
    if (m_adapterPath.isEmpty())
        return;
    QDBusInterface props(kBluezService, m_adapterPath,
                         QStringLiteral("org.freedesktop.DBus.Properties"), QDBusConnection::systemBus());
    const QDBusMessage reply = props.call(QStringLiteral("Set"), QStringLiteral("org.bluez.Adapter1"),
                                          name, QVariant::fromValue(QDBusVariant(value)));
    if (reply.type() == QDBusMessage::ErrorMessage)
        emit message(QStringLiteral("cannot set adapter %1: %2").arg(name, reply.errorMessage()));
}

bool BluezControl::registerPairingAgent(QString *error)
{
    QDBusConnection bus = QDBusConnection::systemBus();

    if (!m_agent) {
        m_agent = new BluezPairingAgent(this);
        connect(m_agent, &BluezPairingAgent::pairingEvent, this, &BluezControl::message);
    }
    if (!m_agentRegistered) {
        if (!bus.registerObject(QLatin1String(kAgentPath), m_agent,
                                QDBusConnection::ExportAllSlots | QDBusConnection::ExportAllSignals)) {
            if (error) *error = QStringLiteral("cannot export the pairing agent on D-Bus: %1")
                                    .arg(bus.lastError().message());
            return false;
        }
        m_agentRegistered = true;
    }

    QDBusInterface manager(kBluezService, QStringLiteral("/org/bluez"),
                           QStringLiteral("org.bluez.AgentManager1"), bus);
    QDBusMessage reply = manager.call(QStringLiteral("RegisterAgent"),
                                      QVariant::fromValue(QDBusObjectPath(kAgentPath)),
                                      QStringLiteral("NoInputNoOutput"));
    // AlreadyExists simply means we are still registered from a previous pass.
    if (reply.type() == QDBusMessage::ErrorMessage
        && !reply.errorName().endsWith(QLatin1String("AlreadyExists"))) {
        if (error) *error = QStringLiteral("RegisterAgent failed: %1").arg(reply.errorMessage());
        return false;
    }

    reply = manager.call(QStringLiteral("RequestDefaultAgent"),
                         QVariant::fromValue(QDBusObjectPath(kAgentPath)));
    if (reply.type() == QDBusMessage::ErrorMessage) {
        // Not fatal: another agent keeps the default role, ours still answers
        // for devices it is asked about.
        emit message(QStringLiteral("RequestDefaultAgent failed: %1").arg(reply.errorMessage()));
    }
    return true;
}

void BluezControl::enforceVisibility()
{
    if (m_adapterPath.isEmpty())
        return;

    if (!adapterProperty(QStringLiteral("Powered")).toBool())
        setAdapterProperty(QStringLiteral("Powered"), true);

    // Timeouts first: setting them after the flags re-arms the countdown.
    if (adapterProperty(QStringLiteral("DiscoverableTimeout")).toUInt() != 0)
        setAdapterProperty(QStringLiteral("DiscoverableTimeout"), quint32(0));
    if (adapterProperty(QStringLiteral("PairableTimeout")).toUInt() != 0)
        setAdapterProperty(QStringLiteral("PairableTimeout"), quint32(0));

    if (!adapterProperty(QStringLiteral("Pairable")).toBool())
        setAdapterProperty(QStringLiteral("Pairable"), true);
    if (!adapterProperty(QStringLiteral("Discoverable")).toBool())
        setAdapterProperty(QStringLiteral("Discoverable"), true);

    if (!m_desiredAlias.isEmpty() && alias() != m_desiredAlias)
        setAdapterProperty(QStringLiteral("Alias"), m_desiredAlias);
}

void BluezControl::setAlias(const QString &alias)
{
    m_desiredAlias = alias;
    if (!alias.isEmpty())
        setAdapterProperty(QStringLiteral("Alias"), alias);
}

QString BluezControl::alias() const
{
    return adapterProperty(QStringLiteral("Alias")).toString();
}

bool BluezControl::isDiscovering() const
{
    return adapterProperty(QStringLiteral("Discovering")).toBool();
}

void BluezControl::requestDiscoveryOff()
{
    if (m_adapterPath.isEmpty() || m_discoveryOffStep != 0)
        return;

    m_discoveryOffStep = 1;
    QDBusInterface adapter(kBluezService, m_adapterPath, QStringLiteral("org.bluez.Adapter1"),
                           QDBusConnection::systemBus());
    // Drops our own session, if we ever started one. Errors are expected and
    // uninteresting ("No discovery started").
    adapter.asyncCall(QStringLiteral("StopDiscovery"));

    QTimer::singleShot(400, this, [this]() {
        if (!isDiscovering()) {
            emit message(QStringLiteral("discovery stopped"));
            m_discoveryOffStep = 0;
            return;
        }
        // Someone else owns the session. Cycle the power to clear them all.
        emit message(QStringLiteral("another client is keeping the adapter in discovery, which "
                                    "makes this box unreachable - cycling the adapter"));
        m_discoveryOffStep = 2;
        setAdapterProperty(QStringLiteral("Powered"), false);

        QTimer::singleShot(1500, this, [this]() {
            setAdapterProperty(QStringLiteral("Powered"), true);

            QTimer::singleShot(2000, this, [this]() {
                m_discoveryOffStep = 0;
                enforceVisibility();
                emit adapterReset();
                emit message(isDiscovering()
                                 ? QStringLiteral("adapter still discovering after the reset")
                                 : QStringLiteral("adapter is back, discovery cleared"));
            });
        });
    });
}

QString BluezControl::devicePath(const QString &address) const
{
    QString suffix = address.toUpper();
    suffix.replace(QLatin1Char(':'), QLatin1Char('_'));
    return m_adapterPath + QStringLiteral("/dev_") + suffix;
}

bool BluezControl::isDevicePaired(const QString &address) const
{
    if (m_adapterPath.isEmpty())
        return false;
    QDBusInterface props(kBluezService, devicePath(address),
                         QStringLiteral("org.freedesktop.DBus.Properties"), QDBusConnection::systemBus());
    const QDBusReply<QVariant> reply =
        props.call(QStringLiteral("Get"), QStringLiteral("org.bluez.Device1"), QStringLiteral("Paired"));
    return reply.isValid() && reply.value().toBool();
}

void BluezControl::setDeviceTrusted(const QString &address)
{
    if (m_adapterPath.isEmpty())
        return;
    QDBusInterface props(kBluezService, devicePath(address),
                         QStringLiteral("org.freedesktop.DBus.Properties"), QDBusConnection::systemBus());
    props.call(QStringLiteral("Set"), QStringLiteral("org.bluez.Device1"),
               QStringLiteral("Trusted"), QVariant::fromValue(QDBusVariant(true)));
}
