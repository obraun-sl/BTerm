#include "agent/Session.hpp"

#include "agent/AuthThrottle.hpp"
#include "agent/BluezControl.hpp"
#include "agent/FileReceiver.hpp"
#include "agent/PamAuthenticator.hpp"
#include "agent/PtySession.hpp"

#include <QBluetoothSocket>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSysInfo>
#include <QTimer>

#include <fcntl.h>
#include <pwd.h>
#include <unistd.h>

using bterm::MsgType;

namespace {

// Queue high-water mark. RFCOMM moves on the order of 100 kB/s, a chatty
// command can produce far more than that.
constexpr qint64 kPauseAbove  = 256 * 1024;
constexpr qint64 kResumeBelow = 64 * 1024;
constexpr int    kChunk       = 4096;

// A client that is killed, goes out of range or has its battery pulled leaves
// no trace on RFCOMM: the link simply stops carrying data. Without this the
// session - and the Bluetooth link behind it - would stay wedged and block
// every later connection attempt, which is exactly when a rescue tool is
// needed most.
constexpr int    kProbeIntervalMs = 30000;
constexpr qint64 kIdleLimitMs     = 120000;

// Keepalives alone would let a peer that never signs in hold a session slot
// forever; the box only has a few. This bounds the key exchange and sign-in,
// typing the password included.
constexpr int kSignInDeadlineMs = 90000;

// A refused account is answered as late as PAM answers a wrong password
// (pam_unix sleeps ~2 s), so timing does not tell the two apart either.
constexpr int kPolicyFailDelayMs = 2000;

// Upload acknowledgements travel back over the same link as the shell output,
// so they are coalesced instead of answering every 4 kB chunk.
constexpr qint64 kAckEveryBytes = 32 * 1024;
constexpr qint64 kAckEveryMs    = 250;

QString humanSize(qint64 bytes)
{
    if (bytes >= 1024 * 1024)
        return QStringLiteral("%1 MB").arg(double(bytes) / (1024 * 1024), 0, 'f', 1);
    if (bytes >= 1024)
        return QStringLiteral("%1 kB").arg(double(bytes) / 1024, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(bytes);
}

QString boardModel()
{
    QFile file(QStringLiteral("/proc/device-tree/model"));
    if (file.open(QIODevice::ReadOnly)) {
        QByteArray raw = file.readAll();
        while (raw.endsWith('\0'))
            raw.chop(1);
        if (!raw.isEmpty())
            return QString::fromLocal8Bit(raw);
    }
    return QSysInfo::prettyProductName();
}

// Candidate login accounts, so the client can offer a list instead of a blank
// field. Only ever sent to an already paired peer, inside the encrypted channel.
QStringList loginUsers(qint64 minUid, bool includeRoot, const QStringList &allowed)
{
    QStringList users;
    ::setpwent();
    while (struct passwd *pw = ::getpwent()) {
        const QString shell = QString::fromLocal8Bit(pw->pw_shell ? pw->pw_shell : "");
        if (shell.endsWith(QLatin1String("nologin")) || shell.endsWith(QLatin1String("/false")))
            continue;
        const bool isRoot = pw->pw_uid == 0;
        if (isRoot ? !includeRoot : qint64(pw->pw_uid) < minUid)
            continue;
        const QString name = QString::fromLocal8Bit(pw->pw_name);
        if (!allowed.isEmpty() && !allowed.contains(name))
            continue;
        users << name;
    }
    ::endpwent();
    users.sort();
    users.removeDuplicates();
    return users;
}

// TERM ends up in the user's environment and in terminfo lookups; a client
// has no business sending anything but a plain terminal name.
bool isPlausibleTerm(const QString &term)
{
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}$"));
    return pattern.match(term).hasMatch();
}

// Frames a client may send inside the encrypted channel.
bool isInnerClientType(MsgType type)
{
    switch (type) {
    case MsgType::AuthRequest:
    case MsgType::Data:
    case MsgType::Resize:
    case MsgType::Ping:
    case MsgType::Pong:
    case MsgType::FileStart:
    case MsgType::FileChunk:
    case MsgType::FileEnd:
    case MsgType::FileAbort:
        return true;
    default:
        return false;
    }
}

} // namespace

