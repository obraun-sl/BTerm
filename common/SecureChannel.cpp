#include "common/SecureChannel.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QMessageAuthenticationCode>

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace bterm {

namespace {

// Exactly HASHLEN bytes long, so it is used as the initial hash as it is.
constexpr char kProtocolName[] = "Noise_NK_25519_ChaChaPoly_SHA256";
static_assert(sizeof(kProtocolName) - 1 == 32, "protocol name must be HASHLEN bytes");

constexpr int kNonceSize = 12;

struct PkeyDeleter {
    void operator()(EVP_PKEY *key) const { EVP_PKEY_free(key); }
};
struct PkeyCtxDeleter {
    void operator()(EVP_PKEY_CTX *ctx) const { EVP_PKEY_CTX_free(ctx); }
};
struct CipherCtxDeleter {
    void operator()(EVP_CIPHER_CTX *ctx) const { EVP_CIPHER_CTX_free(ctx); }
};
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyDeleter>;
using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, PkeyCtxDeleter>;
using CipherCtxPtr = std::unique_ptr<EVP_CIPHER_CTX, CipherCtxDeleter>;

unsigned char *bytesOf(QByteArray &bytes)
{
    return reinterpret_cast<unsigned char *>(bytes.data());
}

const unsigned char *bytesOf(const QByteArray &bytes)
{
    return reinterpret_cast<const unsigned char *>(bytes.constData());
}

bool fail(QString *error, const QString &text)
{
    if (error)
        *error = text;
    return false;
}

QByteArray sha256(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
}

QByteArray hmacSha256(const QByteArray &key, const QByteArray &data)
{
    return QMessageAuthenticationCode::hash(data, key, QCryptographicHash::Sha256);
}

// The Noise HKDF, two outputs.
void hkdf2(const QByteArray &chainingKey, const QByteArray &inputKeyMaterial, QByteArray *first,
           QByteArray *second)
{
    QByteArray tempKey = hmacSha256(chainingKey, inputKeyMaterial);
    *first = hmacSha256(tempKey, QByteArray(1, '\x01'));
    *second = hmacSha256(tempKey, *first + QByteArray(1, '\x02'));
    secureWipe(tempKey);
}

bool exportKeys(EVP_PKEY *key, QByteArray *privateKey, QByteArray *publicKey)
{
    if (privateKey) {
        QByteArray raw(kKeySize, '\0');
        size_t     length = size_t(kKeySize);
        if (EVP_PKEY_get_raw_private_key(key, bytesOf(raw), &length) <= 0 || length != size_t(kKeySize))
            return false;
        *privateKey = raw;
    }
    QByteArray raw(kKeySize, '\0');
    size_t     length = size_t(kKeySize);
    if (EVP_PKEY_get_raw_public_key(key, bytesOf(raw), &length) <= 0 || length != size_t(kKeySize))
        return false;
    *publicKey = raw;
    return true;
}

bool x25519Generate(QByteArray *privateKey, QByteArray *publicKey)
{
    PkeyCtxPtr ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr));
    EVP_PKEY  *raw = nullptr;
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) <= 0 || EVP_PKEY_keygen(ctx.get(), &raw) <= 0)
        return false;
    PkeyPtr key(raw);
    return exportKeys(key.get(), privateKey, publicKey);
}

bool x25519PublicFromPrivate(const QByteArray &privateKey, QByteArray *publicKey)
{
    if (privateKey.size() != kKeySize)
        return false;
    PkeyPtr key(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, bytesOf(privateKey),
                                             size_t(kKeySize)));
    return key && exportKeys(key.get(), nullptr, publicKey);
}

