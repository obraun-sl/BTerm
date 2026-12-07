#pragma once

// Receives one uploaded file and writes it to disk *as the logged-in user*.
//
// The agent runs as root, so it must never open the destination itself: that
// would let a signed-in user drop files anywhere on the box, home directory
// permissions and all. Instead a child process drops to the user's uid/gid and
// does the open, the writing and the rename, exactly like the login shell
// would. Every permission question is then answered by the kernel.
//
// The file lands on a "<name>.bterm-part.XXXXXX" temporary next to its
// destination (created exclusively, so a planted file or symlink is never
// followed) and is renamed only once the announced number of bytes has
// arrived, so an aborted transfer never leaves a half file behind under the
// real name. Without "overwrite" the rename itself refuses to replace
// anything, so a file created meanwhile is not clobbered either.

#include <QByteArray>
#include <QObject>
#include <QString>

#include <sys/types.h>

struct UserAccount;
class QSocketNotifier;
class QTimer;

class FileReceiver : public QObject
{
    Q_OBJECT

public:
    explicit FileReceiver(QObject *parent = nullptr);
    ~FileReceiver() override;

    // Forks the writer. Fails here only on things root can already tell are
    // wrong (bad name, bad size); everything the user's own rights decide is
    // reported later through accepted()/finished(). Only the executable bit
    // of mode is honoured: the file lands as 0755 or 0644.
    bool start(const UserAccount &account, const QString &name, const QString &destination,
               qint64 size, int mode, bool overwrite, QString *error);

    // Bytes straight off the wire, in order.
    void write(const QByteArray &bytes);

    // No more data is coming. The writer finalises and reports.
    void finishInput();

    // Stops the transfer; the writer unlinks the temporary.
    void abort(const QString &reason);

    qint64 expectedSize() const { return m_expected; }
    qint64 consumedBytes() const { return m_consumed; }
    bool   running() const { return m_pid > 0; }

signals:
    // The destination could be opened; path is what it resolved to.
    void accepted(const QString &path);
    // Bytes handed over to the writer so far, cumulative.
    void progress(qint64 bytes);
    void finished(bool ok, const QString &path, qint64 bytes, const QString &message);

private:
    void onStatusReadable();
    void onWritable();
    void handleStatusLine(const QByteArray &line);
    void closeInput();
    void reap(bool blocking);
    void teardown();
    void emitFinished(bool ok, const QString &message);

    int              m_dataFd = -1;       // write end, to the child
    int              m_statusFd = -1;     // read end, from the child
    pid_t            m_pid = -1;
    QSocketNotifier *m_writeNotifier = nullptr;
    QSocketNotifier *m_statusNotifier = nullptr;
    QTimer          *m_reaper = nullptr;
    QTimer          *m_killTimer = nullptr;

    QByteArray m_queue;
    QByteArray m_statusBuffer;
    qint64     m_expected = 0;
    qint64     m_inputBytes = 0;   // handed to write() so far
    qint64     m_consumed = 0;     // actually passed to the writer
    QString    m_path;
    QString    m_abortReason;
    QString    m_childMessage;
    bool       m_inputDone = false;
    bool       m_accepted = false;
    bool       m_finishedEmitted = false;
    bool       m_childSucceeded = false;
};