Session::Session(QBluetoothSocket *socket, const AgentConfig &config, BluezControl *bluez,
                 const bterm::HostKey &hostKey, AuthThrottle *throttle, QObject *parent)
    : QObject(parent), m_socket(socket), m_config(config), m_bluez(bluez), m_hostKey(hostKey),
      m_throttle(throttle)
{
    m_socket->setParent(this);
    m_peerAddress = m_socket->peerAddress().toString();

    // Nothing this daemon forks (a PAM helper, say) may inherit the link.
    if (const int fd = m_socket->socketDescriptor(); fd >= 0)
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    connect(m_socket, &QBluetoothSocket::readyRead, this, &Session::onReadyRead);
    connect(m_socket, &QBluetoothSocket::disconnected, this, [this]() {
        if (m_closedEmitted)
            return; // Qt can emit disconnected more than once
        emit message(QStringLiteral("[%1] client disconnected").arg(m_peerAddress));
        m_state = State::Closing;
        emitClosedOnce();
    });
    connect(m_socket, QOverload<QBluetoothSocket::SocketError>::of(&QBluetoothSocket::error),
            this, [this](QBluetoothSocket::SocketError) {
                emit message(QStringLiteral("[%1] socket error: %2")
                                 .arg(m_peerAddress, m_socket->errorString()));
            });
    connect(m_socket, &QBluetoothSocket::bytesWritten, this, [this](qint64) { updateFlowControl(); });
}

void Session::begin()
{
    m_lastInbound.start();
    m_watchdog = new QTimer(this);
    m_watchdog->setInterval(kProbeIntervalMs);
    connect(m_watchdog, &QTimer::timeout, this, &Session::checkLiveness);
    m_watchdog->start();

    m_signInDeadline = new QTimer(this);
    m_signInDeadline->setSingleShot(true);
    m_signInDeadline->setInterval(kSignInDeadlineMs);
    connect(m_signInDeadline, &QTimer::timeout, this, [this]() {
        if (m_state == State::Running || m_state == State::Closing)
            return;
        emit message(QStringLiteral("[%1] no sign-in within %2 s, dropping the connection")
                         .arg(m_peerAddress).arg(kSignInDeadlineMs / 1000));
        rejectAndClose(QStringLiteral("Sign-in timed out"));
    });
    m_signInDeadline->start();

    sendHello();
}

void Session::checkLiveness()
{
    if (m_state == State::Closing)
        return;

    if (m_lastInbound.isValid() && m_lastInbound.elapsed() > kIdleLimitMs) {
        emit message(QStringLiteral("[%1] no answer for %2 s, dropping the session")
                         .arg(m_peerAddress).arg(m_lastInbound.elapsed() / 1000));
        if (m_pty)
            m_pty->requestStop();
        rejectAndClose(QStringLiteral("Link timed out"));
        return;
    }
    sendFrame(MsgType::Ping);
}

Session::~Session()
{
    if (m_upload) {
        m_upload->abort(QStringLiteral("Session closed"));
        delete m_upload;
        m_upload = nullptr;
    }
    if (m_pty) {
        m_pty->requestStop();
        delete m_pty;
        m_pty = nullptr;
    }
    if (m_pam) {
        m_pam->closeSession();
        delete m_pam;
        m_pam = nullptr;
    }
}