bool x25519(const QByteArray &privateKey, const QByteArray &publicKey, QByteArray *shared)
{
    if (privateKey.size() != kKeySize || publicKey.size() != kKeySize)
        return false;
    PkeyPtr local(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, bytesOf(privateKey),
                                               size_t(kKeySize)));
    PkeyPtr peer(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, bytesOf(publicKey),
                                             size_t(kKeySize)));
    if (!local || !peer)
        return false;
    PkeyCtxPtr ctx(EVP_PKEY_CTX_new(local.get(), nullptr));
    QByteArray out(kKeySize, '\0');
    size_t     length = size_t(kKeySize);
    if (!ctx || EVP_PKEY_derive_init(ctx.get()) <= 0
        || EVP_PKEY_derive_set_peer(ctx.get(), peer.get()) <= 0
        || EVP_PKEY_derive(ctx.get(), bytesOf(out), &length) <= 0 || length != size_t(kKeySize)) {
        secureWipe(out);
        return false;
    }
    // A low-order public key gives an all-zero secret. OpenSSL normally
    // refuses those already; this does not rely on it.
    static const QByteArray zero(kKeySize, '\0');
    if (CRYPTO_memcmp(out.constData(), zero.constData(), size_t(kKeySize)) == 0)
        return false;
    *shared = out;
    return true;
}

// ChaChaPoly nonce: 32 bits of zeros, then the counter, little-endian.
QByteArray nonceFor(quint64 counter)
{
    QByteArray nonce(kNonceSize, '\0');
    for (int i = 0; i < 8; ++i)
        nonce[4 + i] = char((counter >> (8 * i)) & 0xFF);
    return nonce;
}

bool aeadEncrypt(const QByteArray &key, quint64 counter, const QByteArray &ad,
                 const QByteArray &plaintext, QByteArray *out)
{
    CipherCtxPtr ctx(EVP_CIPHER_CTX_new());
    if (!ctx || key.size() != kKeySize)
        return false;
    const QByteArray nonce = nonceFor(counter);
    if (EVP_EncryptInit_ex(ctx.get(), EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) <= 0
        || EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_IVLEN, kNonceSize, nullptr) <= 0
        || EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, bytesOf(key), bytesOf(nonce)) <= 0) {
        return false;
    }
    int length = 0;
    if (!ad.isEmpty() && EVP_EncryptUpdate(ctx.get(), nullptr, &length, bytesOf(ad), ad.size()) <= 0)
        return false;

    QByteArray result(plaintext.size() + kTagSize, '\0');
    int        written = 0;
    if (!plaintext.isEmpty()) {
        if (EVP_EncryptUpdate(ctx.get(), bytesOf(result), &length, bytesOf(plaintext),
                              plaintext.size()) <= 0) {
            return false;
        }
        written = length;
    }
    if (EVP_EncryptFinal_ex(ctx.get(), bytesOf(result) + written, &length) <= 0)
        return false;
    written += length;
    if (written != plaintext.size()
        || EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_GET_TAG, kTagSize, bytesOf(result) + written) <= 0) {
        return false;
    }
    *out = result;
    return true;
}

bool aeadDecrypt(const QByteArray &key, quint64 counter, const QByteArray &ad,
                 const QByteArray &ciphertext, QByteArray *out)
{
    if (ciphertext.size() < kTagSize || key.size() != kKeySize)
        return false;
    CipherCtxPtr ctx(EVP_CIPHER_CTX_new());
    if (!ctx)
        return false;
    const QByteArray nonce = nonceFor(counter);
    if (EVP_DecryptInit_ex(ctx.get(), EVP_chacha20_poly1305(), nullptr, nullptr, nullptr) <= 0
        || EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_IVLEN, kNonceSize, nullptr) <= 0
        || EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, bytesOf(key), bytesOf(nonce)) <= 0) {
        return false;
    }
    int length = 0;
    if (!ad.isEmpty() && EVP_DecryptUpdate(ctx.get(), nullptr, &length, bytesOf(ad), ad.size()) <= 0)
        return false;

    const int  bodySize = ciphertext.size() - kTagSize;
    QByteArray result(bodySize, '\0');
    int        written = 0;
    if (bodySize > 0) {
        if (EVP_DecryptUpdate(ctx.get(), bytesOf(result), &length, bytesOf(ciphertext), bodySize) <= 0) {
            secureWipe(result);
            return false;
        }
        written = length;
    }
    QByteArray tag = ciphertext.right(kTagSize);
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_TAG, kTagSize, tag.data()) <= 0
        || EVP_DecryptFinal_ex(ctx.get(), bytesOf(result) + written, &length) <= 0) {
        secureWipe(result);
        return false;
    }
    *out = result;
    return true;
}

} // namespace

