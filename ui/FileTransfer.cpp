#include "FileTransfer.hpp"

#include "BTermConnection.hpp"

#include <QFileInfo>
#include <QTimer>

namespace {

// Unconfirmed bytes allowed on the wire. RFCOMM runs at roughly 100 kB/s, so
// this is about a second of buffering: enough to keep the link busy, small
// enough that a cancel takes effect immediately and the shell stays usable.
constexpr qint64 kWindow = 128 * 1024;

// The session keepalive already notices a dead link; this only catches a box
// that is alive but has stopped draining the transfer.
constexpr int kStallLimitMs = 60000;

} // namespace

FileTransfer::FileTransfer(BTermConnection *connection, QObject *parent)
    : QObject(parent), m_connection(connection)
{
    connect(m_connection, &BTermConnection::fileAccepted, this, &FileTransfer::onAccepted);
    connect(m_connection, &BTermConnection::fileAcknowledged, this, &FileTransfer::onAcknowledged);
    connect(m_connection, &BTermConnection::fileFinished, this, &FileTransfer::onFinished);
    connect(m_connection, &BTermConnection::writeQueueDrained, this, [this]() { pump(); });
    connect(m_connection, &BTermConnection::sessionEnded, this,
            [this](int, const QString &) { conclude(false, tr("The session ended.")); });
    connect(m_connection, &BTermConnection::failed, this,
            [this](const QString &reason) { conclude(false, reason); });
    // A plain Disconnect emits neither of the above.
    connect(m_connection, &BTermConnection::stateChanged, this,
            [this](BTermConnection::State state, const QString &) {
                if (state == BTermConnection::State::Idle || state == BTermConnection::State::Closing)
                    conclude(false, tr("The session was closed."));
            });

    m_watchdog = new QTimer(this);
    m_watchdog->setInterval(5000);
    connect(m_watchdog, &QTimer::timeout, this, [this]() {
        if (m_state != State::Idle && m_sinceLastAck.isValid()
            && m_sinceLastAck.elapsed() > kStallLimitMs) {
            cancel(tr("The box stopped acknowledging the transfer."));
        }
    });
}

bool FileTransfer::start(const QString &localPath, const QString &destination, bool overwrite,
                         QString *error)
{
    const auto bail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };

    if (m_state != State::Idle)
        return bail(tr("A transfer is already running."));
    if (!m_connection || m_connection->state() != BTermConnection::State::Ready)
        return bail(tr("Sign in to a box first."));
    if (!m_connection->supportsFileUpload())
        return bail(tr("This box runs an agent that is too old to receive files."));

    const QFileInfo info(localPath);
    if (!info.exists() || !info.isFile())
        return bail(tr("%1 is not a file.").arg(localPath));

    m_file.setFileName(localPath);
    if (!m_file.open(QIODevice::ReadOnly))
        return bail(tr("Cannot read %1: %2").arg(localPath, m_file.errorString()));

    m_localPath = localPath;
    m_remotePath.clear();
    m_total = info.size();
    m_sent = 0;
    m_confirmed = 0;
    m_hash.reset();
    m_state = State::Waiting;
    ++m_id;
    m_clock.start();
    m_sinceLastAck.start();
    m_watchdog->start();

    // Only the executable bit is carried over; the rest would drag this
    // machine's umask onto the box for no good reason.
    const int mode = info.isExecutable() ? 0755 : 0644;
    m_connection->sendFileStart(m_id, info.fileName(), m_total, destination, mode, overwrite);
    return true;
}

void FileTransfer::onAccepted(qint64 id, bool ok, const QString &path, const QString &message)
{
    if (m_state != State::Waiting || id != m_id)
        return;
    if (!ok) {
        conclude(false, message.isEmpty() ? tr("The box refused the transfer.") : message);
        return;
    }
    m_remotePath = path;
    m_state = State::Sending;
    m_sinceLastAck.restart();
    emit accepted(path);
    pump();
}

void FileTransfer::pump()
{
    if (m_state != State::Sending)
        return;

    while (m_sent - m_confirmed < kWindow && m_sent < m_total) {
        // Never more than announced, even if the file grows meanwhile: the
        // agent aborts on a single byte past the size.
        const QByteArray chunk = m_file.read(qMin<qint64>(bterm::kFileChunkSize, m_total - m_sent));
        if (chunk.isEmpty()) {
            // Short read on a file that claimed to be longer: the agent would
            // reject the size mismatch anyway, so say why here.
            cancel(tr("%1 was truncated while it was being sent.").arg(m_localPath));
            return;
        }
        m_hash.addData(chunk);
        m_sent += chunk.size();
        m_connection->sendFileChunk(chunk);
    }

    if (m_sent >= m_total) {
        m_state = State::Finishing;
        m_file.close();
        m_connection->sendFileEnd(m_id, QString::fromLatin1(m_hash.result().toHex()));
    }
}

void FileTransfer::onAcknowledged(qint64 id, qint64 received)
{
    if (m_state == State::Idle || id != m_id)
        return;
    m_confirmed = qBound(m_confirmed, received, m_total);
    m_sinceLastAck.restart();

    const double seconds = qMax(0.001, m_clock.elapsed() / 1000.0);
    emit progress(m_confirmed, m_total, m_confirmed / seconds);
    pump();
}

void FileTransfer::onFinished(qint64 id, bool ok, const QString &path, qint64 bytes,
                              const QString &message)
{
    if (m_state == State::Idle || id != m_id)
        return;
    if (ok) {
        m_confirmed = bytes;
        const double seconds = qMax(0.001, m_clock.elapsed() / 1000.0);
        emit progress(m_confirmed, m_total, m_confirmed / seconds);
        conclude(true, path.isEmpty() ? m_remotePath : path);
    } else {
        conclude(false, message.isEmpty() ? tr("The transfer failed on the box.") : message);
    }
}

void FileTransfer::cancel(const QString &reason)
{
    if (m_state == State::Idle)
        return;
    const QString text = reason.isEmpty() ? tr("Cancelled") : reason;
    m_connection->sendFileAbort(m_id, text);
    conclude(false, text);
}

void FileTransfer::conclude(bool ok, const QString &message)
{
    if (m_state == State::Idle)
        return;
    m_state = State::Idle;
    m_watchdog->stop();
    m_file.close();
    emit finished(ok, message);
}
