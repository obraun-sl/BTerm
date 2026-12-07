#pragma once

// Sends one local file to the box over the session that is already open.
//
// The link is slow and shared with the shell, so the sender is paced by the
// agent's acknowledgements rather than by how fast the file can be read: at
// most one window of unconfirmed bytes is ever outstanding. Progress is
// therefore what the box has really taken, not what Qt has buffered.

#include <QByteArray>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QFile>
#include <QObject>
#include <QString>

class QTimer;
class BTermConnection;

class FileTransfer : public QObject
{
    Q_OBJECT

public:
    explicit FileTransfer(BTermConnection *connection, QObject *parent = nullptr);

    bool start(const QString &localPath, const QString &destination, bool overwrite,
               QString *error);
    void cancel(const QString &reason = QString());

    bool    active() const { return m_state != State::Idle; }
    qint64  totalBytes() const { return m_total; }
    QString localPath() const { return m_localPath; }
    QString remotePath() const { return m_remotePath; }

signals:
    // The box opened the destination; path is where the file will land.
    void accepted(const QString &path);
    void progress(qint64 confirmed, qint64 total, double bytesPerSecond);
    void finished(bool ok, const QString &message);

private:
    enum class State { Idle, Waiting, Sending, Finishing };

    void pump();
    void onAccepted(qint64 id, bool ok, const QString &path, const QString &message);
    void onAcknowledged(qint64 id, qint64 received);
    void onFinished(qint64 id, bool ok, const QString &path, qint64 bytes, const QString &message);
    void conclude(bool ok, const QString &message);

    BTermConnection *m_connection = nullptr;
    QTimer          *m_watchdog = nullptr;

    QFile              m_file;
    QCryptographicHash m_hash{QCryptographicHash::Sha256};
    QElapsedTimer      m_clock;
    QElapsedTimer      m_sinceLastAck;

    State   m_state = State::Idle;
    QString m_localPath;
    QString m_remotePath;
    qint64  m_id = 0;
    qint64  m_total = 0;
    qint64  m_sent = 0;
    qint64  m_confirmed = 0;
};