void Session::sendHello()
{
    const bool paired = m_bluez && m_bluez->isDevicePaired(m_peerAddress);

    // Only what the client needs before any key exists. Everything about the
    // box itself waits for the encrypted channel.
    QJsonObject hello;
    hello[QStringLiteral("proto")] = int(bterm::kProtocolVersion);
    hello[QStringLiteral("agent")] = QStringLiteral(BTERM_VERSION);
    hello[QStringLiteral("hostkey")] = QString::fromLatin1(m_hostKey.publicKey().toBase64());
    hello[QStringLiteral("paired")] = paired;
    hello[QStringLiteral("requires_pairing")] = !m_config.allowUnpaired;

    // Kept byte for byte: it is the prologue of the key exchange.
    m_helloBytes = QJsonDocument(hello).toJson(QJsonDocument::Compact);
    sendFrame(MsgType::Hello, m_helloBytes);
    emit message(QStringLiteral("[%1] connected (paired=%2)")
                     .arg(m_peerAddress, paired ? QStringLiteral("yes") : QStringLiteral("no")));
}

QJsonObject Session::sessionInfo(bool paired) const
{
    QJsonObject info;
    info[QStringLiteral("agent")] = QStringLiteral(BTERM_VERSION);
    info[QStringLiteral("host")] = QSysInfo::machineHostName();
    info[QStringLiteral("model")] = boardModel();
    info[QStringLiteral("os")] = QSysInfo::prettyProductName();
    info[QStringLiteral("arch")] = QSysInfo::currentCpuArchitecture();
    info[QStringLiteral("paired")] = paired;

    // Additive frame types: a client only ever sends them once it has seen
    // them advertised here, so an older agent is never confused by them.
    QJsonArray features;
    if (m_config.allowUpload)
        features << QString::fromLatin1(bterm::kFeatureFileUpload);
    info[QStringLiteral("features")] = features;

    if (paired && !m_config.hideUsers) {
        info[QStringLiteral("users")] = QJsonArray::fromStringList(
            loginUsers(m_config.minUid, m_config.allowRoot, m_config.allowedUsers));
    }
    return info;
}

void Session::onReadyRead()
{
    m_lastInbound.restart();
    m_reader.append(m_socket->readAll());

    bterm::Frame frame;
    while (m_state != State::Closing && m_reader.next(frame))
        handleWireFrame(frame);

    if (m_reader.failed() && m_state != State::Closing)
        protocolError(m_reader.errorString());
}

void Session::protocolError(const QString &detail)
{
    emit message(QStringLiteral("[%1] protocol error: %2").arg(m_peerAddress, detail));
    rejectAndClose(QStringLiteral("Protocol error"));
}

void Session::handleWireFrame(const bterm::Frame &frame)
{
    if (frame.type == MsgType::Secure) {
        if (!m_channel.established()) {
            protocolError(QStringLiteral("encrypted frame before the key exchange"));
            return;
        }
        QByteArray inner;
        QString    error;
        if (!m_channel.decrypt(frame.payload, &inner, &error) || inner.isEmpty()) {
            protocolError(error.isEmpty() ? QStringLiteral("empty encrypted frame") : error);
            return;
        }
        bterm::Frame clear;
        clear.type = MsgType(quint8(inner.at(0)));
        clear.payload = inner.mid(1);
        const bool isAuth = clear.type == MsgType::AuthRequest;
        if (!isInnerClientType(clear.type)) {
            protocolError(QStringLiteral("unexpected %1 frame").arg(bterm::msgTypeName(clear.type)));
            return;
        }
        handleFrame(clear);
        if (isAuth) { // best effort: the password is in these buffers
            bterm::secureWipe(clear.payload);
            bterm::secureWipe(inner);
        }
        return;
    }

    // In the clear: only the key exchange and keepalives, and only until the
    // channel is up. Anything else in the clear would be a downgrade.
    if (m_channel.established()) {
        protocolError(QStringLiteral("unencrypted %1 frame").arg(bterm::msgTypeName(frame.type)));
        return;
    }
    switch (frame.type) {
    case MsgType::KeyExchange1:
        handleKeyExchange(frame.payload);
        break;
    case MsgType::Ping:
        sendFrame(MsgType::Pong, frame.payload.left(64));
        break;
    case MsgType::Pong:
        break;
    default:
        protocolError(QStringLiteral("%1 before the key exchange").arg(bterm::msgTypeName(frame.type)));
        break;
    }
}

