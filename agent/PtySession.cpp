#include "agent/PtySession.hpp"

#include "agent/UserAccount.hpp"

#include <QDebug>
#include <QFileInfo>
#include <QSocketNotifier>
#include <QTimer>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

PtySession::PtySession(QObject *parent) : QObject(parent) {}

PtySession::~PtySession()
{
    if (m_pid > 0) {
        ::kill(-m_pid, SIGKILL);
        reap(true);
    }
    teardown();
}

bool PtySession::allocate(QString *error)
{
    m_masterFd = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (m_masterFd < 0) {
        if (error) *error = QStringLiteral("posix_openpt: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        return false;
    }
    // Nothing PAM or anything else forks may inherit another session's pty.
    ::fcntl(m_masterFd, F_SETFD, FD_CLOEXEC);
    if (::grantpt(m_masterFd) != 0 || ::unlockpt(m_masterFd) != 0) {
        if (error) *error = QStringLiteral("grantpt/unlockpt: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        ::close(m_masterFd);
        m_masterFd = -1;
        return false;
    }
    char name[256] = {0};
    if (::ptsname_r(m_masterFd, name, sizeof(name)) != 0) {
        if (error) *error = QStringLiteral("ptsname_r: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        ::close(m_masterFd);
        m_masterFd = -1;
        return false;
    }
    m_slaveName = QString::fromLocal8Bit(name);
    return true;
}

bool PtySession::start(const UserAccount &account, int cols, int rows, const QString &term,
                       const QStringList &extraEnvironment, QString *error)
{
    if (m_masterFd < 0) {
        if (error) *error = QStringLiteral("no pty allocated");
        return false;
    }

    const QByteArray userBytes = account.name;
    const QByteArray home = account.home;
    QByteArray       shell = account.shell.isEmpty() ? QByteArray("/bin/sh") : account.shell;
    if (::access(shell.constData(), X_OK) != 0)
        shell = "/bin/sh";
    m_shell = QString::fromLocal8Bit(shell);

    const uid_t          uid = account.uid;
    const gid_t          gid = account.gid;
    const QVector<gid_t> groups = account.groups;

    // Environment is assembled here: the child must stay simple after fork().
    // BTerm sessions are not logind sessions (see /etc/pam.d/bterm), so
    // XDG_RUNTIME_DIR is only passed on when the user already has one from a
    // console or SSH login - inventing the path would break more than it fixes.
    QByteArray runtimeDir;
    {
        const QByteArray candidate = "/run/user/" + QByteArray::number(uint(uid));
        struct stat info {};
        if (::stat(candidate.constData(), &info) == 0 && S_ISDIR(info.st_mode)
            && info.st_uid == uid) {
            runtimeDir = candidate;
        }
    }

    QList<QByteArray> env;
    env << "HOME=" + home
        << "USER=" + userBytes
        << "LOGNAME=" + userBytes
        << "SHELL=" + shell
        << "TERM=" + (term.isEmpty() ? QByteArray("xterm-256color") : term.toLocal8Bit())
        << "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
        << "BTERM_SESSION=1";
    if (!runtimeDir.isEmpty())
        env << "XDG_RUNTIME_DIR=" + runtimeDir;
    for (const QString &entry : extraEnvironment) {
        const QByteArray raw = entry.toLocal8Bit();
        if (raw.contains('=') && !raw.startsWith("PATH=") && !raw.startsWith("HOME="))
            env << raw;
    }
    QVector<char *> envp;
    for (QByteArray &entry : env)
        envp << entry.data();
    envp << nullptr;

    // argv[0] starting with '-' is what makes the shell a login shell.
    const QByteArray shellBase = QFileInfo(m_shell).fileName().toLocal8Bit();
    QByteArray       argv0 = "-" + shellBase;
    char            *argv[] = {argv0.data(), nullptr};

    const QByteArray slaveBytes = m_slaveName.toLocal8Bit();

    // Hand the terminal to the user the way sshd does (owner, group tty,
    // 0620): screen, mesg and write refuse a terminal the user does not own.
    if (::geteuid() == 0) {
        gid_t         ttyGid = gid;
        struct group  grp {};
        struct group *found = nullptr;
        QByteArray    groupScratch(4096, Qt::Uninitialized);
        if (::getgrnam_r("tty", &grp, groupScratch.data(), size_t(groupScratch.size()), &found) == 0
            && found) {
            ttyGid = grp.gr_gid;
        }
        if (::chown(slaveBytes.constData(), uid, ttyGid) != 0
            || ::chmod(slaveBytes.constData(), 0620) != 0) {
            qWarning().noquote() << "cannot hand" << m_slaveName << "to" << QString::fromLocal8Bit(userBytes)
                                 << ":" << QString::fromLocal8Bit(strerror(errno));
        }
    }

    struct winsize   ws {};
    ws.ws_col = ushort(qBound(1, cols, 1000));
    ws.ws_row = ushort(qBound(1, rows, 1000));

    const pid_t pid = ::fork();
    if (pid < 0) {
        if (error) *error = QStringLiteral("fork: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        return false;
    }

    if (pid == 0) {
        // --- child -------------------------------------------------------
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGHUP, SIG_DFL);
        ::signal(SIGINT, SIG_DFL);
        ::signal(SIGQUIT, SIG_DFL);
        ::signal(SIGTERM, SIG_DFL);
        ::signal(SIGCHLD, SIG_DFL);

        if (::setsid() < 0)
            ::_exit(127);

        const int slaveFd = ::open(slaveBytes.constData(), O_RDWR);
        if (slaveFd < 0)
            ::_exit(127);
        ::ioctl(slaveFd, TIOCSCTTY, 0);
        ::ioctl(slaveFd, TIOCSWINSZ, &ws);

        if (::dup2(slaveFd, STDIN_FILENO) < 0 || ::dup2(slaveFd, STDOUT_FILENO) < 0
            || ::dup2(slaveFd, STDERR_FILENO) < 0)
            ::_exit(127);

        // Nothing else of ours - Bluetooth socket included - may leak into
        // the user's shell.
        long maxFd = ::sysconf(_SC_OPEN_MAX);
        if (maxFd < 0 || maxFd > 4096)
            maxFd = 4096;
        for (int fd = STDERR_FILENO + 1; fd < int(maxFd); ++fd)
            ::close(fd);

        // Groups were resolved before fork(): initgroups() would query the
        // name service here, which may deadlock in a child of a threaded
        // process.
        if (::setgroups(size_t(groups.size()), groups.constData()) != 0)
            ::_exit(127);
        if (::setgid(gid) != 0 || ::setuid(uid) != 0)
            ::_exit(127);
        // Paranoia: never run a shell that kept root by accident.
        if (::getuid() != uid || ::geteuid() != uid || (uid != 0 && ::setuid(0) == 0))
            ::_exit(127);

        if (::chdir(home.constData()) != 0) {
            // A missing home is not a reason to refuse the session.
            const int rc = ::chdir("/");
            (void)rc;
        }

        ::execve(shell.constData(), argv, envp.data());
        ::_exit(127);
    }

    // --- parent ----------------------------------------------------------
    m_pid = pid;
    ::fcntl(m_masterFd, F_SETFL, ::fcntl(m_masterFd, F_GETFL, 0) | O_NONBLOCK);

    m_notifier = new QSocketNotifier(m_masterFd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, [this]() { onReadable(); });

    // The master reports EOF when the shell dies, but a shell that leaves a
    // background process holding the pty would not, so also poll.
    m_reaper = new QTimer(this);
    m_reaper->setInterval(1000);
    connect(m_reaper, &QTimer::timeout, this, [this]() { reap(false); });
    m_reaper->start();

    return true;
}

void PtySession::onReadable()
{
    char buffer[8192];
    for (;;) {
        const ssize_t n = ::read(m_masterFd, buffer, sizeof(buffer));
        if (n > 0) {
            emit output(QByteArray(buffer, int(n)));
            // Drained, or flow control just paused us: give the event loop a
            // turn so the socket can actually send what is queued.
            if (n < ssize_t(sizeof(buffer)) || !m_notifier || !m_notifier->isEnabled())
                return;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n < 0 && errno == EINTR)
            continue;
        // 0 or EIO: the slave side is gone.
        if (m_notifier)
            m_notifier->setEnabled(false);
        reap(true);
        return;
    }
}

void PtySession::reap(bool blocking)
{
    if (m_pid <= 0)
        return;

    int         status = 0;
    const pid_t done = ::waitpid(m_pid, &status, blocking ? 0 : WNOHANG);
    if (done != m_pid)
        return;

    m_pid = -1;
    int  code = -1;
    QString reason;
    if (WIFEXITED(status)) {
        code = WEXITSTATUS(status);
        reason = QStringLiteral("shell exited with code %1").arg(code);
    } else if (WIFSIGNALED(status)) {
        code = 128 + WTERMSIG(status);
        reason = QStringLiteral("shell killed by signal %1").arg(WTERMSIG(status));
    }

    // Drain whatever the shell printed on its way out - bounded, because a
    // background job left writing to the pty would otherwise keep this loop
    // (and the whole agent) busy forever.
    if (m_masterFd >= 0) {
        char    buffer[4096];
        ssize_t n;
        int     drained = 0;
        while (drained < 64 * 1024 && (n = ::read(m_masterFd, buffer, sizeof(buffer))) > 0) {
            emit output(QByteArray(buffer, int(n)));
            drained += int(n);
        }
    }

    teardown();
    if (!m_finishedEmitted) {
        m_finishedEmitted = true;
        emit finished(code, reason);
    }
}

void PtySession::write(const QByteArray &bytes)
{
    if (m_masterFd < 0)
        return;
    qint64 written = 0;
    while (written < bytes.size()) {
        const ssize_t n = ::write(m_masterFd, bytes.constData() + written, size_t(bytes.size() - written));
        if (n > 0) {
            written += n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        // The pty buffer is full or gone; dropping input beats blocking the
        // whole agent on a stalled shell.
        break;
    }
}

void PtySession::setOutputPaused(bool paused)
{
    if (m_notifier && m_pid > 0)
        m_notifier->setEnabled(!paused);
}

void PtySession::resize(int cols, int rows)
{
    if (m_masterFd < 0)
        return;
    struct winsize ws {};
    ws.ws_col = ushort(qBound(1, cols, 1000));
    ws.ws_row = ushort(qBound(1, rows, 1000));
    ::ioctl(m_masterFd, TIOCSWINSZ, &ws);
}

void PtySession::requestStop()
{
    if (m_pid <= 0)
        return;
    ::kill(-m_pid, SIGHUP);
    if (!m_killTimer) {
        m_killTimer = new QTimer(this);
        m_killTimer->setSingleShot(true);
        connect(m_killTimer, &QTimer::timeout, this, [this]() {
            if (m_pid > 0) {
                ::kill(-m_pid, SIGKILL);
                reap(true);
            }
        });
    }
    m_killTimer->start(3000);
}

void PtySession::teardown()
{
    if (m_reaper) {
        m_reaper->stop();
        m_reaper->deleteLater();
        m_reaper = nullptr;
    }
    if (m_notifier) {
        m_notifier->setEnabled(false);
        m_notifier->deleteLater();
        m_notifier = nullptr;
    }
    if (m_masterFd >= 0) {
        ::close(m_masterFd);
        m_masterFd = -1;
    }
}
