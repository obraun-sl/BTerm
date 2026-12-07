// Unit tests for the pieces that need neither a display nor Bluetooth: the
// session encryption, the host key store, the sign-in throttle and the JSON
// number guard.
//
// The Noise known-answer vectors were produced by an independent
// implementation of Noise_NK_25519_ChaChaPoly_SHA256 (Python, on
// pyca/cryptography rather than OpenSSL), written from the specification.

#include "agent/AuthThrottle.hpp"
#include "common/BTermProtocol.hpp"
#include "common/SecureChannel.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonValue>
#include <QTemporaryDir>
#include <QTextStream>

#include <atomic>
#include <cmath>
#include <limits>
#include <thread>
#include <vector>
#include <sys/stat.h>

using namespace bterm;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const char *what, int line)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        QTextStream(stderr) << "FAIL line " << line << ": " << what << "\n";
    }
}
#define CHECK(cond) check((cond), #cond, __LINE__)

QByteArray hex(const char *text)
{
    return QByteArray::fromHex(text);
}

QByteArray range(int first, int count)
{
    QByteArray out;
    for (int i = 0; i < count; ++i)
        out.append(char(first + i));
    return out;
}

const QByteArray kPrologue = QByteArray("BTerm/2", 7) + QByteArray(1, '\0')
                             + QByteArray("{\"agent\":\"2.0.0\",\"proto\":2}");

struct Pair {
    SecureChannel initiator;
    SecureChannel responder;
};

// Runs a full handshake; returns false on any step failing.
bool handshake(Pair &pair, const HostKey &hostKey, const QByteArray &pinned,
               const QByteArray &initiatorPrologue, const QByteArray &responderPrologue,
               QByteArray *message1 = nullptr, QByteArray *message2 = nullptr,
               QByteArray *payload2 = nullptr)
{
    QString    error;
    QByteArray m1, m2, p1, p2;
    if (!pair.initiator.startInitiator(pinned, initiatorPrologue, &error))
        return false;
    if (!pair.responder.startResponder(hostKey, responderPrologue, &error))
        return false;
    if (!pair.initiator.writeMessage1(QByteArray(), &m1, &error))
        return false;
    if (!pair.responder.readMessage1(m1, &p1, &error))
        return false;
    if (!pair.responder.writeMessage2(QByteArray("{\"host\":\"test\"}"), &m2, &error))
        return false;
    if (!pair.initiator.readMessage2(m2, &p2, &error))
        return false;
    if (message1)
        *message1 = m1;
    if (message2)
        *message2 = m2;
    if (payload2)
        *payload2 = p2;
    return true;
}

void testKnownAnswer()
{
    HostKey hostKey;
    QString error;
    CHECK(HostKey::fromPrivate(range(1, 32), &hostKey, &error));
    CHECK(hostKey.publicKey() == hex("07a37cbc142093c8b755dc1b10e86cb426374ad16aa853ed0bdfc0b2b86d1c7c"));

    Pair pair;
    pair.initiator.setEphemeralForTesting(range(0x41, 32));
    pair.responder.setEphemeralForTesting(range(0x81, 32));
    QByteArray m1, m2, p2;
    CHECK(handshake(pair, hostKey, hostKey.publicKey(), kPrologue, kPrologue, &m1, &m2, &p2));
    CHECK(m1 == hex("64b101b1d0be5a8704bd078f9895001fc03e8e9f9522f188dd128d9846d4846685820861fb6bd07f05cd3e9b81b43f4d"));
    CHECK(m2 == hex("883186b800b41d5cf0429695da9b3cc4f328ebcd184a6e482fa578c103f06c7795d3ddfd1cebef420a52a275f6f8f2e8d52b1313524f48fca67045afe86c89"));
    CHECK(p2 == QByteArray("{\"host\":\"test\"}"));
    CHECK(pair.initiator.handshakeHash() == hex("e62f58f1754ecdda1d3a01f57784fee8bfb2c233aaee6ae4c1582814dbba2da5"));
    CHECK(pair.initiator.handshakeHash() == pair.responder.handshakeHash());
    CHECK(pair.initiator.established() && pair.responder.established());

    QByteArray c, p;
    CHECK(pair.initiator.encrypt("hello agent", &c, &error));
    CHECK(c == hex("e4daffb83e12a1c082c053edcb47737fb276c0b7ba413da50e5475"));
    CHECK(pair.responder.decrypt(c, &p, &error) && p == "hello agent");
    CHECK(pair.responder.encrypt("hello ui", &c, &error));
    CHECK(c == hex("5475ee7624f30ef3e288d15c811ffff650ed2882e484be42"));
    CHECK(pair.initiator.decrypt(c, &p, &error) && p == "hello ui");
    CHECK(pair.initiator.encrypt("second", &c, &error));
    CHECK(c == hex("d0b756e45d83ab3cc2c984a7e51528b83150913e70f2"));
    CHECK(pair.responder.decrypt(c, &p, &error) && p == "second");

    // The agent's host key must survive the handshake (split() wipes the
    // channel's own copy, never the original).
    CHECK(hostKey.privateKey() == range(1, 32));
}