void Session::handleKeyExchange(const QByteArray &packet)
{
    if (m_state != State::KeyExchange) {
        protocolError(QStringLiteral("unexpected key exchange"));
        return;
    }

    QString    error;
    QByteArray clientPayload;
    if (!m_channel.startResponder(m_hostKey, bterm::handshakePrologue(m_helloBytes), &error)
        || !m_channel.readMessage1(packet, &clientPayload, &error)) {
        emit message(QStringLiteral("[%1] key exchange failed: %2").arg(m_peerAddress, error));
        rejectAndClose(QStringLiteral("Key exchange failed"));
        return;
    }

    const bool paired = m_bluez && m_bluez->isDevicePaired(m_peerAddress);
    QByteArray reply;
    if (!m_channel.writeMessage2(QJsonDocument(sessionInfo(paired)).toJson(QJsonDocument::Compact),
                                 &reply, &error)) {
        emit message(QStringLiteral("[%1] key exchange failed: %2").arg(m_peerAddress, error));
        rejectAndClose(QStringLiteral("Key exchange failed"));
        return;
    }
    // Sent in the clear by design: the channel is only usable once the
    // client has read this.
    send(bterm::encodeFrame(MsgType::KeyExchange2, reply));
    m_state = State::SignIn;
    emit message(QStringLiteral("[%1] key exchange done, channel encrypted").arg(m_peerAddress));
}

void Session::handleFrame(const bterm::Frame &frame)
{
    switch (frame.type) {
    case MsgType::Ping:
        sendFrame(MsgType::Pong, frame.payload.left(64));
        break;

    case MsgType::AuthRequest:
        handleAuthRequest(frame.json());
        break;

    case MsgType::Resize: {
        const QJsonObject object = frame.json();
        m_cols = qBound(1, object.value(QStringLiteral("cols")).toInt(m_cols), 1000);
        m_rows = qBound(1, object.value(QStringLiteral("rows")).toInt(m_rows), 1000);
        if (m_pty)
            m_pty->resize(m_cols, m_rows);
        break;
    }

    case MsgType::Data:
        if (m_state == State::Running && m_pty)
            m_pty->write(frame.payload);
        break;

    case MsgType::FileStart:
        handleFileStart(frame.json());
        break;

    case MsgType::FileChunk:
        handleFileChunk(frame.payload);
        break;

    case MsgType::FileEnd:
        handleFileEnd(frame.json());
        break;

    case MsgType::FileAbort:
        if (m_upload
            && bterm::jsonToInt64(frame.json().value(QStringLiteral("id")), -1) == m_uploadId) {
            const QString reason = frame.json().value(QStringLiteral("reason")).toString().left(200);
            emit message(QStringLiteral("[%1] upload cancelled by the client").arg(m_peerAddress));
            m_upload->abort(reason.isEmpty() ? QStringLiteral("Cancelled") : reason);
        }
        break;

    default:
        break;
    }
}

bool Session::checkPolicy(const QString &user, UserAccount *account, QString *clientMessage,
                          QString *logReason) const
{
    const QString generic = QStringLiteral("Authentication failed");
    const auto    refuse = [&](const QString &client, const QString &log) {
        *clientMessage = client;
        *logReason = log;
        return false;
    };

    if (user.isEmpty())
        return refuse(QStringLiteral("No user name given"), QStringLiteral("empty user name"));

    QString lookupError;
    if (!UserAccount::lookup(user, account, &lookupError))
        return refuse(generic, lookupError);
    // root always exists, so saying so gives nothing away.
    if (account->uid == 0 && !m_config.allowRoot)
        return refuse(QStringLiteral("Root login over Bluetooth is disabled"),
                      QStringLiteral("root login is disabled (--allow-root)"));
    if (account->uid != 0 && qint64(account->uid) < m_config.minUid)
        return refuse(generic, QStringLiteral("system account (uid %1 < %2)")
                                   .arg(account->uid).arg(m_config.minUid));
    if (!account->hasLoginShell())
        return refuse(generic, QStringLiteral("no login shell"));
    // --allow-user narrows the policy above, it never widens it.
    if (!m_config.allowedUsers.isEmpty()
        && !m_config.allowedUsers.contains(QString::fromLocal8Bit(account->name)))
        return refuse(generic, QStringLiteral("not in --allow-user"));
    return true;
}

