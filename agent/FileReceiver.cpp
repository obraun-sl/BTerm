#include "agent/FileReceiver.hpp"

#include "agent/UserAccount.hpp"

#include <QFileInfo>
#include <QSocketNotifier>
#include <QTimer>
#include <QVector>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

// A client that ignores the acknowledgements can only get this far ahead
// before we stop believing it is a client.
constexpr int kMaxQueued = 4 * 1024 * 1024;
constexpr int kStatusMax = 8192;

// --- child-side helpers, after fork() -----------------------------------
// Everything here stays on plain POSIX calls and pre-sized buffers: the
// parent has threads (PAM runs on one), so the child may not allocate or
// touch Qt.

// Set once the temporary exists, so the SIGTERM handler can remove it.
char  g_tempPath[PATH_MAX + 32] = {0};

void childSay(int fd, char tag, const char *a, const char *b, const char *c)
{
    char    line[PATH_MAX + 256];
    size_t  used = 0;
    line[used++] = tag;
    line[used++] = ' ';
    for (const char *part : {a, b, c}) {
        if (!part)
            continue;
        const size_t len = ::strlen(part);
        if (used + len + 2 >= sizeof(line))
            break;
        ::memcpy(line + used, part, len);
        used += len;
    }
    line[used++] = '\n';
    ssize_t ignored = ::write(fd, line, used);
    (void)ignored;
}

// detail == nullptr: append ": " and the errno text.
// detail == "":      the message is already complete.
[[noreturn]] void childFail(int fd, const char *what, const char *detail)
{
    char buffer[256];
    if (!detail)
        childSay(fd, 'E', what, ": ", ::strerror_r(errno, buffer, sizeof(buffer)));
    else if (*detail)
        childSay(fd, 'E', what, " ", detail);
    else
        childSay(fd, 'E', what, nullptr, nullptr);
    ::_exit(1);
}

// The parent aborts a transfer - a checksum mismatch, a client that went away
// - by signalling us. Dropping the partial file is the whole job.
extern "C" void childAbortHandler(int)
{
    if (g_tempPath[0])
        ::unlink(g_tempPath);
    ::_exit(1);
}

// rename() that fails with EEXIST instead of replacing the destination.
int renameNoReplace(const char *from, const char *to)
{
#ifdef RENAME_NOREPLACE
    if (::renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE) == 0)
        return 0;
    if (errno != EINVAL && errno != ENOSYS)
        return -1;
#endif
    // Older kernels or filesystems: a hard link is just as atomic.
    if (::link(from, to) == 0) {
        ::unlink(from);
        return 0;
    }
    if (errno == EEXIST)
        return -1;
    if (errno != EPERM && errno != ENOTSUP && errno != EOPNOTSUPP)
        return -1;
    // No hard links either (vfat): the best that can be done.
    if (::access(to, F_OK) == 0) {
        errno = EEXIST;
        return -1;
    }
    return ::rename(from, to);
}

} // namespace

FileReceiver::FileReceiver(QObject *parent) : QObject(parent) {}

FileReceiver::~FileReceiver()
{
    if (m_pid > 0) {
        ::kill(m_pid, SIGTERM); // the writer unlinks its temporary and exits
        closeInput();
        reap(true);
    }
    teardown();
    if (m_statusFd >= 0) {
        ::close(m_statusFd);
        m_statusFd = -1;
    }
}