// ------------------------------------------------------------- helpers ----

void secureWipe(QByteArray &bytes)
{
    if (bytes.isEmpty())
        return;
    // Static and raw (fromRawData) arrays are read-only and hold no secret
    // of ours; writing to them would crash.
    if (!bytes.data_ptr()->isMutable()) {
        bytes.clear();
        return;
    }
    OPENSSL_cleanse(const_cast<char *>(bytes.constData()), size_t(bytes.size()));
}

QByteArray deepCopy(const QByteArray &bytes)
{
    return QByteArray(bytes.constData(), bytes.size());
}

QString keyFingerprint(const QByteArray &publicKey)
{
    if (publicKey.size() != kKeySize)
        return QString();
    return QStringLiteral("SHA256:")
           + QString::fromLatin1(sha256(publicKey).toBase64(QByteArray::OmitTrailingEquals));
}

// ------------------------------------------------------------- HostKey ----

bool HostKey::generate(HostKey *key, QString *error)
{
    QByteArray privateKey, publicKey;
    if (!x25519Generate(&privateKey, &publicKey))
        return fail(error, QStringLiteral("cannot generate an X25519 key"));
    key->m_private = privateKey;
    key->m_public = publicKey;
    return true;
}

bool HostKey::fromPrivate(const QByteArray &privateKey, HostKey *key, QString *error)
{
    QByteArray publicKey;
    if (!x25519PublicFromPrivate(privateKey, &publicKey))
        return fail(error, QStringLiteral("not a valid X25519 private key"));
    key->m_private = deepCopy(privateKey); // the caller wipes its own copy
    key->m_public = publicKey;
    return true;
}

bool HostKey::load(const QString &path, HostKey *key, QString *error)
{
    const QByteArray native = QFile::encodeName(path);
    const int        fd = ::open(native.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return fail(error, QStringLiteral("%1: %2").arg(path, QString::fromLocal8Bit(strerror(errno))));

    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size != kKeySize) {
        ::close(fd);
        return fail(error, QStringLiteral("%1 is not a BTerm host key (expected %2 bytes)")
                               .arg(path).arg(kKeySize));
    }
    // A private key others can read is no longer private; tighten it.
    if ((info.st_mode & 077) != 0)
        (void)::fchmod(fd, 0600);

    QByteArray raw(kKeySize, '\0');
    ssize_t    got = 0;
    while (got < kKeySize) {
        const ssize_t n = ::read(fd, raw.data() + got, size_t(kKeySize - got));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += n;
    }
    ::close(fd);
    if (got != kKeySize) {
        secureWipe(raw);
        return fail(error, QStringLiteral("%1: short read").arg(path));
    }
    const bool ok = fromPrivate(raw, key, error);
    secureWipe(raw);
    return ok;
}