void Session::handleAuthRequest(const QJsonObject &request)
{
    if (m_state != State::SignIn) {
        sendJson(MsgType::AuthResult,
                 {{QStringLiteral("ok"), false},
                  {QStringLiteral("message"), m_state == State::Running
                                                  ? QStringLiteral("Already authenticated")
                                                  : QStringLiteral("A sign-in is already in progress")}});
        return;
    }

    m_user = request.value(QStringLiteral("user")).toString().trimmed().left(256);
    m_cols = qBound(1, request.value(QStringLiteral("cols")).toInt(80), 1000);
    m_rows = qBound(1, request.value(QStringLiteral("rows")).toInt(24), 1000);
    const QString term = request.value(QStringLiteral("term")).toString();
    if (isPlausibleTerm(term))
        m_term = term;

    // Bluetooth-level pairing still gates sign-in: without it this box would
    // also answer anyone who merely connects, which --allow-unpaired is for.
    if (!m_config.allowUnpaired && m_bluez && !m_bluez->isDevicePaired(m_peerAddress)) {
        emit message(QStringLiteral("[%1] refused: not paired").arg(m_peerAddress));
        sendJson(MsgType::AuthResult,
                 {{QStringLiteral("ok"), false},
                  {QStringLiteral("needs_pairing"), true},
                  {QStringLiteral("message"),
                   QStringLiteral("Pair with this box before signing in")}});
        return;
    }

    if (const int wait = m_throttle ? m_throttle->secondsUntilAllowed(m_peerAddress) : 0; wait > 0) {
        emit message(QStringLiteral("[%1] sign-in refused: too many failures, %2 s to wait")
                         .arg(m_peerAddress).arg(wait));
        sendJson(MsgType::AuthResult,
                 {{QStringLiteral("ok"), false},
                  {QStringLiteral("retry_after"), wait},
                  {QStringLiteral("message"),
                   QStringLiteral("Too many failed sign-ins on this box. Try again in %1 s.").arg(wait)}});
        rejectAndClose(QStringLiteral("Too many failed sign-ins"));
        return;
    }

    UserAccount account;
    QString     clientMessage, logReason;
    if (!checkPolicy(m_user, &account, &clientMessage, &logReason)) {
        // Held back like a PAM failure; no second request is accepted meanwhile.
        m_state = State::Authenticating;
        QTimer::singleShot(kPolicyFailDelayMs, this, [this, clientMessage, logReason]() {
            failSignIn(clientMessage, logReason);
        });
        return;
    }
    m_account = account;

    // Allocated up front so PAM can be handed the real tty name.
    m_pty = new PtySession(this);
    QString error;
    if (!m_pty->allocate(&error)) {
        emit message(QStringLiteral("[%1] pty allocation failed: %2").arg(m_peerAddress, error));
        sendJson(MsgType::AuthResult,
                 {{QStringLiteral("ok"), false},
                  {QStringLiteral("message"), QStringLiteral("Cannot allocate a terminal on the box")}});
        delete m_pty;
        m_pty = nullptr;
        return;
    }

    m_state = State::Authenticating;
    m_pam = new PamAuthenticator(m_config.pamService, this);
    connect(m_pam, &PamAuthenticator::finished, this, &Session::onAuthFinished);

    // Handed over, not wiped here: the PAM thread still reads this buffer and
    // wipes it, in place, the moment the auth stack is done with it.
    const QByteArray password = request.value(QStringLiteral("password")).toString().toUtf8();
    m_pam->authenticate(QString::fromLocal8Bit(m_account.name), password, m_peerAddress,
                        m_pty->slaveName());
}

