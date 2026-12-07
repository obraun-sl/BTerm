#include "BTermConnection.hpp"

#include <QBluetoothDeviceDiscoveryAgent>
#include <QBluetoothDeviceInfo>
#include <QBluetoothLocalDevice>
#include <QBluetoothSocket>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QTimer>

using bterm::MsgType;

namespace {
constexpr int kKeepaliveMs = 20000;
// Three missed keepalives: the link is gone even if the socket has not noticed.
constexpr qint64 kSilenceLimitMs = 70000;
// A Bluetooth inquiry takes ~20 s and a distant box can be missed on the first
// pass, so give the search two rounds before giving up.
constexpr int kLocateTimeoutMs = 50000;
// RFCOMM connects do fail on a weak link, and an SDP query right after a
// previous session hung up often comes back empty. Retrying quietly beats
// making the user press Connect again.
constexpr int kMaxConnectAttempts = 3;

QString pinKey(const QBluetoothAddress &address)
{
    return QStringLiteral("hostKeys/%1").arg(address.toString().toUpper());
}

QByteArray pinnedKey(const QBluetoothAddress &address)
{
    QSettings        settings;
    const QByteArray key = QByteArray::fromBase64(settings.value(pinKey(address)).toString().toLatin1());
    return key.size() == bterm::kKeySize ? key : QByteArray();
}

// Frames an agent may send inside the encrypted channel.
bool isInnerAgentType(MsgType type)
{
    switch (type) {
    case MsgType::AuthResult:
    case MsgType::Data:
    case MsgType::Exit:
    case MsgType::Ping:
    case MsgType::Pong:
    case MsgType::FileAccept:
    case MsgType::FileAck:
    case MsgType::FileResult:
    case MsgType::FileAbort:
        return true;
    default:
        return false;
    }
}
} // namespace

BTermConnection::BTermConnection(QObject *parent) : QObject(parent)
{
    m_local = new QBluetoothLocalDevice(this);

    connect(m_local, &QBluetoothLocalDevice::pairingFinished, this,
            [this](const QBluetoothAddress &address, QBluetoothLocalDevice::Pairing pairing) {
                if (address != m_address || m_state != State::Pairing)
                    return;
                if (pairing == QBluetoothLocalDevice::Unpaired) {
                    fail(tr("The box refused to pair."));
                    return;
                }
                emit log(tr("Paired with %1").arg(address.toString()));
                openSocket();
            });

    // Whatever the box is, a code to compare is the user's decision, never ours.
    connect(m_local, &QBluetoothLocalDevice::pairingDisplayConfirmation, this,
            [this](const QBluetoothAddress &address, const QString &pin) {
                if (address != m_address || m_state != State::Pairing) {
                    m_local->pairingConfirmation(false);
                    return;
                }
                emit log(tr("Pairing code %1 to confirm").arg(pin));
                emit pairingConfirmationRequested(pin);
            });

    connect(m_local, &QBluetoothLocalDevice::error, this, [this](QBluetoothLocalDevice::Error) {
        if (m_state == State::Pairing)
            fail(tr("Pairing with %1 failed. Move closer to the box, scan again and retry.")
                     .arg(m_peerName));
    });

    m_locateTimeout = new QTimer(this);
    m_locateTimeout->setSingleShot(true);
    m_locateTimeout->setInterval(kLocateTimeoutMs);
    connect(m_locateTimeout, &QTimer::timeout, this, [this]() {
        if (m_state != State::Locating)
            return;
        if (m_locator)
            m_locator->stop();
        // Last resort: BlueZ may still know the device from an earlier scan.
        emit log(tr("Box not seen during the scan, trying to pair anyway"));
        requestPairing();
    });

    m_keepalive = new QTimer(this);
    m_keepalive->setInterval(kKeepaliveMs);
    connect(m_keepalive, &QTimer::timeout, this, [this]() {
        if (m_lastTraffic.isValid() && m_lastTraffic.elapsed() > kSilenceLimitMs) {
            fail(tr("The box stopped answering."));
            return;
        }
        sendFrame(MsgType::Ping);
    });
}

BTermConnection::~BTermConnection()
{
    // The owner is being destroyed too: no state change may reach it now.
    blockSignals(true);
    teardown();
}

void BTermConnection::setState(State state, const QString &detail)
{
    m_state = state;
    emit stateChanged(state, detail);
}

