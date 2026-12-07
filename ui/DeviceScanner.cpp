#include "DeviceScanner.hpp"

#include "common/BTermProtocol.hpp"

#include <QBluetoothDeviceDiscoveryAgent>
#include <QBluetoothDeviceInfo>
#include <QBluetoothLocalDevice>
#include <QBluetoothServiceDiscoveryAgent>
#include <QSettings>
#include <QTimer>

namespace {
// An SDP query to an unresponsive device can hang for a long time; the queue
// must keep moving.
constexpr int kProbeTimeoutMs = 9000;
}

DeviceScanner::DeviceScanner(QObject *parent) : QObject(parent)
{
    m_local = new QBluetoothLocalDevice(this);

    m_discovery = new QBluetoothDeviceDiscoveryAgent(this);
    m_discovery->setInquiryType(QBluetoothDeviceDiscoveryAgent::GeneralUnlimitedInquiry);

    connect(m_discovery, &QBluetoothDeviceDiscoveryAgent::deviceDiscovered, this,
            [this](const QBluetoothDeviceInfo &info) {
                if (!(info.coreConfigurations() & QBluetoothDeviceInfo::BaseRateCoreConfiguration)
                    && info.coreConfigurations() != QBluetoothDeviceInfo::UnknownCoreConfiguration) {
                    return; // BLE-only peripherals cannot carry an RFCOMM session
                }
                int index = indexOf(info.address());
                if (index < 0) {
                    DiscoveredDevice device;
                    device.address = info.address();
                    m_devices.append(device);
                    index = m_devices.size() - 1;
                }
                DiscoveredDevice &device = m_devices[index];
                if (!info.name().isEmpty())
                    device.name = info.name();
                device.rssi = info.rssi();
                device.majorClass = info.majorDeviceClass();
                device.paired = m_local->pairingStatus(device.address)
                                != QBluetoothLocalDevice::Unpaired;
                emitDevice(index);
            });

    connect(m_discovery, &QBluetoothDeviceDiscoveryAgent::finished, this, [this]() {
        emit log(QStringLiteral("Inquiry finished, %1 device(s) found - checking for BTerm agents")
                     .arg(m_devices.size()));
        // Probe the ones most likely to answer first.
        QVector<QBluetoothAddress> queue;
        for (const DiscoveredDevice &device : qAsConst(m_devices))
            if (device.previouslyKnown && shouldProbe(device))
                queue.append(device.address);
        for (int i = 0; i < m_devices.size(); ++i) {
            DiscoveredDevice &device = m_devices[i];
            if (queue.contains(device.address))
                continue;
            if (!shouldProbe(device)) {
                device.skipped = true;
                emitDevice(i);
                continue;
            }
            queue.append(device.address);
        }
        m_probeQueue = queue;
        startNextProbe();
    });

    connect(m_discovery,
            QOverload<QBluetoothDeviceDiscoveryAgent::Error>::of(&QBluetoothDeviceDiscoveryAgent::error),
            this, [this](QBluetoothDeviceDiscoveryAgent::Error) {
                emit log(QStringLiteral("Scan failed: %1").arg(m_discovery->errorString()));
                m_busy = false;
                emit phaseChanged(QStringLiteral("Scan failed: %1").arg(m_discovery->errorString()), false);
                emit finished();
            });

    m_serviceDiscovery = new QBluetoothServiceDiscoveryAgent(this);
    m_serviceDiscovery->setUuidFilter(bterm::serviceUuid());

    connect(m_serviceDiscovery, &QBluetoothServiceDiscoveryAgent::serviceDiscovered, this,
            [this](const QBluetoothServiceInfo &info) {
                if (!m_probeActive)
                    return; // a late answer from a probe we already gave up on
                const int index = indexOf(info.device().address());
                if (index < 0)
                    return;
                m_devices[index].service = info;
                if (m_devices[index].name.isEmpty() && !info.device().name().isEmpty())
                    m_devices[index].name = info.device().name();
                m_devices[index].compatibility = DiscoveredDevice::Compatible;
                rememberCompatible(m_devices[index].address, m_devices[index].name);
                emitDevice(index);
            });

    connect(m_serviceDiscovery, &QBluetoothServiceDiscoveryAgent::finished, this, [this]() {
        if (!m_probeActive)
            return;
        const int index = indexOf(m_probing);
        finishProbe(index >= 0 && m_devices[index].compatibility == DiscoveredDevice::Compatible
                        ? DiscoveredDevice::Compatible
                        : DiscoveredDevice::Incompatible);
    });

    connect(m_serviceDiscovery,
            QOverload<QBluetoothServiceDiscoveryAgent::Error>::of(&QBluetoothServiceDiscoveryAgent::error),
            this, [this](QBluetoothServiceDiscoveryAgent::Error) {
                if (!m_probeActive)
                    return;
                // stop() on timeout raises an error of its own; the timeout
                // handler has already said what happened.
                if (m_probeTimeout->isActive()) {
                    emit log(QStringLiteral("SDP query to %1 failed: %2")
                                 .arg(m_probing.toString(), m_serviceDiscovery->errorString()));
                }
                finishProbe(DiscoveredDevice::ProbeFailed);
            });

    m_probeTimeout = new QTimer(this);
    m_probeTimeout->setSingleShot(true);
    m_probeTimeout->setInterval(kProbeTimeoutMs);
    connect(m_probeTimeout, &QTimer::timeout, this, [this]() {
        if (!m_probeActive)
            return;
        emit log(QStringLiteral("SDP query to %1 timed out").arg(m_probing.toString()));
        m_serviceDiscovery->stop();
        finishProbe(DiscoveredDevice::ProbeFailed);
    });

    loadKnownDevices();
}