void Session::failSignIn(const QString &clientMessage, const QString &logReason)
{
    if (m_state == State::Closing)
        return;

    ++m_failedAttempts;
    if (m_throttle)
        m_throttle->recordFailure(m_peerAddress);
    m_state = State::SignIn;
    emit message(QStringLiteral("[%1] sign-in failed for '%2': %3")
                     .arg(m_peerAddress, m_user, logReason));

    delete m_pty;
    m_pty = nullptr;
    if (m_pam) {
        m_pam->deleteLater();
        m_pam = nullptr;
    }

    sendJson(MsgType::AuthResult,
             {{QStringLiteral("ok"), false},
              {QStringLiteral("message"), clientMessage},
              {QStringLiteral("attempts_left"), qMax(0, m_config.authAttempts - m_failedAttempts)}});

    if (m_failedAttempts >= m_config.authAttempts)
        rejectAndClose(QStringLiteral("Too many failed attempts"));
}

void Session::onAuthFinished(bool ok, const QString &pamMessage)
{
    if (m_state == State::Closing)
        return;

    if (!ok) {
        const QString text = pamMessage.isEmpty() ? QStringLiteral("Authentication failed") : pamMessage;
        failSignIn(text, text);
        return;
    }

    QString error;
    if (!m_pty->start(m_account, m_cols, m_rows, m_term, m_pam->sessionEnvironment(), &error)) {
        emit message(QStringLiteral("[%1] cannot start shell: %2").arg(m_peerAddress, error));
        sendJson(MsgType::AuthResult,
                 {{QStringLiteral("ok"), false},
                  {QStringLiteral("message"), QStringLiteral("Cannot start a shell: %1").arg(error)}});
        delete m_pty;
        m_pty = nullptr;
        m_pam->closeSession();
        m_pam->deleteLater();
        m_pam = nullptr;
        m_state = State::SignIn;
        return;
    }

    connect(m_pty, &PtySession::output, this, [this](const QByteArray &bytes) {
        for (int offset = 0; offset < bytes.size(); offset += kChunk)
            sendFrame(MsgType::Data, bytes.mid(offset, kChunk));
        updateFlowControl();
    });
    connect(m_pty, &PtySession::finished, this, [this](int code, const QString &reason) {
        finish(code, reason);
    });

    if (m_throttle)
        m_throttle->recordSuccess(m_peerAddress);
    if (m_signInDeadline)
        m_signInDeadline->stop();
    if (m_bluez)
        m_bluez->setDeviceTrusted(m_peerAddress);

    m_state = State::Running;
    emit message(QStringLiteral("[%1] session opened for '%2' on %3 (%4x%5)")
                     .arg(m_peerAddress, m_user, m_pty->slaveName())
                     .arg(m_cols).arg(m_rows));

    sendJson(MsgType::AuthResult,
             {{QStringLiteral("ok"), true},
              {QStringLiteral("user"), QString::fromLocal8Bit(m_account.name)},
              {QStringLiteral("shell"), m_pty->shell()},
              {QStringLiteral("tty"), m_pty->slaveName()},
              {QStringLiteral("host"), QSysInfo::machineHostName()}});
}