// ------------------------------------------------------------ pinning ----

bool BTermConnection::peerKeyTrusted() const
{
    return m_peerKey.size() == bterm::kKeySize && pinnedKey(m_address) == m_peerKey;
}

void BTermConnection::trustPeerKey()
{
    if (m_peerKey.size() != bterm::kKeySize || !m_channel.established())
        return;
    QSettings settings;
    settings.setValue(pinKey(m_address), QString::fromLatin1(m_peerKey.toBase64()));
    m_info[QStringLiteral("first_contact")] = false;
    emit log(tr("Remembered the identity of %1: %2").arg(m_address.toString(), peerFingerprint()));
}

QString BTermConnection::pinnedFingerprint(const QBluetoothAddress &address)
{
    return bterm::keyFingerprint(pinnedKey(address));
}

void BTermConnection::forgetHostKey(const QBluetoothAddress &address)
{
    QSettings settings;
    settings.remove(pinKey(address));
}

// ------------------------------------------------------------ connect ----

void BTermConnection::start(const QBluetoothAddress &address, const QString &name,
                            const QBluetoothServiceInfo &service)
{
    if (m_state != State::Idle)
        close();

    ++m_generation;
    m_address = address;
    m_peerName = name.isEmpty() ? address.toString() : name;
    m_service = service;
    m_helloBytes.clear();
    m_peerKey.clear();
    m_info = QJsonObject();
    m_channel.clear();
    m_connectAttempts = 0;
    m_pairingRequested = false;
    m_reader.reset();

    if (!m_local->isValid()) {
        fail(tr("No Bluetooth adapter available on this computer."));
        return;
    }
    if (m_local->hostMode() == QBluetoothLocalDevice::HostPoweredOff)
        m_local->powerOn();

    if (m_local->pairingStatus(address) != QBluetoothLocalDevice::Unpaired)
        openSocket();
    else
        locateThenPair();
}

void BTermConnection::locateThenPair()
{
    // BlueZ can only pair with a device it currently knows about. Rather than
    // leaving that to chance, look for it and pair the moment it shows up.
    setState(State::Locating, tr("Looking for %1...").arg(m_peerName));

    if (!m_locator) {
        m_locator = new QBluetoothDeviceDiscoveryAgent(this);
        m_locator->setInquiryType(QBluetoothDeviceDiscoveryAgent::GeneralUnlimitedInquiry);
        connect(m_locator, &QBluetoothDeviceDiscoveryAgent::deviceDiscovered, this,
                [this](const QBluetoothDeviceInfo &info) {
                    if (m_state != State::Locating || info.address() != m_address)
                        return;
                    m_locator->stop();
                    m_locateTimeout->stop();
                    requestPairing();
                });
        connect(m_locator, &QBluetoothDeviceDiscoveryAgent::finished, this, [this]() {
            if (m_state != State::Locating)
                return;
            // One inquiry was not enough; the timeout allows a second pass.
            if (m_locateTimeout->isActive())
                m_locator->start(QBluetoothDeviceDiscoveryAgent::ClassicMethod);
        });
    }

    m_locateTimeout->start();
    m_locator->start(QBluetoothDeviceDiscoveryAgent::ClassicMethod);
}

void BTermConnection::requestPairing()
{
    if (m_pairingRequested)
        return;
    m_pairingRequested = true;
    setState(State::Pairing, tr("Pairing with %1...").arg(m_peerName));
    emit log(tr("Requesting pairing with %1").arg(m_address.toString()));
    // AuthorizedPaired also marks the box trusted, so BlueZ keeps the link key
    // and never asks for service authorisation again.
    m_local->requestPairing(m_address, QBluetoothLocalDevice::AuthorizedPaired);
}

void BTermConnection::confirmPairing(bool accept)
{
    m_local->pairingConfirmation(accept && m_state == State::Pairing);
}