bool DeviceScanner::adapterAvailable() const
{
    return m_local->isValid();
}

QString DeviceScanner::adapterDescription() const
{
    if (!m_local->isValid())
        return QStringLiteral("No Bluetooth adapter found");
    return QStringLiteral("%1 (%2)").arg(m_local->name(), m_local->address().toString());
}

int DeviceScanner::indexOf(const QBluetoothAddress &address) const
{
    for (int i = 0; i < m_devices.size(); ++i)
        if (m_devices[i].address == address)
            return i;
    return -1;
}

void DeviceScanner::emitDevice(int index)
{
    if (index >= 0 && index < m_devices.size())
        emit deviceChanged(m_devices[index]);
}

bool DeviceScanner::shouldProbe(const DiscoveredDevice &device) const
{
    if (m_probeAllTypes || device.previouslyKnown || device.paired)
        return true;
    // A box running Linux advertises itself as a computer, or as
    // miscellaneous/uncategorised when the vendor never set a class of device.
    switch (device.majorClass) {
    case QBluetoothDeviceInfo::MiscellaneousDevice:
    case QBluetoothDeviceInfo::ComputerDevice:
#if QT_VERSION >= QT_VERSION_CHECK(5, 13, 0)
    case QBluetoothDeviceInfo::NetworkDevice:   // same value, renamed in 5.13
#else
    case QBluetoothDeviceInfo::LANAccessDevice: // Qt 5.12, Ubuntu 20.04
#endif
    case QBluetoothDeviceInfo::UncategorizedDevice:
        return true;
    default:
        return false;
    }
}

void DeviceScanner::loadKnownDevices()
{
    QSettings settings;
    const int count = settings.beginReadArray(QStringLiteral("knownDevices"));
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        const QString address = settings.value(QStringLiteral("address")).toString();
        if (address.isEmpty())
            continue;
        DiscoveredDevice device;
        device.address = QBluetoothAddress(address);
        device.name = settings.value(QStringLiteral("name")).toString();
        device.previouslyKnown = true;
        device.paired = m_local->isValid()
                        && m_local->pairingStatus(device.address) != QBluetoothLocalDevice::Unpaired;
        m_devices.append(device);
    }
    settings.endArray();
}

void DeviceScanner::rememberCompatible(const QBluetoothAddress &address, const QString &name)
{
    QSettings settings;
    QVector<QPair<QString, QString>> entries;
    const int count = settings.beginReadArray(QStringLiteral("knownDevices"));
    for (int i = 0; i < count; ++i) {
        settings.setArrayIndex(i);
        entries.append({settings.value(QStringLiteral("address")).toString(),
                        settings.value(QStringLiteral("name")).toString()});
    }
    settings.endArray();

    const QString addressText = address.toString();
    bool          found = false;
    for (auto &entry : entries) {
        if (entry.first == addressText) {
            entry.second = name;
            found = true;
        }
    }
    if (!found)
        entries.append({addressText, name});

    settings.beginWriteArray(QStringLiteral("knownDevices"), entries.size());
    for (int i = 0; i < entries.size(); ++i) {
        settings.setArrayIndex(i);
        settings.setValue(QStringLiteral("address"), entries[i].first);
        settings.setValue(QStringLiteral("name"), entries[i].second);
    }
    settings.endArray();
}

void DeviceScanner::refreshPairingState()
{
    if (!m_local->isValid())
        return;
    for (int i = 0; i < m_devices.size(); ++i) {
        const bool paired = m_local->pairingStatus(m_devices[i].address)
                            != QBluetoothLocalDevice::Unpaired;
        if (paired != m_devices[i].paired) {
            m_devices[i].paired = paired;
            emitDevice(i);
        }
    }
}