void testRejections()
{
    QString error;
    HostKey hostKey, impostor;
    CHECK(HostKey::generate(&hostKey, &error));
    CHECK(HostKey::generate(&impostor, &error));

    {   // Random keys still interoperate.
        Pair pair;
        CHECK(handshake(pair, hostKey, hostKey.publicKey(), kPrologue, kPrologue));
    }
    {   // An impostor without the pinned key cannot finish the handshake.
        Pair pair;
        CHECK(!handshake(pair, impostor, hostKey.publicKey(), kPrologue, kPrologue));
    }
    {   // A tampered Hello (prologue) is detected.
        Pair pair;
        QByteArray other = kPrologue;
        other[other.size() - 2] = '3';
        CHECK(!handshake(pair, hostKey, hostKey.publicKey(), other, kPrologue));
    }
    {   // A flipped bit in message 2 is detected by the client.
        Pair       pair;
        QByteArray m1, m2, p;
        CHECK(pair.initiator.startInitiator(hostKey.publicKey(), kPrologue, &error));
        CHECK(pair.responder.startResponder(hostKey, kPrologue, &error));
        CHECK(pair.initiator.writeMessage1(QByteArray(), &m1, &error));
        CHECK(pair.responder.readMessage1(m1, &p, &error));
        CHECK(pair.responder.writeMessage2("x", &m2, &error));
        m2[40] = char(m2[40] ^ 0x01);
        CHECK(!pair.initiator.readMessage2(m2, &p, &error));
        CHECK(!pair.initiator.established());
    }
    {   // Truncated messages and out-of-order calls are refused.
        Pair       pair;
        QByteArray p, m;
        CHECK(pair.responder.startResponder(hostKey, kPrologue, &error));
        CHECK(!pair.responder.readMessage1(QByteArray(40, 'a'), &p, &error));
        CHECK(!pair.responder.writeMessage2("x", &m, &error));
        CHECK(!pair.initiator.encrypt("x", &m, &error));
    }
    {   // A low-order (all-zero) public key is refused.
        SecureChannel channel;
        QByteArray    m;
        CHECK(channel.startInitiator(QByteArray(kKeySize, '\0'), kPrologue, &error));
        CHECK(!channel.writeMessage1(QByteArray(), &m, &error));
    }
    {   // Replay, reordering and tampering of transport frames.
        Pair pair;
        CHECK(handshake(pair, hostKey, hostKey.publicKey(), kPrologue, kPrologue));
        QByteArray a, b, p;
        CHECK(pair.initiator.encrypt("first", &a, &error));
        CHECK(pair.initiator.encrypt("second", &b, &error));
        CHECK(!pair.responder.decrypt(b, &p, &error)); // skipped one
        Pair pair2;
        CHECK(handshake(pair2, hostKey, hostKey.publicKey(), kPrologue, kPrologue));
        CHECK(pair2.initiator.encrypt("first", &a, &error));
        CHECK(pair2.responder.decrypt(a, &p, &error) && p == "first");
        CHECK(!pair2.responder.decrypt(a, &p, &error)); // replayed
        Pair pair3;
        CHECK(handshake(pair3, hostKey, hostKey.publicKey(), kPrologue, kPrologue));
        CHECK(pair3.initiator.encrypt("first", &a, &error));
        a[0] = char(a[0] ^ 0x80);
        CHECK(!pair3.responder.decrypt(a, &p, &error));
        CHECK(!pair3.responder.decrypt(QByteArray(5, 'x'), &p, &error)); // shorter than a tag
        // An empty plaintext round-trips (Ping frames can be empty).
        Pair pair4;
        CHECK(handshake(pair4, hostKey, hostKey.publicKey(), kPrologue, kPrologue));
        CHECK(pair4.responder.encrypt(QByteArray(), &a, &error) && a.size() == kTagSize);
        CHECK(pair4.initiator.decrypt(a, &p, &error) && p.isEmpty());
    }
}