void BTermConnection::openSocket()
{
    ++m_connectAttempts;
    setState(State::Connecting, m_connectAttempts > 1
                                    ? tr("Connecting to %1 (retry)...").arg(m_peerName)
                                    : tr("Connecting to %1...").arg(m_peerName));

    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->deleteLater();
    }
    m_reader.reset();
    m_socket = new QBluetoothSocket(QBluetoothServiceInfo::RfcommProtocol, this);
    // An encrypted, authenticated link at the Bluetooth level too. The
    // session does not rely on it - it carries its own encryption - but
    // there is no reason to accept less.
    m_socket->setPreferredSecurityFlags(QBluetooth::Authentication | QBluetooth::Encryption);

    connect(m_socket, &QBluetoothSocket::connected, this, [this]() {
        emit log(tr("RFCOMM channel open"));
        m_lastTraffic.start();
        m_keepalive->start();
        setState(State::Handshaking, tr("Waiting for the agent..."));
    });
    connect(m_socket, &QBluetoothSocket::readyRead, this, &BTermConnection::onReadyRead);
    connect(m_socket, &QBluetoothSocket::bytesWritten, this, [this](qint64) {
        if (m_socket && m_socket->bytesToWrite() == 0)
            emit writeQueueDrained();
    });
    connect(m_socket, &QBluetoothSocket::disconnected, this, [this]() {
        if (m_state == State::Closing || m_state == State::Idle)
            return;
        fail(tr("The connection to %1 was closed.").arg(m_peerName));
    });
    connect(m_socket, QOverload<QBluetoothSocket::SocketError>::of(&QBluetoothSocket::error), this,
            [this](QBluetoothSocket::SocketError) { onSocketError(); });

    // The record from the scan carries the RFCOMM channel, so connecting with
    // it needs no SDP round trip - which is by far the most reliable path.
    // Only the last attempt resolves the UUID from scratch, in case the agent
    // was restarted on a different channel since the scan.
    if (m_service.isValid() && m_connectAttempts < kMaxConnectAttempts)
        m_socket->connectToService(m_service);
    else
        m_socket->connectToService(m_address, bterm::serviceUuid());
}

void BTermConnection::onSocketError()
{
    if (m_state == State::Closing || m_state == State::Idle)
        return;

    const QString reason = m_socket ? m_socket->errorString() : tr("unknown error");
    if (m_state == State::Connecting && m_connectAttempts < kMaxConnectAttempts) {
        const int backoffMs = 1500 * m_connectAttempts;
        emit log(tr("Connection attempt %1 failed (%2), retrying in %3 s")
                     .arg(m_connectAttempts).arg(reason).arg(backoffMs / 1000.0, 0, 'g', 2));
        const quint64 generation = m_generation;
        QTimer::singleShot(backoffMs, this, [this, generation]() {
            if (generation == m_generation && m_state == State::Connecting)
                openSocket();
        });
        return;
    }
    if (m_state == State::Connecting) {
        fail(tr("Could not open a session on %1 after %2 attempts (%3). Move closer to the box, "
                "check that bterm-agent is running, then scan and retry.")
                 .arg(m_peerName, QString::number(kMaxConnectAttempts), reason));
        return;
    }
    fail(tr("Bluetooth error: %1").arg(reason));
}

// ------------------------------------------------------------ receive ----

void BTermConnection::onReadyRead()
{
    m_lastTraffic.restart();
    m_reader.append(m_socket->readAll());

    // fail() and Exit tear the connection down; stop at once when they do.
    const quint64 generation = m_generation;
    bterm::Frame  frame;
    while (generation == m_generation && m_state != State::Idle && m_reader.next(frame)) {
        if (frame.type != MsgType::Secure) {
            handleClearFrame(frame);
            continue;
        }
        if (!m_channel.established()) {
            fail(tr("The agent sent an encrypted frame before the key exchange."));
            return;
        }
        QByteArray inner;
        QString    error;
        if (!m_channel.decrypt(frame.payload, &inner, &error) || inner.isEmpty()) {
            fail(tr("A frame from the box failed its integrity check (%1). The link may be under "
                    "attack; the session was closed.")
                     .arg(error.isEmpty() ? tr("empty frame") : error));
            return;
        }
        bterm::Frame clear;
        clear.type = MsgType(quint8(inner.at(0)));
        clear.payload = inner.mid(1);
        if (!isInnerAgentType(clear.type)) {
            fail(tr("The agent sent an unexpected %1 frame.").arg(bterm::msgTypeName(clear.type)));
            return;
        }
        handleFrame(clear);
    }

    if (generation == m_generation && m_state != State::Idle && m_reader.failed())
        fail(tr("The agent sent something unexpected (%1).").arg(m_reader.errorString()));
}

