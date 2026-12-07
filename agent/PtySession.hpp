#pragma once

// A pseudo-terminal plus the login shell running behind it, the same shape of
// thing sshd sets up for an interactive session.

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>

#include <sys/types.h>

struct UserAccount;
class QSocketNotifier;
class QTimer;

class PtySession : public QObject
{
    Q_OBJECT

public:
    explicit PtySession(QObject *parent = nullptr);
    ~PtySession() override;

    // Opened before authentication so PAM can be told the real tty name.
    bool    allocate(QString *error);
    QString slaveName() const { return m_slaveName; }

    // Forks, drops to the account (resolved beforehand: no name service
    // lookups after fork) and execs its login shell.
    bool start(const UserAccount &account, int cols, int rows, const QString &term,
               const QStringList &extraEnvironment, QString *error);

    void write(const QByteArray &bytes);
    void resize(int cols, int rows);

    // SIGHUP, then SIGKILL if the shell ignores it.
    void requestStop();

    // Stops draining the pty so the kernel buffer, not our heap, absorbs the
    // backlog when the Bluetooth link cannot keep up.
    void setOutputPaused(bool paused);

    bool    isRunning() const { return m_pid > 0; }
    QString shell() const { return m_shell; }

signals:
    void output(const QByteArray &bytes);
    void finished(int exitCode, const QString &reason);

private:
    void onReadable();
    void reap(bool blocking);
    void teardown();

    int              m_masterFd = -1;
    QString          m_slaveName;
    pid_t            m_pid = -1;
    QString          m_shell;
    QSocketNotifier *m_notifier = nullptr;
    QTimer          *m_reaper = nullptr;
    QTimer          *m_killTimer = nullptr;
    bool             m_finishedEmitted = false;
};