bool FileReceiver::start(const UserAccount &account, const QString &name,
                         const QString &destination, qint64 size, int mode, bool overwrite,
                         QString *error)
{
    const auto bail = [error](const QString &text) {
        if (error)
            *error = text;
        return false;
    };

    // A name is only ever a file name: no directories, no traversal.
    const QString baseName = QFileInfo(name).fileName();
    if (baseName.isEmpty() || baseName == QLatin1String(".") || baseName == QLatin1String(".."))
        return bail(QStringLiteral("Invalid file name"));
    if (size < 0)
        return bail(QStringLiteral("Invalid file size"));

    const uid_t          uid = account.uid;
    const gid_t          gid = account.gid;
    const QByteArray     home = account.home;
    const QVector<gid_t> groups = account.groups; // resolved before fork()

    // The destination the user typed, made absolute against their home. The
    // child decides whether it names a directory or the file itself.
    QString dest = destination.trimmed();
    if (dest == QLatin1String("~"))
        dest = QString::fromLocal8Bit(home);
    else if (dest.startsWith(QLatin1String("~/")))
        dest = QString::fromLocal8Bit(home) + dest.mid(1);
    else if (dest.isEmpty())
        dest = QString::fromLocal8Bit(home);
    else if (!dest.startsWith(QLatin1Char('/')))
        dest = QString::fromLocal8Bit(home) + QLatin1Char('/') + dest;

    QByteArray baseBytes = dest.toLocal8Bit();
    if (baseBytes.contains('\0'))
        return bail(QStringLiteral("Invalid destination"));
    const bool wantsDirectory = baseBytes.endsWith('/');
    while (baseBytes.size() > 1 && baseBytes.endsWith('/'))
        baseBytes.chop(1);
    QByteArray nameBytes = baseName.toLocal8Bit();
    if (nameBytes.contains('\0'))
        return bail(QStringLiteral("Invalid file name"));
    // Leaves room for the ".bterm-part.XXXXXX" suffix the writer appends.
    if (baseBytes.size() + nameBytes.size() + 32 >= PATH_MAX)
        return bail(QStringLiteral("Destination path is too long"));

    int dataPipe[2] = {-1, -1};
    int statusPipe[2] = {-1, -1};
    // Close-on-exec, so nothing else this daemon forks (a PAM helper, a
    // shell) holds the pipe open and keeps the writer from seeing EOF.
    if (::pipe2(dataPipe, O_CLOEXEC) != 0)
        return bail(QStringLiteral("pipe: %1").arg(QString::fromLocal8Bit(strerror(errno))));
    if (::pipe2(statusPipe, O_CLOEXEC) != 0) {
        const int saved = errno;
        ::close(dataPipe[0]);
        ::close(dataPipe[1]);
        return bail(QStringLiteral("pipe: %1").arg(QString::fromLocal8Bit(strerror(saved))));
    }

    // The client only ever means "executable or not"; anything else (world
    // writable, say) is not a decision a transfer gets to make.
    const mode_t fileMode = (mode & 0111) ? 0755 : 0644;
    m_expected = size;

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        ::close(dataPipe[0]);
        ::close(dataPipe[1]);
        ::close(statusPipe[0]);
        ::close(statusPipe[1]);
        return bail(QStringLiteral("fork: %1").arg(QString::fromLocal8Bit(strerror(saved))));
    }

    if (pid == 0) {
        // --- child: the user's own writer --------------------------------
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGTERM, SIG_DFL);
        ::signal(SIGINT, SIG_DFL);
        ::signal(SIGCHLD, SIG_DFL);
        g_tempPath[0] = '\0';

        const int in = dataPipe[0];
        const int status = statusPipe[1];
        ::close(dataPipe[1]);
        ::close(statusPipe[0]);

        // The Bluetooth socket and every other session's pty stay out of here.
        long maxFd = ::sysconf(_SC_OPEN_MAX);
        if (maxFd < 0 || maxFd > 4096)
            maxFd = 4096;
        for (int fd = 0; fd < int(maxFd); ++fd) {
            if (fd != in && fd != status)
                ::close(fd);
        }

        if (::setgroups(size_t(groups.size()), groups.constData()) != 0)
            childFail(status, "cannot drop privileges", nullptr);
        if (::setgid(gid) != 0 || ::setuid(uid) != 0)
            childFail(status, "cannot drop privileges", nullptr);
        // Paranoia: never write a file with root still on - unless root is
        // the account that signed in (--allow-root).
        if (::getuid() != uid || ::geteuid() != uid || (uid != 0 && ::setuid(0) == 0))
            childFail(status, "cannot drop privileges", "refusing to write as root");

        ::umask(0077);

        char        path[PATH_MAX];
        struct stat info {};
        const bool  baseIsDir = ::stat(baseBytes.constData(), &info) == 0 && S_ISDIR(info.st_mode);
        if (wantsDirectory && !baseIsDir)
            childFail(status, baseBytes.constData(), "is not a directory");
        if (baseIsDir) {
            ::snprintf(path, sizeof(path), "%s/%s", baseBytes.constData(), nameBytes.constData());
        } else {
            ::snprintf(path, sizeof(path), "%s", baseBytes.constData());
        }

        // Early answer, so the user does not send a whole file to learn it
        // exists; the rename below is what actually guarantees it.
        if (!overwrite && ::access(path, F_OK) == 0)
            childFail(status, path, "already exists");

        // SIGTERM is blocked while the temporary is created and recorded, so
        // an abort can never fall between the two and leave it behind.
        sigset_t termSet, previous;
        sigemptyset(&termSet);
        sigaddset(&termSet, SIGTERM);
        sigaddset(&termSet, SIGINT);
        ::sigprocmask(SIG_BLOCK, &termSet, &previous);
        char temp[PATH_MAX + 32];
        ::snprintf(temp, sizeof(temp), "%s.bterm-part.XXXXXX", path);
        // mkstemp: O_CREAT|O_EXCL, mode 0600, unpredictable name - an
        // existing file or symlink of that name is never opened.
        const int out = ::mkstemp(temp);
        if (out >= 0)
            ::snprintf(g_tempPath, sizeof(g_tempPath), "%s", temp);
        ::signal(SIGTERM, childAbortHandler);
        ::signal(SIGINT, childAbortHandler);
        ::sigprocmask(SIG_SETMASK, &previous, nullptr);
        if (out < 0)
            childFail(status, path, nullptr);

        childSay(status, 'P', path, nullptr, nullptr);

        char    buffer[65536];
        int64_t received = 0;
        for (;;) {
            const ssize_t n = ::read(in, buffer, sizeof(buffer));
            if (n == 0)
                break; // sender closed: complete, or aborted
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                ::close(out);
                ::unlink(temp);
                childFail(status, "link broken", nullptr);
            }
            ssize_t written = 0;
            while (written < n) {
                const ssize_t w = ::write(out, buffer + written, size_t(n - written));
                if (w < 0) {
                    if (errno == EINTR)
                        continue;
                    const int saved = errno;
                    ::close(out);
                    ::unlink(temp);
                    errno = saved;
                    childFail(status, path, nullptr);
                }
                written += w;
            }
            received += n;
        }

        if (received != int64_t(size)) {
            ::close(out);
            ::unlink(temp);
            childFail(status, "transfer incomplete", "");
        }
        if (::fchmod(out, fileMode) != 0 || ::fsync(out) != 0 || ::close(out) != 0) {
            ::unlink(temp);
            childFail(status, path, nullptr);
        }
        if ((overwrite ? ::rename(temp, path) : renameNoReplace(temp, path)) != 0) {
            const int saved = errno;
            ::unlink(temp);
            if (saved == EEXIST)
                childFail(status, path, "already exists");
            errno = saved;
            childFail(status, path, nullptr);
        }
        g_tempPath[0] = '\0';

        char count[32];
        ::snprintf(count, sizeof(count), "%lld", static_cast<long long>(received));
        childSay(status, 'O', count, nullptr, nullptr);
        ::_exit(0);
    }

    // --- parent -----------------------------------------------------------
    ::close(dataPipe[0]);
    ::close(statusPipe[1]);
    m_pid = pid;
    m_dataFd = dataPipe[1];
    m_statusFd = statusPipe[0];
    ::fcntl(m_dataFd, F_SETFL, ::fcntl(m_dataFd, F_GETFL, 0) | O_NONBLOCK);
    ::fcntl(m_statusFd, F_SETFL, ::fcntl(m_statusFd, F_GETFL, 0) | O_NONBLOCK);

    m_statusNotifier = new QSocketNotifier(m_statusFd, QSocketNotifier::Read, this);
    connect(m_statusNotifier, &QSocketNotifier::activated, this, [this]() { onStatusReadable(); });

    m_writeNotifier = new QSocketNotifier(m_dataFd, QSocketNotifier::Write, this);
    m_writeNotifier->setEnabled(false);
    connect(m_writeNotifier, &QSocketNotifier::activated, this, [this]() { onWritable(); });

    m_reaper = new QTimer(this);
    m_reaper->setInterval(1000);
    connect(m_reaper, &QTimer::timeout, this, [this]() { reap(false); });
    m_reaper->start();

    return true;
}