void BTermConnection::handleClearFrame(const bterm::Frame &frame)
{
    // Once the channel is up, a frame in the clear can only be an injection.
    if (m_channel.established()) {
        fail(tr("Received an unencrypted %1 frame on an encrypted session; it was closed.")
                 .arg(bterm::msgTypeName(frame.type)));
        return;
    }

    switch (frame.type) {
    case MsgType::Hello:
        handleHello(frame.payload);
        break;
    case MsgType::KeyExchange2:
        handleKeyExchange(frame.payload);
        break;
    case MsgType::Ping:
        sendFrame(MsgType::Pong, frame.payload.left(64));
        break;
    case MsgType::Pong:
        break;
    case MsgType::Exit: {
        // Unauthenticated - typically "too many sessions" - so only shown,
        // never trusted for anything.
        const QJsonObject object = frame.json();
        emit sessionEnded(object.value(QStringLiteral("code")).toInt(-1),
                          object.value(QStringLiteral("reason")).toString().left(200));
        teardown();
        break;
    }
    default:
        fail(tr("The agent sent %1 before the key exchange.").arg(bterm::msgTypeName(frame.type)));
        break;
    }
}

void BTermConnection::handleHello(const QByteArray &payload)
{
    if (!m_helloBytes.isEmpty()) {
        fail(tr("The agent sent its greeting twice."));
        return;
    }
    m_helloBytes = payload;
    const QJsonObject hello = QJsonDocument::fromJson(payload).object();
    const int         proto = hello.value(QStringLiteral("proto")).toInt();
    const QString     agent = hello.value(QStringLiteral("agent")).toString().left(32);
    if (proto != int(bterm::kProtocolVersion)) {
        if (proto < int(bterm::kProtocolVersion)) {
            fail(tr("%1 runs BTerm agent %2, which predates encrypted sessions. Update the agent "
                    "on the box to %3.")
                     .arg(m_peerName, agent.isEmpty() ? tr("(unknown)") : agent,
                          QStringLiteral(BTERM_VERSION)));
        } else {
            fail(tr("The agent speaks protocol %1 and this client speaks %2. Update BTerm.")
                     .arg(proto).arg(bterm::kProtocolVersion));
        }
        return;
    }

    const QByteArray key = QByteArray::fromBase64(hello.value(QStringLiteral("hostkey")).toString().toLatin1());
    if (key.size() != bterm::kKeySize) {
        fail(tr("The agent did not present a valid host key."));
        return;
    }
    m_peerKey = key;

    const QByteArray pinned = pinnedKey(m_address);
    if (!pinned.isEmpty() && pinned != key) {
        emit log(tr("Host key mismatch for %1: remembered %2, presented %3")
                     .arg(m_address.toString(), bterm::keyFingerprint(pinned), peerFingerprint()));
        emit hostKeyChanged(bterm::keyFingerprint(pinned), peerFingerprint());
        fail(tr("The identity of %1 has changed. Nothing was sent to it.").arg(m_peerName));
        return;
    }

    QString    error;
    QByteArray message;
    if (!m_channel.startInitiator(key, bterm::handshakePrologue(m_helloBytes), &error)
        || !m_channel.writeMessage1(QByteArray(), &message, &error)) {
        fail(tr("Key exchange failed: %1").arg(error));
        return;
    }
    emit log(tr("Agent %1, host key %2%3")
                 .arg(agent, peerFingerprint(),
                      pinned.isEmpty() ? tr(" (first contact)") : tr(" (matches)")));
    send(bterm::encodeFrame(MsgType::KeyExchange1, message));
    setState(State::Handshaking, tr("Securing the channel to %1...").arg(m_peerName));
}

void BTermConnection::handleKeyExchange(const QByteArray &payload)
{
    if (m_peerKey.isEmpty() || m_channel.established()) {
        fail(tr("Unexpected key exchange message."));
        return;
    }
    QString    error;
    QByteArray sealedInfo;
    if (!m_channel.readMessage2(payload, &sealedInfo, &error)) {
        fail(tr("%1 could not prove it holds its host key (%2). Nothing was sent to it.")
                 .arg(m_peerName, error));
        return;
    }

    m_info = QJsonDocument::fromJson(sealedInfo).object();
    m_info[QStringLiteral("fingerprint")] = peerFingerprint();
    m_info[QStringLiteral("first_contact")] = pinnedKey(m_address).isEmpty();
    emit log(tr("Encrypted channel open: %1 on %2 (%3)")
                 .arg(m_info.value(QStringLiteral("agent")).toString(),
                      m_info.value(QStringLiteral("host")).toString(),
                      m_info.value(QStringLiteral("model")).toString()));
    setState(State::SignIn, tr("Connected to %1").arg(m_peerName));
    emit readyToSignIn(m_info);
}

