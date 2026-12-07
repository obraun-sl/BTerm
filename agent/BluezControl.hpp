#pragma once

// Everything BTermAgent needs from BlueZ that QtBluetooth does not expose:
//
//  * the adapter must stay discoverable and pairable forever (QtBluetooth can
//    set the mode, but BlueZ times it out after 180 s by default),
//  * an org.bluez.Agent1 that accepts "just works" pairing without a human -
//    and authorises nothing but the BTerm service for the devices it pairs,
//  * the Paired flag of a peer, which is what gates password authentication.

#include <QDBusContext>
#include <QDBusObjectPath>
#include <QObject>
#include <QString>

class QTimer;

// The D-Bus object BlueZ calls into during pairing. Capability is
// NoInputNoOutput, so peers negotiate "just works": pairing itself is open to
// anyone in range, by design - it grants nothing on its own, a session still
// needs the box's host key and an account password.
//
// What pairing must NOT grant is any other Bluetooth service. This agent asks
// to be the system's default, so BlueZ consults it for every profile an
// untrusted device connects to: a stranger pairing as a keyboard (HID) could
// otherwise type into the box's console. Only the BTerm service is
// authorised; devices the owner trusts (bluetoothctl trust) never reach here.
// Legacy PIN and passkey entry are refused too: a fixed PIN only invites the
// weak pre-2.1 pairing.
class BluezPairingAgent : public QObject, protected QDBusContext
{
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.bluez.Agent1")

public:
    explicit BluezPairingAgent(QObject *parent = nullptr);

signals:
    void pairingEvent(const QString &description);

public slots:
    void    Release();
    QString RequestPinCode(const QDBusObjectPath &device);
    void    DisplayPinCode(const QDBusObjectPath &device, const QString &pincode);
    quint32 RequestPasskey(const QDBusObjectPath &device);
    void    DisplayPasskey(const QDBusObjectPath &device, quint32 passkey, quint16 entered);
    void    RequestConfirmation(const QDBusObjectPath &device, quint32 passkey);
    void    RequestAuthorization(const QDBusObjectPath &device);
    void    AuthorizeService(const QDBusObjectPath &device, const QString &uuid);
    void    Cancel();
};

class BluezControl : public QObject
{
    Q_OBJECT

public:
    explicit BluezControl(QObject *parent = nullptr);

    // Locates the adapter (by address when given, else the first one).
    bool initialise(const QString &adapterAddress, QString *error);

    bool isValid() const { return !m_adapterPath.isEmpty(); }
    QString adapterPath() const { return m_adapterPath; }
    QString adapterAddress() const;

    // Registers the auto-accept agent and asks to become the default one.
    bool registerPairingAgent(QString *error);

    // Powered + Pairable + Discoverable with the timeouts disabled. Called
    // periodically: BlueZ, a desktop session or a suspend cycle can undo it.
    void enforceVisibility();

    void setAlias(const QString &alias);
    QString alias() const;

    bool isDevicePaired(const QString &address) const;
    void setDeviceTrusted(const QString &address);

    // An adapter that is running an inquiry answers incoming page requests
    // badly or not at all: the box becomes unreachable while still looking
    // perfectly healthy. Discovery sessions belong to the D-Bus client that
    // started them, so StopDiscovery() only drops ours - the only way to clear
    // someone else's (the desktop Bluetooth panel, typically) is to cycle the
    // adapter's power, which drops every session at once.
    bool isDiscovering() const;
    void requestDiscoveryOff();          // asynchronous, never blocks the loop
    bool discoveryOffInProgress() const { return m_discoveryOffStep != 0; }

signals:
    void message(const QString &text);
    void adapterReset();                 // power was cycled; re-publish things

private:
    QVariant adapterProperty(const QString &name) const;
    void     setAdapterProperty(const QString &name, const QVariant &value);
    QString  devicePath(const QString &address) const;

    QString            m_adapterPath;
    QString            m_desiredAlias;
    BluezPairingAgent *m_agent = nullptr;
    bool               m_agentRegistered = false;
    int                m_discoveryOffStep = 0;
};
