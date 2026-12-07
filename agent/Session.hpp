#pragma once

// One Bluetooth client: Hello, key exchange, password check, then a plain
// byte pump between the RFCOMM socket and the pty - every frame after the key
// exchange sealed by the SecureChannel.

#include "agent/AgentConfig.hpp"
#include "agent/UserAccount.hpp"
#include "common/BTermProtocol.hpp"
#include "common/SecureChannel.hpp"

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QObject>
#include <QPointer>

class QBluetoothSocket;
class QTimer;
class AuthThrottle;
class BluezControl;
class FileReceiver;
class PamAuthenticator;
class PtySession;

class Session : public QObject
{
    Q_OBJECT

public:
    Session(QBluetoothSocket *socket, const AgentConfig &config, BluezControl *bluez,
            const bterm::HostKey &hostKey, AuthThrottle *throttle, QObject *parent = nullptr);
    ~Session() override;

    // Sends the handshake. Called once the owner has connected to message(),
    // otherwise the first - and most useful - log line goes nowhere.
    void begin();

    QString peerAddress() const { return m_peerAddress; }
    bool    signedIn() const { return m_state == State::Running; }

    // Sends a reason to the client, then hangs up.
    void rejectAndClose(const QString &reason);

signals:
    void message(const QString &text);
    void closed();

private:
    enum class State { KeyExchange, SignIn, Authenticating, Running, Closing };

    void onReadyRead();
    void handleWireFrame(const bterm::Frame &frame);
    void handleKeyExchange(const QByteArray &packet);
    void handleFrame(const bterm::Frame &frame);
    void handleAuthRequest(const QJsonObject &request);
    void handleFileStart(const QJsonObject &request);
    void handleFileChunk(const QByteArray &bytes);
    void handleFileEnd(const QJsonObject &request);
    void sendFileAck(bool force);
    void failUpload(const QString &message);
    void clearUpload();
    void onAuthFinished(bool ok, const QString &pamMessage);
    void failSignIn(const QString &clientMessage, const QString &logReason);
    void protocolError(const QString &detail);
    void sendHello();
    QJsonObject sessionInfo(bool paired) const;
    void send(const QByteArray &bytes);
    void sendFrame(bterm::MsgType type, const QByteArray &payload = {});
    void sendJson(bterm::MsgType type, const QJsonObject &object);
    void updateFlowControl();
    void checkLiveness();
    void finish(int exitCode, const QString &reason);
    void emitClosedOnce();

    // False with a message for the client and a reason for the log. The
    // client message never tells an unknown account from a wrong password.
    bool checkPolicy(const QString &user, UserAccount *account, QString *clientMessage,
                     QString *logReason) const;

    QBluetoothSocket     *m_socket = nullptr;
    AgentConfig           m_config;
    BluezControl         *m_bluez = nullptr;
    const bterm::HostKey &m_hostKey;
    AuthThrottle         *m_throttle = nullptr;
    bterm::FrameReader    m_reader;
    bterm::SecureChannel  m_channel;
    QByteArray            m_helloBytes;
    State                 m_state = State::KeyExchange;

    QString     m_peerAddress;
    QString     m_user;
    UserAccount m_account;
    int         m_cols = 80;
    int         m_rows = 24;
    QString     m_term = QStringLiteral("xterm-256color");
    int         m_failedAttempts = 0;

    FileReceiver      *m_upload = nullptr;
    QCryptographicHash m_uploadHash{QCryptographicHash::Sha256};
    QString            m_uploadName;
    qint64             m_uploadId = 0;
    qint64             m_uploadSize = 0;
    qint64             m_uploadAcked = 0;
    QElapsedTimer      m_uploadAckClock;
    bool               m_uploadEnded = false;

    PamAuthenticator *m_pam = nullptr;
    PtySession       *m_pty = nullptr;
    bool              m_outputPaused = false;
    bool              m_closedEmitted = false;
    QTimer           *m_watchdog = nullptr;
    QTimer           *m_signInDeadline = nullptr;
    QElapsedTimer     m_lastInbound;
};
