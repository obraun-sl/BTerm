#pragma once

// Slows down password guessing over the air.
//
// Pairing is open to anyone in radio range, and the per-connection limit
// alone would let a script reconnect forever. Two limits apply on top:
//
//  * per peer: every few consecutive failures lock that Bluetooth address
//    out, for twice as long each time;
//  * globally: past a number of failures in a sliding window, nobody may try
//    until the window clears. Bluetooth addresses can be forged, so this is
//    what actually bounds an attacker - at the price of a legitimate user
//    waiting a few minutes while an attack is under way.

#include <QHash>
#include <QElapsedTimer>
#include <QString>
#include <QVector>

#include <functional>

class AuthThrottle
{
public:
    static constexpr int kPeerFreeAttempts = 3;
    static constexpr int kPeerBaseLockMs = 30 * 1000;
    static constexpr int kPeerMaxLockMs = 15 * 60 * 1000;
    static constexpr int kGlobalMaxFailures = 10;
    static constexpr int kGlobalWindowMs = 10 * 60 * 1000;
    static constexpr int kForgetPeerMs = 60 * 60 * 1000;

    AuthThrottle();

    // 0 when the peer may try now, otherwise how long it must wait.
    int  secondsUntilAllowed(const QString &peer);
    void recordFailure(const QString &peer);
    void recordSuccess(const QString &peer);

    void setClockForTesting(std::function<qint64()> clock) { m_testClock = std::move(clock); }

private:
    struct Peer {
        int    failures = 0;
        qint64 lastFailure = 0;
        qint64 lockedUntil = 0;
    };

    qint64 now() const;
    void   prune(qint64 now);

    QHash<QString, Peer>    m_peers;
    QVector<qint64>         m_globalFailures; // oldest first
    QElapsedTimer           m_clock;
    std::function<qint64()> m_testClock;
};