void testHostKeyStore()
{
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QString path = dir.path() + QStringLiteral("/state/host_key");
    QString       error;
    HostKey       first, second;
    bool          created = false;
    CHECK(HostKey::loadOrCreate(path, &first, &created, &error));
    CHECK(created);
    CHECK(first.isValid());
    struct stat info {};
    CHECK(::stat(QFile::encodeName(path).constData(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    CHECK(QFileInfo(path).size() == kKeySize);

    CHECK(HostKey::loadOrCreate(path, &second, &created, &error));
    CHECK(!created);
    CHECK(second.publicKey() == first.publicKey());
    CHECK(first.fingerprint().startsWith(QLatin1String("SHA256:")));
    CHECK(first.fingerprint().size() == 7 + 43);

    // Loose permissions are tightened on load.
    ::chmod(QFile::encodeName(path).constData(), 0644);
    CHECK(HostKey::load(path, &second, &error));
    CHECK(::stat(QFile::encodeName(path).constData(), &info) == 0 && (info.st_mode & 0777) == 0600);

    // Garbage is refused.
    QFile junk(dir.path() + QStringLiteral("/junk"));
    CHECK(junk.open(QIODevice::WriteOnly));
    junk.write("short");
    junk.close();
    CHECK(!HostKey::load(junk.fileName(), &second, &error));
}

// The service and an installer running --fingerprint can create the key at
// the same moment: every process must end up with the key that is on disk.
void testHostKeyRace()
{
    constexpr int kRounds = 30;
    constexpr int kThreads = 6;
    int           disagreements = 0, failures = 0;
    for (int round = 0; round < kRounds; ++round) {
        QTemporaryDir dir;
        CHECK(dir.isValid());
        const QString           path = dir.path() + QStringLiteral("/state/host_key");
        std::vector<QByteArray> keys(kThreads);
        std::vector<char>       ok(kThreads, 0);
        std::atomic<bool>       go{false};
        std::vector<std::thread> threads;
        for (int i = 0; i < kThreads; ++i) {
            threads.emplace_back([&, i]() {
                while (!go.load())
                    std::this_thread::yield();
                HostKey key;
                QString error;
                ok[i] = HostKey::loadOrCreate(path, &key, nullptr, &error);
                keys[i] = key.publicKey();
            });
        }
        go = true;
        for (std::thread &thread : threads)
            thread.join();

        HostKey onDisk;
        QString error;
        if (!HostKey::load(path, &onDisk, &error)) {
            ++failures;
            continue;
        }
        for (int i = 0; i < kThreads; ++i) {
            if (!ok[i])
                ++failures;
            else if (keys[i] != onDisk.publicKey())
                ++disagreements;
        }
        // No temporary left behind.
        CHECK(QDir(dir.path() + QStringLiteral("/state")).entryList(QDir::Files).size() == 1);
    }
    CHECK(failures == 0);
    CHECK(disagreements == 0);
}

void testWipe()
{
    QByteArray secret("password123");
    QByteArray shared = secret;          // implicitly shared
    QByteArray separate = deepCopy(secret);
    secureWipe(shared);
    CHECK(secret == QByteArray(11, '\0')); // the original buffer itself is wiped
    CHECK(separate == "password123");
    QByteArray literal = QByteArrayLiteral("static data");
    secureWipe(literal);                 // read-only data: must not crash
    CHECK(literal.isEmpty());
}

void testJsonNumbers()
{
    CHECK(jsonToInt64(QJsonValue(42.0), -1) == 42);
    CHECK(jsonToInt64(QJsonValue(-3.0), 0) == -3);
    CHECK(jsonToInt64(QJsonValue(1.5), -1) == -1);
    CHECK(jsonToInt64(QJsonValue(1e300), -1) == -1);
    CHECK(jsonToInt64(QJsonValue(std::numeric_limits<double>::infinity()), -1) == -1);
    CHECK(jsonToInt64(QJsonValue(QStringLiteral("12")), -1) == -1);
    CHECK(jsonToInt64(QJsonValue(), 7) == 7);
    CHECK(jsonToInt64(QJsonValue(9007199254740992.0), -1) == 9007199254740992LL);
}

void testThrottle()
{
    AuthThrottle throttle;
    const QString a = QStringLiteral("AA:AA:AA:AA:AA:AA");
    const QString b = QStringLiteral("BB:BB:BB:BB:BB:BB");
    qint64        now = 1000000;
    throttle.setClockForTesting([&now]() { return now; });

    CHECK(throttle.secondsUntilAllowed(a) == 0);
    throttle.recordFailure(a);
    throttle.recordFailure(a);
    CHECK(throttle.secondsUntilAllowed(a) == 0); // first attempts are free
    throttle.recordFailure(a);
    const int locked = throttle.secondsUntilAllowed(a);
    CHECK(locked >= 29 && locked <= 30);
    CHECK(throttle.secondsUntilAllowed(b) == 0); // another peer is not affected
    now += 31000;
    CHECK(throttle.secondsUntilAllowed(a) == 0);
    throttle.recordFailure(a);
    throttle.recordFailure(a);
    throttle.recordFailure(a);
    const int longer = throttle.secondsUntilAllowed(a);
    CHECK(longer >= 59 && longer <= 60); // doubles
    throttle.recordSuccess(a);
    CHECK(throttle.secondsUntilAllowed(a) == 0);

    // The global cap stops address-hopping.
    AuthThrottle global;
    global.setClockForTesting([&now]() { return now; });
    for (int i = 0; i < AuthThrottle::kGlobalMaxFailures; ++i)
        global.recordFailure(QStringLiteral("00:00:00:00:00:%1").arg(i, 2, 16, QLatin1Char('0')));
    CHECK(global.secondsUntilAllowed(QStringLiteral("CC:CC:CC:CC:CC:CC")) > 0);
    now += qint64(AuthThrottle::kGlobalWindowMs) + 1000;
    CHECK(global.secondsUntilAllowed(QStringLiteral("CC:CC:CC:CC:CC:CC")) == 0);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testKnownAnswer();
    testRejections();
    testHostKeyStore();
    testHostKeyRace();
    testWipe();
    testJsonNumbers();
    testThrottle();
    QTextStream(stdout) << g_checks - g_failures << "/" << g_checks << " checks passed\n";
    return g_failures == 0 ? 0 : 1;
}
