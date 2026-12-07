#pragma once

// End-to-end protection of a BTerm session, independent of whatever the
// Bluetooth link does or does not provide.
//
// Bluetooth pairing between a PC and a headless box can only ever be "just
// works": nothing to compare, so nothing stops a device in the middle from
// pairing with both ends, or a stranger's device from simply claiming to be a
// box. The password must not depend on that.
//
// So the agent owns a long-lived X25519 host key, and the client remembers it
// per box the first time it signs in (trust on first use, exactly like SSH).
// Each session then runs the Noise_NK_25519_ChaChaPoly_SHA256 handshake
// against that remembered key:
//
//     <- s            (the host key, known in advance or pinned now)
//     -> e, es        KeyExchange1
//     <- e, ee        KeyExchange2
//
// Only the holder of the host key's private half can complete it, the
// session keys are forward secret, and every later frame is sealed with
// ChaCha20-Poly1305 under a counter nonce, so frames cannot be read, altered,
// replayed, dropped or reordered without the session failing.
//
// The Hello frame travels before any key exists. Its exact bytes are mixed
// into the handshake as the prologue, so tampering with it fails the
// handshake as well.

#include <QByteArray>
#include <QString>

namespace bterm {

constexpr int kKeySize = 32;  // X25519 keys and ChaCha20 keys
constexpr int kTagSize = 16;  // Poly1305 tag

// Overwrites a buffer in place, through every QByteArray that shares it. A
// plain fill() would detach and wipe a fresh copy, leaving the original.
// Best effort: copies made elsewhere (a JSON parser, a socket buffer) are out
// of reach.
//
// Because it reaches every sharer, a secret handed to code that may wipe its
// copy must be given as deepCopy(), never as a plain (shared) assignment.
void secureWipe(QByteArray &bytes);
QByteArray deepCopy(const QByteArray &bytes);

// "SHA256:<unpadded base64>", the format OpenSSH prints.
QString keyFingerprint(const QByteArray &publicKey);

// Copies share one buffer: clear() on any of them wipes them all.
class HostKey
{
public:
    bool       isValid() const { return m_public.size() == kKeySize; }
    QByteArray publicKey() const { return m_public; }
    QByteArray privateKey() const { return deepCopy(m_private); } // the caller may wipe it
    QString    fingerprint() const { return keyFingerprint(m_public); }

    static bool generate(HostKey *key, QString *error);
    static bool fromPrivate(const QByteArray &privateKey, HostKey *key, QString *error);

    // Raw 32-byte private key, root-only. Creating writes a temporary and
    // renames it, so a crash never leaves a truncated key behind.
    static bool load(const QString &path, HostKey *key, QString *error);
    static bool loadOrCreate(const QString &path, HostKey *key, bool *created, QString *error);

    void clear();

private:
    QByteArray m_private;
    QByteArray m_public;
};

class SecureChannel
{
public:
    SecureChannel() = default;
    ~SecureChannel();
    SecureChannel(const SecureChannel &) = delete;
    SecureChannel &operator=(const SecureChannel &) = delete;

    // The client: knows (or has just been told) the box's host key.
    bool startInitiator(const QByteArray &remoteStatic, const QByteArray &prologue, QString *error);
    // The agent.
    bool startResponder(const HostKey &hostKey, const QByteArray &prologue, QString *error);

    // Handshake. Each returns false - and the channel must be dropped - on
    // anything malformed or forged.
    bool writeMessage1(const QByteArray &payload, QByteArray *message, QString *error);
    bool readMessage1(const QByteArray &message, QByteArray *payload, QString *error);
    bool writeMessage2(const QByteArray &payload, QByteArray *message, QString *error);
    bool readMessage2(const QByteArray &message, QByteArray *payload, QString *error);

    bool established() const { return m_established; }

    // Transport, once established(). decrypt() fails on any forged, replayed
    // or reordered message; there is no recovering from that.
    bool encrypt(const QByteArray &plaintext, QByteArray *ciphertext, QString *error);
    bool decrypt(const QByteArray &ciphertext, QByteArray *plaintext, QString *error);

    QByteArray handshakeHash() const { return m_h; }

    // Tests only: a fixed ephemeral key instead of a random one, so a
    // handshake can be checked against an independent implementation.
    void setEphemeralForTesting(const QByteArray &privateKey) { m_fixedEphemeral = privateKey; }

    void clear();

private:
    enum class Step { Idle, InitiatorWrite1, InitiatorRead2, ResponderRead1, ResponderWrite2, Done };

    struct CipherState {
        QByteArray key;
        quint64    nonce = 0;
        bool       hasKey() const { return key.size() == kKeySize; }
    };

    void initialize(const QByteArray &prologue);
    void mixHash(const QByteArray &data);
    bool mixKey(const QByteArray &inputKeyMaterial, QString *error);
    bool encryptAndHash(const QByteArray &plaintext, QByteArray *out, QString *error);
    bool decryptAndHash(const QByteArray &ciphertext, QByteArray *out, QString *error);
    bool makeEphemeral(QString *error);
    void split(bool initiator);

    Step        m_step = Step::Idle;
    QByteArray  m_ck;
    QByteArray  m_h;
    CipherState m_handshakeCipher;

    QByteArray m_localStaticPrivate;
    QByteArray m_remoteStatic;
    QByteArray m_ephemeralPrivate;
    QByteArray m_ephemeralPublic;
    QByteArray m_remoteEphemeral;
    QByteArray m_fixedEphemeral;

    CipherState m_send;
    CipherState m_receive;
    bool        m_established = false;
};

} // namespace bterm
