#pragma once

// Wire protocol shared by BTermUI and BTermAgent.
//
// Everything travels over one RFCOMM stream. RFCOMM is a byte stream, so the
// stream is framed:
//
//     [u8 type][u32 big-endian length][length bytes of payload]
//
// Control frames carry compact JSON, terminal traffic is raw bytes.
//
// Only Hello, the two KeyExchange frames, Ping/Pong and an early Exit ever
// travel in the clear. Everything else - sign-in included - is wrapped in a
// Secure frame once the key exchange is done (see SecureChannel.hpp).

#include <QBluetoothUuid>
#include <QByteArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

namespace bterm {

// Bumped when the framing or the meaning of a frame changes incompatibly.
constexpr quint16 kProtocolVersion = 2;

// Custom SPP-class service. The UI uses it both to recognise compatible boxes
// during the SDP scan and to open the RFCOMM channel.
QBluetoothUuid serviceUuid();

// Anything bigger is a desynchronised stream, not a real frame.
constexpr int kMaxPayload = 1 << 20;

enum class MsgType : quint8 {
    Hello       = 0x01, // agent -> ui   JSON, clear: protocol, host key, pairing state
    AuthRequest = 0x02, // ui -> agent   JSON: user, password, term geometry
    AuthResult  = 0x03, // agent -> ui   JSON: ok + message (+ shell info)
    Data        = 0x10, // both ways     raw terminal bytes
    Resize      = 0x11, // ui -> agent   JSON: cols, rows
    Exit        = 0x20, // agent -> ui   JSON: exit code / reason
    Ping        = 0x30, // both ways     keepalive
    Pong        = 0x31,

    // File upload, PC -> box. Only ever used when the agent advertised
    // "file-upload" in its Hello: an agent that does not know these types
    // treats them as a desynchronised stream and drops the link.
    FileStart   = 0x40, // ui -> agent   JSON: name, size, dest, mode, overwrite
    FileAccept  = 0x41, // agent -> ui   JSON: ok, path, message
    FileChunk   = 0x42, // ui -> agent   raw file bytes, in order
    FileAck     = 0x43, // agent -> ui   JSON: received (bytes, cumulative)
    FileEnd     = 0x44, // ui -> agent   JSON: sha256 of the whole file
    FileResult  = 0x45, // agent -> ui   JSON: ok, path, bytes, message
    FileAbort   = 0x46, // both ways     JSON: reason

    // Key exchange, in the clear by nature (Noise NK, see SecureChannel).
    KeyExchange1 = 0x04, // ui -> agent  ephemeral key + empty sealed payload
    KeyExchange2 = 0x05, // agent -> ui  ephemeral key + sealed JSON: host, users...

    // Every frame after the key exchange: [inner type][inner payload], sealed.
    Secure      = 0x50,
};

// True for the frames that may legitimately travel before the channel is up.
bool isClearTextType(MsgType type);

// Largest FileChunk payload. Small enough that terminal traffic still gets a
// turn on the link while a transfer is running.
constexpr int kFileChunkSize = 4096;

// The Noise prologue: binds the clear-text Hello, byte for byte, into the key
// exchange so that a Hello altered in transit fails the handshake.
QByteArray handshakePrologue(const QByteArray &helloPayload);

// Name of the upload feature in the session info "features" array.
extern const char *const kFeatureFileUpload;

QString msgTypeName(MsgType type);

// JSON numbers are doubles. A peer can send NaN-free but absurd values, and
// casting those to an integer is undefined, so every id and size goes through
// this: anything that is not a whole number within +/-2^53 gives fallback.
qint64 jsonToInt64(const QJsonValue &value, qint64 fallback);

struct Frame {
    MsgType    type = MsgType::Data;
    QByteArray payload;

    QJsonObject json() const; // empty object when the payload is not an object
};

QByteArray encodeFrame(MsgType type, const QByteArray &payload = {});
QByteArray encodeJson(MsgType type, const QJsonObject &object);

// Incremental de-framer. Feed it whatever the socket hands over, pop whole
// frames until it says there are none left.
class FrameReader
{
public:
    void append(const QByteArray &bytes);
    bool next(Frame &frame); // false when no complete frame is buffered

    bool    failed() const { return m_failed; }
    QString errorString() const { return m_error; }
    void    reset();

private:
    QByteArray m_buffer;
    bool       m_failed = false;
    QString    m_error;
};

} // namespace bterm
