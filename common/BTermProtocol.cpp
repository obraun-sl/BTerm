#include "common/BTermProtocol.hpp"

#include <QJsonDocument>

#include <cmath>

namespace bterm {

QBluetoothUuid serviceUuid()
{
    static const QBluetoothUuid uuid(QStringLiteral("7b3a2c40-9f1e-4d5a-8c3b-6e2f1a0d9b47"));
    return uuid;
}

const char *const kFeatureFileUpload = "file-upload";

QByteArray handshakePrologue(const QByteArray &helloPayload)
{
    return QByteArray("BTerm/2", 7) + QByteArray(1, '\0') + helloPayload;
}

QString msgTypeName(MsgType type)
{
    switch (type) {
    case MsgType::Hello:       return QStringLiteral("Hello");
    case MsgType::AuthRequest: return QStringLiteral("AuthRequest");
    case MsgType::AuthResult:  return QStringLiteral("AuthResult");
    case MsgType::Data:        return QStringLiteral("Data");
    case MsgType::Resize:      return QStringLiteral("Resize");
    case MsgType::Exit:        return QStringLiteral("Exit");
    case MsgType::Ping:        return QStringLiteral("Ping");
    case MsgType::Pong:        return QStringLiteral("Pong");
    case MsgType::FileStart:   return QStringLiteral("FileStart");
    case MsgType::FileAccept:  return QStringLiteral("FileAccept");
    case MsgType::FileChunk:   return QStringLiteral("FileChunk");
    case MsgType::FileAck:     return QStringLiteral("FileAck");
    case MsgType::FileEnd:     return QStringLiteral("FileEnd");
    case MsgType::FileResult:  return QStringLiteral("FileResult");
    case MsgType::FileAbort:   return QStringLiteral("FileAbort");
    case MsgType::KeyExchange1: return QStringLiteral("KeyExchange1");
    case MsgType::KeyExchange2: return QStringLiteral("KeyExchange2");
    case MsgType::Secure:      return QStringLiteral("Secure");
    }
    return QStringLiteral("0x%1").arg(quint8(type), 2, 16, QLatin1Char('0'));
}

QJsonObject Frame::json() const
{
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    return doc.isObject() ? doc.object() : QJsonObject();
}

static bool isKnownType(quint8 raw)
{
    switch (MsgType(raw)) {
    case MsgType::Hello:
    case MsgType::AuthRequest:
    case MsgType::AuthResult:
    case MsgType::Data:
    case MsgType::Resize:
    case MsgType::Exit:
    case MsgType::Ping:
    case MsgType::Pong:
    case MsgType::FileStart:
    case MsgType::FileAccept:
    case MsgType::FileChunk:
    case MsgType::FileAck:
    case MsgType::FileEnd:
    case MsgType::FileResult:
    case MsgType::FileAbort:
    case MsgType::KeyExchange1:
    case MsgType::KeyExchange2:
    case MsgType::Secure:
        return true;
    }
    return false;
}

bool isClearTextType(MsgType type)
{
    switch (type) {
    case MsgType::Hello:
    case MsgType::KeyExchange1:
    case MsgType::KeyExchange2:
    case MsgType::Ping:
    case MsgType::Pong:
    case MsgType::Exit:
        return true;
    default:
        return false;
    }
}

qint64 jsonToInt64(const QJsonValue &value, qint64 fallback)
{
    if (!value.isDouble())
        return fallback;
    const double number = value.toDouble();
    constexpr double kLimit = 9007199254740992.0; // 2^53
    if (!std::isfinite(number) || std::fabs(number) > kLimit || std::trunc(number) != number)
        return fallback;
    return qint64(number);
}

QByteArray encodeFrame(MsgType type, const QByteArray &payload)
{
    const quint32 len = quint32(payload.size());
    QByteArray out;
    out.reserve(5 + payload.size());
    out.append(char(quint8(type)));
    out.append(char((len >> 24) & 0xFF));
    out.append(char((len >> 16) & 0xFF));
    out.append(char((len >> 8) & 0xFF));
    out.append(char(len & 0xFF));
    out.append(payload);
    return out;
}

QByteArray encodeJson(MsgType type, const QJsonObject &object)
{
    return encodeFrame(type, QJsonDocument(object).toJson(QJsonDocument::Compact));
}

void FrameReader::append(const QByteArray &bytes)
{
    if (m_failed)
        return;
    m_buffer.append(bytes);
}

bool FrameReader::next(Frame &frame)
{
    if (m_failed || m_buffer.size() < 5)
        return false;

    const auto *p = reinterpret_cast<const quint8 *>(m_buffer.constData());
    const quint8  rawType = p[0];
    const quint32 len = (quint32(p[1]) << 24) | (quint32(p[2]) << 16)
                      | (quint32(p[3]) << 8) | quint32(p[4]);

    // Catch a desynchronised stream early instead of buffering garbage forever.
    if (len > quint32(kMaxPayload) || !isKnownType(rawType)) {
        m_failed = true;
        m_error = QStringLiteral("protocol desync (type 0x%1, length %2)")
                      .arg(rawType, 2, 16, QLatin1Char('0')).arg(len);
        return false;
    }
    if (quint32(m_buffer.size()) < 5 + len)
        return false;

    frame.type = MsgType(rawType);
    frame.payload = m_buffer.mid(5, int(len));
    m_buffer.remove(0, int(5 + len));
    return true;
}

void FrameReader::reset()
{
    m_buffer.clear();
    m_failed = false;
    m_error.clear();
}

} // namespace bterm