void BTermConnection::handleFrame(const bterm::Frame &frame)
{
    // On first contact the channel is up before the user has accepted the
    // key, so the box is not trusted yet: it must not be able to claim a
    // sign-in nobody asked for, or put text in the terminal before one.
    if (frame.type == MsgType::AuthResult && m_state != State::Authenticating) {
        fail(tr("The agent sent a sign-in result nobody asked for."));
        return;
    }
    switch (frame.type) {
    case MsgType::Data:
    case MsgType::FileAccept:
    case MsgType::FileAck:
    case MsgType::FileResult:
    case MsgType::FileAbort:
        if (m_state != State::Ready) {
            fail(tr("The agent sent %1 before sign-in.").arg(bterm::msgTypeName(frame.type)));
            return;
        }
        break;
    default:
        break;
    }

    switch (frame.type) {
    case MsgType::AuthResult: {
        const QJsonObject object = frame.json();
        const bool        ok = object.value(QStringLiteral("ok")).toBool();
        if (ok)
            setState(State::Ready,
                     tr("Signed in as %1").arg(object.value(QStringLiteral("user")).toString()));
        else
            setState(State::SignIn, tr("Sign-in refused"));
        emit authenticationResult(ok, object.value(QStringLiteral("message")).toString(),
                                  object.value(QStringLiteral("needs_pairing")).toBool());
        break;
    }

    case MsgType::Data:
        emit dataReceived(frame.payload);
        break;

    case MsgType::Exit: {
        const QJsonObject object = frame.json();
        emit sessionEnded(object.value(QStringLiteral("code")).toInt(-1),
                          object.value(QStringLiteral("reason")).toString());
        teardown();
        break;
    }

    case MsgType::FileAccept: {
        const QJsonObject object = frame.json();
        emit fileAccepted(bterm::jsonToInt64(object.value(QStringLiteral("id")), -1),
                          object.value(QStringLiteral("ok")).toBool(),
                          object.value(QStringLiteral("path")).toString(),
                          object.value(QStringLiteral("message")).toString());
        break;
    }

    case MsgType::FileAck: {
        const QJsonObject object = frame.json();
        emit fileAcknowledged(bterm::jsonToInt64(object.value(QStringLiteral("id")), -1),
                              bterm::jsonToInt64(object.value(QStringLiteral("received")), 0));
        break;
    }

    case MsgType::FileResult: {
        const QJsonObject object = frame.json();
        emit fileFinished(bterm::jsonToInt64(object.value(QStringLiteral("id")), -1),
                          object.value(QStringLiteral("ok")).toBool(),
                          object.value(QStringLiteral("path")).toString(),
                          bterm::jsonToInt64(object.value(QStringLiteral("bytes")), 0),
                          object.value(QStringLiteral("message")).toString());
        break;
    }

    case MsgType::FileAbort: {
        const QJsonObject object = frame.json();
        emit fileFinished(bterm::jsonToInt64(object.value(QStringLiteral("id")), -1), false,
                          QString(), 0, object.value(QStringLiteral("reason")).toString());
        break;
    }

    case MsgType::Ping:
        sendFrame(MsgType::Pong, frame.payload.left(64));
        break;
    case MsgType::Pong:
        break;

    default:
        break;
    }
}

// --------------------------------------------------------------- send ----

bool BTermConnection::authenticate(const QString &user, const QString &password, int columns, int rows)
{
    // The one rule that makes the encryption worth anything: the password
    // goes to a key the user has accepted, inside the channel, or nowhere.
    if (m_state != State::SignIn || !m_channel.established() || !peerKeyTrusted()) {
        emit log(tr("Not sending credentials: the box is not waiting for them or its identity is not trusted"));
        return false;
    }
    setState(State::Authenticating, tr("Signing in as %1...").arg(user));
    QByteArray payload = QJsonDocument(QJsonObject{{QStringLiteral("user"), user},
                                                   {QStringLiteral("password"), password},
                                                   {QStringLiteral("cols"), columns},
                                                   {QStringLiteral("rows"), rows},
                                                   {QStringLiteral("term"),
                                                    QStringLiteral("xterm-256color")}})
                             .toJson(QJsonDocument::Compact);
    sendFrame(MsgType::AuthRequest, payload);
    bterm::secureWipe(payload);
    return true;
}

