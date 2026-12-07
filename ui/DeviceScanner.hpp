#pragma once

// Finds boxes that can actually be used: a Bluetooth inquiry, then an SDP
// query per device looking for the BTerm service. A device only shows as
// compatible when its agent is installed *and* running.

#include <QBluetoothAddress>
#include <QBluetoothDeviceInfo>
#include <QBluetoothServiceInfo>
#include <QObject>
#include <QVector>

class QBluetoothDeviceDiscoveryAgent;
class QBluetoothServiceDiscoveryAgent;
class QBluetoothLocalDevice;
class QTimer;

struct DiscoveredDevice {
    enum Compatibility { Unknown, Probing, Compatible, Incompatible, ProbeFailed };

    QBluetoothAddress     address;
    QString               name;
    qint16                rssi = 0;
    bool                  paired = false;
    bool                  previouslyKnown = false; // seen as a BTerm box before
    Compatibility         compatibility = Unknown;
    QBluetoothServiceInfo service;
    QBluetoothDeviceInfo::MajorDeviceClass majorClass = QBluetoothDeviceInfo::UncategorizedDevice;
    bool                  skipped = false;           // filtered out of the SDP pass
};

class DeviceScanner : public QObject
{
    Q_OBJECT

public:
    explicit DeviceScanner(QObject *parent = nullptr);

    bool    adapterAvailable() const;
    QString adapterDescription() const;

    void start();
    void stop();
    bool busy() const { return m_busy; }

    // Off by default: querying every headset and phone in the room turns a
    // 20 s scan into several minutes.
    void setProbeAllDeviceTypes(bool enabled) { m_probeAllTypes = enabled; }
    bool probeAllDeviceTypes() const { return m_probeAllTypes; }

    // Probes one address directly, for boxes that never show up in an inquiry.
    void probeAddress(const QBluetoothAddress &address, const QString &name = QString());

    QVector<DiscoveredDevice> devices() const { return m_devices; }
    int  indexOf(const QBluetoothAddress &address) const;
    void refreshPairingState();

    void rememberCompatible(const QBluetoothAddress &address, const QString &name);

signals:
    void deviceChanged(const DiscoveredDevice &device);
    void phaseChanged(const QString &phase, bool busy);
    void log(const QString &text);
    void finished();

private:
    void loadKnownDevices();
    bool shouldProbe(const DiscoveredDevice &device) const;
    void startNextProbe();
    void finishProbe(DiscoveredDevice::Compatibility result);
    void completeScan();
    void emitDevice(int index);

    QBluetoothLocalDevice           *m_local = nullptr;
    QBluetoothDeviceDiscoveryAgent  *m_discovery = nullptr;
    QBluetoothServiceDiscoveryAgent *m_serviceDiscovery = nullptr;
    QTimer                          *m_probeTimeout = nullptr;

    QVector<DiscoveredDevice> m_devices;
    QVector<QBluetoothAddress> m_probeQueue;
    QBluetoothAddress          m_probing;
    bool                       m_busy = false;
    bool                       m_probeActive = false;   // a probe is genuinely in flight
    int                        m_agentBusyRetries = 0;
    bool                       m_probeAllTypes = false;
};