void Session::handleFileStart(const QJsonObject &request)
{
    // Echoed on every answer: the client matches them against the transfer it
    // is actually running, so an answer about a cancelled one is discarded.
    const qint64 id = bterm::jsonToInt64(request.value(QStringLiteral("id")), -1);
    const auto   refuse = [this, id](const QString &why) {
        sendJson(MsgType::FileAccept, {{QStringLiteral("id"), double(id)},
                                       {QStringLiteral("ok"), false},
                                       {QStringLiteral("message"), why}});
    };

    if (m_state != State::Running) {
        refuse(QStringLiteral("Sign in before sending a file"));
        return;
    }
    if (!m_config.allowUpload) {
        refuse(QStringLiteral("File transfer is disabled on this box"));
        return;
    }
    if (m_upload) {
        refuse(QStringLiteral("Another transfer is already running"));
        return;
    }

    const QString name = request.value(QStringLiteral("name")).toString();
    const qint64  size = bterm::jsonToInt64(request.value(QStringLiteral("size")), -1);
    const QString dest = request.value(QStringLiteral("dest")).toString();
    const int     mode = request.value(QStringLiteral("mode")).toInt(0644);
    const bool    overwrite = request.value(QStringLiteral("overwrite")).toBool();

    if (size < 0) {
        refuse(QStringLiteral("Invalid file size"));
        return;
    }

    m_uploadId = id;
    m_uploadName = name;
    m_uploadSize = size;
    m_uploadHash.reset();
    m_uploadAcked = 0;
    m_uploadEnded = false;
    m_uploadAckClock.start();

    auto *receiver = new FileReceiver(this);
    connect(receiver, &FileReceiver::accepted, this, [this](const QString &path) {
        emit message(QStringLiteral("[%1] receiving %2 (%3) into %4")
                         .arg(m_peerAddress, m_uploadName, humanSize(m_uploadSize), path));
        sendJson(MsgType::FileAccept, {{QStringLiteral("id"), double(m_uploadId)},
                                       {QStringLiteral("ok"), true},
                                       {QStringLiteral("path"), path}});
    });
    connect(receiver, &FileReceiver::progress, this, [this](qint64) { sendFileAck(false); });
    connect(receiver, &FileReceiver::finished, this,
            [this](bool ok, const QString &path, qint64 bytes, const QString &text) {
                emit message(QStringLiteral("[%1] upload %2: %3")
                                 .arg(m_peerAddress,
                                      ok ? QStringLiteral("done") : QStringLiteral("failed"),
                                      ok ? QStringLiteral("%1 (%2)").arg(path, humanSize(bytes))
                                         : text));
                sendJson(MsgType::FileResult,
                         {{QStringLiteral("id"), double(m_uploadId)},
                          {QStringLiteral("ok"), ok},
                          {QStringLiteral("path"), path},
                          {QStringLiteral("bytes"), double(bytes)},
                          {QStringLiteral("message"), text}});
                clearUpload();
            });

    QString error;
    if (!receiver->start(m_account, m_uploadName, dest, m_uploadSize, mode, overwrite, &error)) {
        emit message(QStringLiteral("[%1] upload refused: %2").arg(m_peerAddress, error));
        receiver->deleteLater();
        refuse(error);
        return;
    }
    m_upload = receiver;
}

void Session::handleFileChunk(const QByteArray &bytes)
{
    if (!m_upload || m_uploadEnded)
        return; // a chunk that raced with an abort
    m_uploadHash.addData(bytes);
    m_upload->write(bytes);
    sendFileAck(false);
}

void Session::handleFileEnd(const QJsonObject &request)
{
    if (!m_upload || bterm::jsonToInt64(request.value(QStringLiteral("id")), -1) != m_uploadId)
        return;
    m_uploadEnded = true;

    // Checked before the writer is allowed to finish: once it sees the end of
    // the stream it renames the temporary over the destination. The channel
    // already guarantees integrity in transit; this also catches a file that
    // changed on the client's disk while it was being read.
    const QString claimed = request.value(QStringLiteral("sha256")).toString();
    const QString actual = QString::fromLatin1(m_uploadHash.result().toHex());
    if (actual.compare(claimed, Qt::CaseInsensitive) != 0) {
        emit message(QStringLiteral("[%1] upload rejected: checksum mismatch").arg(m_peerAddress));
        m_upload->abort(QStringLiteral("The file arrived corrupted (checksum mismatch)"));
        return;
    }
    m_upload->finishInput();
}