void BTermConnection::sendData(const QByteArray &bytes)
{
    if (m_state == State::Ready)
        sendFrame(MsgType::Data, bytes);
}

void BTermConnection::sendResize(int columns, int rows)
{
    if (m_state == State::Ready || m_state == State::Authenticating) {
        sendJson(MsgType::Resize, {{QStringLiteral("cols"), columns}, {QStringLiteral("rows"), rows}});
    }
}

bool BTermConnection::supportsFileUpload() const
{
    const QJsonArray features = m_info.value(QStringLiteral("features")).toArray();
    for (const QJsonValue &value : features) {
        if (value.toString() == QLatin1String(bterm::kFeatureFileUpload))
            return true;
    }
    return false;
}

qint64 BTermConnection::queuedBytes() const
{
    return m_socket ? m_socket->bytesToWrite() : 0;
}

void BTermConnection::sendFileStart(qint64 id, const QString &name, qint64 size,
                                    const QString &destination, int mode, bool overwrite)
{
    if (m_state != State::Ready)
        return;
    sendJson(MsgType::FileStart, {{QStringLiteral("id"), double(id)},
                                  {QStringLiteral("name"), name},
                                  {QStringLiteral("size"), double(size)},
                                  {QStringLiteral("dest"), destination},
                                  {QStringLiteral("mode"), mode},
                                  {QStringLiteral("overwrite"), overwrite}});
}

void BTermConnection::sendFileChunk(const QByteArray &bytes)
{
    if (m_state == State::Ready)
        sendFrame(MsgType::FileChunk, bytes);
}

void BTermConnection::sendFileEnd(qint64 id, const QString &sha256Hex)
{
    if (m_state == State::Ready)
        sendJson(MsgType::FileEnd, {{QStringLiteral("id"), double(id)},
                                    {QStringLiteral("sha256"), sha256Hex}});
}

void BTermConnection::sendFileAbort(qint64 id, const QString &reason)
{
    if (m_state == State::Ready)
        sendJson(MsgType::FileAbort, {{QStringLiteral("id"), double(id)},
                                      {QStringLiteral("reason"), reason}});
}

void BTermConnection::send(const QByteArray &bytes)
{
    if (m_socket && m_socket->state() == QBluetoothSocket::ConnectedState)
        m_socket->write(bytes);
}

void BTermConnection::sendFrame(MsgType type, const QByteArray &payload)
{
    if (m_channel.established()) {
        QByteArray inner;
        inner.reserve(1 + payload.size());
        inner.append(char(quint8(type)));
        inner.append(payload);
        QByteArray sealed;
        QString    error;
        const bool ok = m_channel.encrypt(inner, &sealed, &error);
        if (type == MsgType::AuthRequest)
            bterm::secureWipe(inner);
        if (!ok) {
            fail(tr("Encryption failed: %1").arg(error));
            return;
        }
        send(bterm::encodeFrame(MsgType::Secure, sealed));
        return;
    }
    // Before the key exchange only keepalives may go out; anything else in
    // the clear would defeat the point.
    if (type == MsgType::Ping || type == MsgType::Pong)
        send(bterm::encodeFrame(type, payload));
    else
        emit log(tr("Not sending %1 before the channel is encrypted").arg(bterm::msgTypeName(type)));
}

void BTermConnection::sendJson(MsgType type, const QJsonObject &object)
{
    sendFrame(type, QJsonDocument(object).toJson(QJsonDocument::Compact));
}

void BTermConnection::fail(const QString &reason)
{
    if (m_state == State::Idle)
        return;
    emit failed(reason);
    teardown();
}

void BTermConnection::close()
{
    if (m_state == State::Idle)
        return;
    setState(State::Closing, tr("Disconnecting..."));
    teardown();
}

void BTermConnection::teardown()
{
    ++m_generation;
    m_keepalive->stop();
    m_locateTimeout->stop();
    if (m_locator)
        m_locator->stop();
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->close();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    m_reader.reset();
    m_channel.clear();
    if (m_state != State::Idle)
        setState(State::Idle, tr("Disconnected"));
}
