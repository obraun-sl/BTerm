#pragma once

// Drives one session: locate the box, pair if needed, open the RFCOMM
// channel, check the box's host key, run the key exchange, sign in, then
// shuttle bytes both ways - everything after the key exchange encrypted.

#include "common/BTermProtocol.hpp"
#include "common/SecureChannel.hpp"

#include <QBluetoothAddress>
#include <QBluetoothServiceInfo>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>

class QBluetoothSocket;
class QBluetoothLocalDevice;
class QBluetoothDeviceDiscoveryAgent;
class QTimer;

class BTermConnection : public QObject
{
    Q_OBJECT

public:
    // SignIn: the channel is encrypted and the box waits for credentials.
    enum class State { Idle, Locating, Pairing, Connecting, Handshaking, SignIn, Authenticating, Ready, Closing };
    Q_ENUM(State)

    explicit BTermConnection(QObject *parent = nullptr);
    ~BTermConnection() override;

    State             state() const { return m_state; }
    bool              active() const { return m_state != State::Idle; }
    QString           peerName() const { return m_peerName; }
    QBluetoothAddress peerAddress() const { return m_address; }
    // What the box said about itself inside the encrypted channel, plus
    // "fingerprint" and "first_contact".
    QJsonObject       info() const { return m_info; }

    // The box's key as presented in this session, and whether it is the one
    // remembered for this address. A password is only ever sent to a
    // remembered key: on first contact, call trustPeerKey() once the user
    // has accepted it.
    QString peerFingerprint() const { return bterm::keyFingerprint(m_peerKey); }
    bool    peerKeyTrusted() const;
    void    trustPeerKey();

    // The pin store, per Bluetooth address.
    static QString pinnedFingerprint(const QBluetoothAddress &address);
    static void    forgetHostKey(const QBluetoothAddress &address);

    // False against an agent too old to know the upload frames. Sending them
    // anyway would look like a desynchronised stream and drop the session.
    bool supportsFileUpload() const;
    // What the socket has not pushed out yet, for pacing a transfer.
    qint64 queuedBytes() const;

    void start(const QBluetoothAddress &address, const QString &name,
               const QBluetoothServiceInfo &service);
    // Refused (returns false) unless the channel is up and the key trusted.
    bool authenticate(const QString &user, const QString &password, int columns, int rows);
    void sendData(const QByteArray &bytes);
    void sendResize(int columns, int rows);
    void close();

    // Answer to pairingConfirmationRequested().
    void confirmPairing(bool accept);

    // The id is echoed by the agent so a late answer from a cancelled
    // transfer can never be mistaken for an answer about the next one.
    void sendFileStart(qint64 id, const QString &name, qint64 size, const QString &destination,
                       int mode, bool overwrite);
    void sendFileChunk(const QByteArray &bytes);
    void sendFileEnd(qint64 id, const QString &sha256Hex);
    void sendFileAbort(qint64 id, const QString &reason);

signals:
    void stateChanged(State state, const QString &detail);
    // The encrypted channel is up; time to ask for credentials.
    void readyToSignIn(const QJsonObject &info);
    // The box presented a different key than the one remembered for it. The
    // connection is dropped right after.
    void hostKeyChanged(const QString &rememberedFingerprint, const QString &presentedFingerprint);
    // Bluetooth asks the user to compare a code shown on both devices.
    void pairingConfirmationRequested(const QString &code);
    void authenticationResult(bool ok, const QString &message, bool needsPairing);
    void dataReceived(const QByteArray &bytes);
    void sessionEnded(int exitCode, const QString &reason);
    void fileAccepted(qint64 id, bool ok, const QString &path, const QString &message);
    void fileAcknowledged(qint64 id, qint64 received);
    void fileFinished(qint64 id, bool ok, const QString &path, qint64 bytes,
                      const QString &message);
    void writeQueueDrained();
    void failed(const QString &reason);
    void log(const QString &text);

private:
    void setState(State state, const QString &detail);
    void locateThenPair();
    void requestPairing();
    void openSocket();
    void onSocketError();
    void onReadyRead();
    void handleClearFrame(const bterm::Frame &frame);
    void handleHello(const QByteArray &payload);
    void handleKeyExchange(const QByteArray &payload);
    void handleFrame(const bterm::Frame &frame);
    void send(const QByteArray &bytes);
    void sendFrame(bterm::MsgType type, const QByteArray &payload = {});
    void sendJson(bterm::MsgType type, const QJsonObject &object);
    void fail(const QString &reason);
    void teardown();

    QBluetoothLocalDevice          *m_local = nullptr;
    QBluetoothSocket               *m_socket = nullptr;
    QBluetoothDeviceDiscoveryAgent *m_locator = nullptr;
    QTimer                         *m_locateTimeout = nullptr;
    QTimer                         *m_keepalive = nullptr;

    bterm::FrameReader    m_reader;
    bterm::SecureChannel  m_channel;
    State                 m_state = State::Idle;
    QBluetoothAddress     m_address;
    QString               m_peerName;
    QBluetoothServiceInfo m_service;
    QByteArray            m_helloBytes;
    QByteArray            m_peerKey;
    QJsonObject           m_info;
    QElapsedTimer         m_lastTraffic;
    int                   m_connectAttempts = 0;
    bool                  m_pairingRequested = false;
    // Bumped by start() and teardown(): a retry scheduled for an earlier
    // connection must never touch the current one.
    quint64               m_generation = 0;
};