void FileReceiver::write(const QByteArray &bytes)
{
    if (m_inputDone || m_dataFd < 0 || bytes.isEmpty())
        return;
    // The writer would happily fill the disk before noticing the size is
    // wrong; stop at the first byte past what was announced.
    if (m_inputBytes + bytes.size() > m_expected) {
        abort(QStringLiteral("The client sent more data than it announced"));
        return;
    }
    m_inputBytes += bytes.size();
    if (m_queue.size() + bytes.size() > kMaxQueued) {
        abort(QStringLiteral("Client sent more data than it was acknowledged for"));
        return;
    }
    m_queue.append(bytes);
    onWritable();
}

void FileReceiver::onWritable()
{
    while (!m_queue.isEmpty() && m_dataFd >= 0) {
        const ssize_t n = ::write(m_dataFd, m_queue.constData(), size_t(m_queue.size()));
        if (n > 0) {
            m_queue.remove(0, int(n));
            m_consumed += n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (m_writeNotifier)
                m_writeNotifier->setEnabled(true);
            emit progress(m_consumed);
            return;
        }
        // EPIPE: the writer gave up; its status line says why.
        m_queue.clear();
        break;
    }

    if (m_writeNotifier)
        m_writeNotifier->setEnabled(false);
    emit progress(m_consumed);

    if (m_inputDone)
        closeInput();
}