void Session::sendFileAck(bool force)
{
    if (!m_upload)
        return;
    const qint64 consumed = m_upload->consumedBytes();
    if (consumed == m_uploadAcked)
        return;
    if (!force && consumed - m_uploadAcked < kAckEveryBytes
        && m_uploadAckClock.elapsed() < kAckEveryMs) {
        return;
    }
    m_uploadAcked = consumed;
    m_uploadAckClock.restart();
    sendJson(MsgType::FileAck, {{QStringLiteral("id"), double(m_uploadId)},
                                {QStringLiteral("received"), double(consumed)}});
}

void Session::failUpload(const QString &message)
{
    if (m_upload)
        m_upload->abort(message);
}

void Session::clearUpload()
{
    if (!m_upload)
        return;
    m_upload->disconnect(this);
    m_upload->deleteLater();
    m_upload = nullptr;
    m_uploadName.clear();
    m_uploadSize = 0;
    m_uploadAcked = 0;
    m_uploadEnded = false;
}

void Session::updateFlowControl()
{
    if (!m_pty || !m_socket)
        return;
    const qint64 queued = m_socket->bytesToWrite();
    if (!m_outputPaused && queued > kPauseAbove) {
        m_outputPaused = true;
        m_pty->setOutputPaused(true);
    } else if (m_outputPaused && queued < kResumeBelow) {
        m_outputPaused = false;
        m_pty->setOutputPaused(false);
    }
}

void Session::finish(int exitCode, const QString &reason)
{
    if (m_state == State::Closing)
        return;
    m_state = State::Closing;

    failUpload(QStringLiteral("Session closed"));
    emit message(QStringLiteral("[%1] %2").arg(m_peerAddress, reason));
    sendJson(MsgType::Exit,
             {{QStringLiteral("code"), exitCode}, {QStringLiteral("reason"), reason}});

    if (m_pam)
        m_pam->closeSession();
    if (m_socket) {
        m_socket->disconnectFromService();
        m_socket->close();
    }
    emitClosedOnce();
}

void Session::rejectAndClose(const QString &reason)
{
    if (m_state == State::Closing)
        return;
    m_state = State::Closing;
    sendJson(MsgType::Exit, {{QStringLiteral("code"), -1}, {QStringLiteral("reason"), reason}});
    if (m_socket) {
        m_socket->disconnectFromService();
        m_socket->close();
    }
    emitClosedOnce();
}

void Session::emitClosedOnce()
{
    if (m_watchdog)
        m_watchdog->stop();
    if (m_signInDeadline)
        m_signInDeadline->stop();
    if (m_closedEmitted)
        return;
    m_closedEmitted = true;
    emit closed();
}

void Session::send(const QByteArray &bytes)
{
    if (m_socket && m_socket->state() == QBluetoothSocket::ConnectedState)
        m_socket->write(bytes);
}

void Session::sendFrame(MsgType type, const QByteArray &payload)
{
    if (m_channel.established()) {
        QByteArray inner;
        inner.reserve(1 + payload.size());
        inner.append(char(quint8(type)));
        inner.append(payload);
        QByteArray sealed;
        QString    error;
        if (!m_channel.encrypt(inner, &sealed, &error)) {
            emit message(QStringLiteral("[%1] cannot encrypt: %2").arg(m_peerAddress, error));
            return;
        }
        send(bterm::encodeFrame(MsgType::Secure, sealed));
        return;
    }
    // Before the key exchange only what is meant to be public goes out.
    if (!bterm::isClearTextType(type)) {
        emit message(QStringLiteral("[%1] not sending %2 before the key exchange")
                         .arg(m_peerAddress, bterm::msgTypeName(type)));
        return;
    }
    send(bterm::encodeFrame(type, payload));
}

void Session::sendJson(MsgType type, const QJsonObject &object)
{
    sendFrame(type, QJsonDocument(object).toJson(QJsonDocument::Compact));
}