bool HostKey::loadOrCreate(const QString &path, HostKey *key, bool *created, QString *error)
{
    if (created)
        *created = false;
    if (QFileInfo::exists(path) || QFileInfo(path).isSymLink())
        return load(path, key, error);

    const QString directory = QFileInfo(path).absolutePath();
    if (!QFileInfo::exists(directory)) {
        if (!QDir().mkpath(directory))
            return fail(error, QStringLiteral("cannot create %1").arg(directory));
        ::chmod(QFile::encodeName(directory).constData(), 0700);
    }

    HostKey fresh;
    if (!generate(&fresh, error))
        return false;

    QByteArray temp = QFile::encodeName(path) + ".tmp.XXXXXX";
    const int  fd = ::mkstemp(temp.data());
    if (fd < 0)
        return fail(error, QStringLiteral("cannot write a key next to %1: %2")
                               .arg(path, QString::fromLocal8Bit(strerror(errno))));
    (void)::fchmod(fd, 0600);
    QByteArray privateKey = fresh.privateKey();
    ssize_t    written = 0;
    while (written < privateKey.size()) {
        const ssize_t n = ::write(fd, privateKey.constData() + written, size_t(privateKey.size() - written));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        written += n;
    }
    secureWipe(privateKey);
    const bool flushed = written == kKeySize && ::fsync(fd) == 0;
    int        saved = flushed ? 0 : (errno ? errno : EIO);
    ::close(fd);

    // link(), unlike rename(), never replaces a key that appeared meanwhile:
    // two processes starting at once (the service and an installer running
    // --fingerprint) must end up with the same key, not one each.
    const QByteArray target = QFile::encodeName(path);
    bool             placed = false;
    if (flushed) {
        if (::link(temp.constData(), target.constData()) == 0) {
            placed = true;
        } else {
            saved = errno;
            // Filesystems without hard links: best effort.
            if ((saved == EPERM || saved == ENOTSUP || saved == EOPNOTSUPP)
                && !QFileInfo::exists(path) && ::rename(temp.constData(), target.constData()) == 0) {
                placed = true;
            }
        }
    }
    ::unlink(temp.constData()); // the temporary name only; ENOENT after a rename
    if (!placed) {
        if (saved == EEXIST)
            return load(path, key, error); // another process won the race: use its key
        return fail(error, QStringLiteral("cannot write %1: %2")
                               .arg(path, QString::fromLocal8Bit(strerror(saved))));
    }

    *key = fresh;
    if (created)
        *created = true;
    return true;
}

void HostKey::clear()
{
    secureWipe(m_private);
    m_private.clear();
    m_public.clear();
}

// ------------------------------------------------------- SecureChannel ----

SecureChannel::~SecureChannel()
{
    clear();
}

void SecureChannel::clear()
{
    for (QByteArray *secret : {&m_ck, &m_localStaticPrivate, &m_ephemeralPrivate, &m_fixedEphemeral,
                               &m_handshakeCipher.key, &m_send.key, &m_receive.key}) {
        secureWipe(*secret);
        secret->clear();
    }
    m_h.clear();
    m_remoteStatic.clear();
    m_ephemeralPublic.clear();
    m_remoteEphemeral.clear();
    m_handshakeCipher.nonce = m_send.nonce = m_receive.nonce = 0;
    m_established = false;
    m_step = Step::Idle;
}

void SecureChannel::initialize(const QByteArray &prologue)
{
    const QByteArray fixed = deepCopy(m_fixedEphemeral); // clear() wipes the original
    clear();
    m_fixedEphemeral = fixed;
    m_h = QByteArray(kProtocolName, int(sizeof(kProtocolName) - 1));
    m_ck = deepCopy(m_h);
    mixHash(prologue);
}

void SecureChannel::mixHash(const QByteArray &data)
{
    m_h = sha256(m_h + data);
}

bool SecureChannel::mixKey(const QByteArray &inputKeyMaterial, QString *error)
{
    QByteArray chainingKey, tempKey;
    hkdf2(m_ck, inputKeyMaterial, &chainingKey, &tempKey);
    secureWipe(m_ck);
    m_ck = chainingKey;
    secureWipe(m_handshakeCipher.key);
    m_handshakeCipher.key = tempKey;
    m_handshakeCipher.nonce = 0;
    if (m_ck.size() != kKeySize || !m_handshakeCipher.hasKey())
        return fail(error, QStringLiteral("key derivation failed"));
    return true;
}

