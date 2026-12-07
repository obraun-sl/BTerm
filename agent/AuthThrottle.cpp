#include "agent/AuthThrottle.hpp"

#include <QtGlobal>

AuthThrottle::AuthThrottle()
{
    m_clock.start();
}

qint64 AuthThrottle::now() const
{
    return m_testClock ? m_testClock() : m_clock.elapsed();
}

void AuthThrottle::prune(qint64 now)
{
    while (!m_globalFailures.isEmpty() && m_globalFailures.first() <= now - kGlobalWindowMs)
        m_globalFailures.removeFirst();

    for (auto it = m_peers.begin(); it != m_peers.end();) {
        if (it->lockedUntil <= now && it->lastFailure <= now - kForgetPeerMs)
            it = m_peers.erase(it);
        else
            ++it;
    }
}

int AuthThrottle::secondsUntilAllowed(const QString &peer)
{
    const qint64 t = now();
    prune(t);

    qint64 waitMs = 0;
    const auto found = m_peers.constFind(peer.toUpper());
    if (found != m_peers.constEnd() && found->lockedUntil > t)
        waitMs = found->lockedUntil - t;

    const int count = m_globalFailures.size();
    if (count >= kGlobalMaxFailures) {
        // Allowed again once enough of the oldest failures have aged out.
        const qint64 freedAt = m_globalFailures.at(count - kGlobalMaxFailures) + kGlobalWindowMs;
        waitMs = qMax(waitMs, freedAt - t);
    }
    return waitMs <= 0 ? 0 : int((waitMs + 999) / 1000);
}

void AuthThrottle::recordFailure(const QString &peer)
{
    const qint64 t = now();
    prune(t);

    Peer &state = m_peers[peer.toUpper()];
    ++state.failures;
    state.lastFailure = t;
    if (state.failures % kPeerFreeAttempts == 0) {
        const int rounds = qMin(state.failures / kPeerFreeAttempts - 1, 16);
        const qint64 lockMs = qMin(qint64(kPeerBaseLockMs) << rounds, qint64(kPeerMaxLockMs));
        state.lockedUntil = t + lockMs;
    }
    m_globalFailures.append(t);
}

void AuthThrottle::recordSuccess(const QString &peer)
{
    m_peers.remove(peer.toUpper());
}