void DeviceScanner::start()
{
    if (m_busy)
        return;
    if (!m_local->isValid()) {
        emit phaseChanged(QStringLiteral("No Bluetooth adapter"), false);
        return;
    }
    if (m_local->hostMode() == QBluetoothLocalDevice::HostPoweredOff) {
        emit log(QStringLiteral("Adapter was powered off - turning it on"));
        m_local->powerOn();
    }

    m_busy = true;
    m_probeQueue.clear();
    for (int i = 0; i < m_devices.size(); ++i) {
        m_devices[i].compatibility = DiscoveredDevice::Unknown;
        m_devices[i].service = QBluetoothServiceInfo();
        m_devices[i].skipped = false;
        emitDevice(i);
    }

    emit phaseChanged(QStringLiteral("Scanning for Bluetooth devices..."), true);
    emit log(QStringLiteral("Starting inquiry on %1").arg(adapterDescription()));
    m_discovery->start(QBluetoothDeviceDiscoveryAgent::ClassicMethod);
}

void DeviceScanner::stop()
{
    m_probeQueue.clear();
    m_probeActive = false;
    m_probeTimeout->stop();
    m_discovery->stop();
    m_serviceDiscovery->stop();
    if (m_busy) {
        m_busy = false;
        emit phaseChanged(QStringLiteral("Scan stopped"), false);
        emit finished();
    }
}

void DeviceScanner::probeAddress(const QBluetoothAddress &address, const QString &name)
{
    int index = indexOf(address);
    if (index < 0) {
        DiscoveredDevice device;
        device.address = address;
        device.name = name;
        device.paired = m_local->isValid()
                        && m_local->pairingStatus(address) != QBluetoothLocalDevice::Unpaired;
        m_devices.append(device);
        index = m_devices.size() - 1;
        emitDevice(index);
    }
    if (!m_probeQueue.contains(address))
        m_probeQueue.append(address);
    if (!m_probeActive && m_probing.isNull()) {
        m_busy = true;
        startNextProbe();
    }
}

void DeviceScanner::startNextProbe()
{
    if (m_probeQueue.isEmpty()) {
        completeScan();
        return;
    }

    m_probing = m_probeQueue.takeFirst();
    const int index = indexOf(m_probing);

    m_serviceDiscovery->clear();
    if (!m_serviceDiscovery->setRemoteAddress(m_probing)) {
        // The previous query has not released the agent yet. Come back to it,
        // but do not spin forever on an agent that never goes idle.
        if (++m_agentBusyRetries > 40) {
            emit log(QStringLiteral("SDP agent stuck, skipping %1").arg(m_probing.toString()));
            if (index >= 0 && m_devices[index].compatibility != DiscoveredDevice::Compatible) {
                m_devices[index].compatibility = DiscoveredDevice::ProbeFailed;
                emitDevice(index);
            }
            m_agentBusyRetries = 0;
            m_probing = QBluetoothAddress();
            QTimer::singleShot(0, this, [this]() { startNextProbe(); });
            return;
        }
        m_probeQueue.prepend(m_probing);
        m_probing = QBluetoothAddress();
        QTimer::singleShot(250, this, [this]() { startNextProbe(); });
        return;
    }

    m_agentBusyRetries = 0;
    m_probeActive = true;
    if (index >= 0) {
        m_devices[index].compatibility = DiscoveredDevice::Probing;
        emitDevice(index);
        emit phaseChanged(QStringLiteral("Checking %1 for a BTerm agent...")
                              .arg(m_devices[index].name.isEmpty() ? m_probing.toString()
                                                                   : m_devices[index].name),
                          true);
    }

    m_serviceDiscovery->setUuidFilter(bterm::serviceUuid());
    m_probeTimeout->start();
    m_serviceDiscovery->start(QBluetoothServiceDiscoveryAgent::FullDiscovery);
}

void DeviceScanner::finishProbe(DiscoveredDevice::Compatibility result)
{
    if (!m_probeActive)
        return;
    m_probeActive = false;
    m_probeTimeout->stop();

    const int index = indexOf(m_probing);
    if (index >= 0 && m_devices[index].compatibility != DiscoveredDevice::Compatible) {
        m_devices[index].compatibility = result;
        emitDevice(index);
    }
    m_probing = QBluetoothAddress();
    QTimer::singleShot(0, this, [this]() { startNextProbe(); });
}

void DeviceScanner::completeScan()
{
    m_probing = QBluetoothAddress();
    m_probeActive = false;
    m_probeTimeout->stop();

    // Nothing may be left in a transient state once the scan is over.
    for (int i = 0; i < m_devices.size(); ++i) {
        if (m_devices[i].compatibility == DiscoveredDevice::Probing) {
            m_devices[i].compatibility = DiscoveredDevice::ProbeFailed;
            emitDevice(i);
        }
    }

    if (!m_busy)
        return; // already reported; a stray signal must not fire finished() twice
    m_busy = false;

    int compatible = 0;
    for (const DiscoveredDevice &device : qAsConst(m_devices))
        if (device.compatibility == DiscoveredDevice::Compatible)
            ++compatible;
    emit phaseChanged(QStringLiteral("Scan complete - %1 BTerm box(es) available").arg(compatible),
                      false);
    emit finished();
}