bool SecureChannel::encryptAndHash(const QByteArray &plaintext, QByteArray *out, QString *error)
{
    QByteArray ciphertext;
    if (m_handshakeCipher.hasKey()) {
        if (!aeadEncrypt(m_handshakeCipher.key, m_handshakeCipher.nonce, m_h, plaintext, &ciphertext))
            return fail(error, QStringLiteral("encryption failed"));
        ++m_handshakeCipher.nonce;
    } else {
        ciphertext = plaintext;
    }
    mixHash(ciphertext);
    *out = ciphertext;
    return true;
}

bool SecureChannel::decryptAndHash(const QByteArray &ciphertext, QByteArray *out, QString *error)
{
    QByteArray plaintext;
    if (m_handshakeCipher.hasKey()) {
        if (!aeadDecrypt(m_handshakeCipher.key, m_handshakeCipher.nonce, m_h, ciphertext, &plaintext))
            return fail(error, QStringLiteral("the peer does not hold the expected key"));
        ++m_handshakeCipher.nonce;
    } else {
        plaintext = ciphertext;
    }
    mixHash(ciphertext);
    *out = plaintext;
    return true;
}

bool SecureChannel::makeEphemeral(QString *error)
{
    if (!m_fixedEphemeral.isEmpty()) {
        m_ephemeralPrivate = deepCopy(m_fixedEphemeral);
        if (!x25519PublicFromPrivate(m_ephemeralPrivate, &m_ephemeralPublic))
            return fail(error, QStringLiteral("invalid test ephemeral key"));
        return true;
    }
    if (!x25519Generate(&m_ephemeralPrivate, &m_ephemeralPublic))
        return fail(error, QStringLiteral("cannot generate an ephemeral key"));
    return true;
}

void SecureChannel::split(bool initiator)
{
    QByteArray first, second;
    hkdf2(m_ck, QByteArray(), &first, &second);
    m_send.key = initiator ? first : second;
    m_receive.key = initiator ? second : first;
    m_send.nonce = m_receive.nonce = 0;

    // Nothing from the handshake is needed any more except the hash.
    for (QByteArray *secret : {&m_ck, &m_localStaticPrivate, &m_ephemeralPrivate, &m_handshakeCipher.key}) {
        secureWipe(*secret);
        secret->clear();
    }
    m_established = true;
    m_step = Step::Done;
}

bool SecureChannel::startInitiator(const QByteArray &remoteStatic, const QByteArray &prologue,
                                   QString *error)
{
    if (remoteStatic.size() != kKeySize)
        return fail(error, QStringLiteral("invalid host key"));
    initialize(prologue);
    m_remoteStatic = remoteStatic;
    mixHash(m_remoteStatic); // pre-message: <- s
    m_step = Step::InitiatorWrite1;
    return true;
}

bool SecureChannel::startResponder(const HostKey &hostKey, const QByteArray &prologue, QString *error)
{
    if (!hostKey.isValid())
        return fail(error, QStringLiteral("no host key"));
    initialize(prologue);
    m_localStaticPrivate = hostKey.privateKey(); // a copy: split() wipes it
    mixHash(hostKey.publicKey()); // pre-message: <- s
    m_step = Step::ResponderRead1;
    return true;
}

bool SecureChannel::writeMessage1(const QByteArray &payload, QByteArray *message, QString *error)
{
    if (m_step != Step::InitiatorWrite1)
        return fail(error, QStringLiteral("handshake out of order"));
    if (!makeEphemeral(error))
        return false;

    QByteArray out = m_ephemeralPublic; // e
    mixHash(m_ephemeralPublic);
    QByteArray dh;                      // es
    if (!x25519(m_ephemeralPrivate, m_remoteStatic, &dh))
        return fail(error, QStringLiteral("key agreement failed"));
    const bool mixed = mixKey(dh, error);
    secureWipe(dh);
    if (!mixed)
        return false;
    QByteArray sealed;
    if (!encryptAndHash(payload, &sealed, error))
        return false;
    *message = out + sealed;
    m_step = Step::InitiatorRead2;
    return true;
}