void FileReceiver::finishInput()
{
    m_inputDone = true;
    if (m_queue.isEmpty())
        closeInput();
}

void FileReceiver::closeInput()
{
    // closeInput() runs from inside the write notifier's own handler, so the
    // notifier is disabled and dropped later, never deleted underneath Qt.
    if (m_writeNotifier) {
        m_writeNotifier->setEnabled(false);
        m_writeNotifier->deleteLater();
        m_writeNotifier = nullptr;
    }
    if (m_dataFd >= 0) {
        ::close(m_dataFd);
        m_dataFd = -1;
    }
}

void FileReceiver::abort(const QString &reason)
{
    if (m_finishedEmitted)
        return;
    if (m_abortReason.isEmpty())
        m_abortReason = reason;
    m_queue.clear();
    m_inputDone = true;
    // A short EOF is not enough: if the last byte has already gone through,
    // the writer would count a complete file and rename it. Tell it plainly.
    if (m_pid > 0)
        ::kill(m_pid, SIGTERM);
    closeInput();

    if (m_pid > 0 && !m_killTimer) {
        m_killTimer = new QTimer(this);
        m_killTimer->setSingleShot(true);
        connect(m_killTimer, &QTimer::timeout, this, [this]() {
            if (m_pid > 0)
                ::kill(m_pid, SIGKILL);
        });
        m_killTimer->start(3000);
    }
}

void FileReceiver::onStatusReadable()
{
    char buffer[1024];
    for (;;) {
        const ssize_t n = ::read(m_statusFd, buffer, sizeof(buffer));
        if (n > 0) {
            if (m_statusBuffer.size() < kStatusMax)
                m_statusBuffer.append(buffer, int(n));
            int end;
            while ((end = m_statusBuffer.indexOf('\n')) >= 0) {
                handleStatusLine(m_statusBuffer.left(end));
                m_statusBuffer.remove(0, end + 1);
            }
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        // EOF: the writer is gone.
        if (m_statusNotifier)
            m_statusNotifier->setEnabled(false);
        reap(true);
        return;
    }
}

void FileReceiver::handleStatusLine(const QByteArray &line)
{
    if (line.isEmpty())
        return;
    const char       tag = line.at(0);
    const QByteArray body = line.mid(2);

    switch (tag) {
    case 'P':
        m_path = QString::fromLocal8Bit(body);
        m_accepted = true;
        emit accepted(m_path);
        break;
    case 'O':
        m_childSucceeded = true;
        break;
    case 'E':
        if (m_childMessage.isEmpty() && !body.trimmed().isEmpty())
            m_childMessage = QString::fromLocal8Bit(body);
        break;
    default:
        break;
    }
}

void FileReceiver::reap(bool blocking)
{
    if (m_pid <= 0) {
        if (!m_finishedEmitted)
            emitFinished(m_childSucceeded, m_childMessage);
        return;
    }

    int         status = 0;
    const pid_t done = ::waitpid(m_pid, &status, blocking ? 0 : WNOHANG);
    if (done != m_pid)
        return;
    m_pid = -1;

    const bool clean = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    QString    message = m_childMessage;
    if (!clean && message.isEmpty()) {
        message = WIFSIGNALED(status)
                      ? QStringLiteral("The writer was killed by signal %1").arg(WTERMSIG(status))
                      : QStringLiteral("The writer failed");
    }
    emitFinished(clean && m_childSucceeded, message);
}

void FileReceiver::emitFinished(bool ok, const QString &message)
{
    if (m_finishedEmitted)
        return;
    m_finishedEmitted = true;
    teardown();

    QString text = message;
    if (!ok && !m_abortReason.isEmpty())
        text = m_abortReason; // why we stopped beats what the writer noticed
    emit finished(ok, m_path, m_consumed, text);
}

void FileReceiver::teardown()
{
    if (m_reaper)
        m_reaper->stop();
    if (m_killTimer)
        m_killTimer->stop();
    closeInput();
    // Same reason as above, and the fd stays open until this object dies so a
    // disabled-but-not-yet-deleted notifier never points at a recycled one.
    if (m_statusNotifier) {
        m_statusNotifier->setEnabled(false);
        m_statusNotifier->deleteLater();
        m_statusNotifier = nullptr;
    }
}