bool SecureChannel::readMessage1(const QByteArray &message, QByteArray *payload, QString *error)
{
    if (m_step != Step::ResponderRead1)
        return fail(error, QStringLiteral("handshake out of order"));
    if (message.size() < kKeySize + kTagSize)
        return fail(error, QStringLiteral("key exchange message too short"));

    m_remoteEphemeral = message.left(kKeySize); // e
    mixHash(m_remoteEphemeral);
    QByteArray dh;                               // es
    if (!x25519(m_localStaticPrivate, m_remoteEphemeral, &dh))
        return fail(error, QStringLiteral("key agreement failed"));
    const bool mixed = mixKey(dh, error);
    secureWipe(dh);
    if (!mixed)
        return false;
    if (!decryptAndHash(message.mid(kKeySize), payload, error))
        return false;
    m_step = Step::ResponderWrite2;
    return true;
}

bool SecureChannel::writeMessage2(const QByteArray &payload, QByteArray *message, QString *error)
{
    if (m_step != Step::ResponderWrite2)
        return fail(error, QStringLiteral("handshake out of order"));
    if (!makeEphemeral(error))
        return false;

    QByteArray out = m_ephemeralPublic; // e
    mixHash(m_ephemeralPublic);
    QByteArray dh;                      // ee
    if (!x25519(m_ephemeralPrivate, m_remoteEphemeral, &dh))
        return fail(error, QStringLiteral("key agreement failed"));
    const bool mixed = mixKey(dh, error);
    secureWipe(dh);
    if (!mixed)
        return false;
    QByteArray sealed;
    if (!encryptAndHash(payload, &sealed, error))
        return false;
    *message = out + sealed;
    split(false);
    return true;
}

bool SecureChannel::readMessage2(const QByteArray &message, QByteArray *payload, QString *error)
{
    if (m_step != Step::InitiatorRead2)
        return fail(error, QStringLiteral("handshake out of order"));
    if (message.size() < kKeySize + kTagSize)
        return fail(error, QStringLiteral("key exchange message too short"));

    m_remoteEphemeral = message.left(kKeySize); // e
    mixHash(m_remoteEphemeral);
    QByteArray dh;                               // ee
    if (!x25519(m_ephemeralPrivate, m_remoteEphemeral, &dh))
        return fail(error, QStringLiteral("key agreement failed"));
    const bool mixed = mixKey(dh, error);
    secureWipe(dh);
    if (!mixed)
        return false;
    if (!decryptAndHash(message.mid(kKeySize), payload, error))
        return false;
    split(true);
    return true;
}

bool SecureChannel::encrypt(const QByteArray &plaintext, QByteArray *ciphertext, QString *error)
{
    if (!m_established)
        return fail(error, QStringLiteral("channel not established"));
    if (m_send.nonce == ~quint64(0))
        return fail(error, QStringLiteral("nonce exhausted"));
    if (!aeadEncrypt(m_send.key, m_send.nonce, QByteArray(), plaintext, ciphertext))
        return fail(error, QStringLiteral("encryption failed"));
    ++m_send.nonce;
    return true;
}

bool SecureChannel::decrypt(const QByteArray &ciphertext, QByteArray *plaintext, QString *error)
{
    if (!m_established)
        return fail(error, QStringLiteral("channel not established"));
    if (m_receive.nonce == ~quint64(0))
        return fail(error, QStringLiteral("nonce exhausted"));
    if (!aeadDecrypt(m_receive.key, m_receive.nonce, QByteArray(), ciphertext, plaintext))
        return fail(error, QStringLiteral("a frame failed authentication"));
    ++m_receive.nonce;
    return true;
}

} // namespace bterm
