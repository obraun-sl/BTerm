// BTermAgent - gives a paired Bluetooth client a login shell on this device.
//
// Runs as root (PAM and the privilege drop into the user's shell need it) and
// is meant to be started by systemd; log lines go to stdout for journald.

#include "agent/AgentApp.hpp"
#include "agent/AgentConfig.hpp"
#include "common/SecureChannel.hpp"

#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDateTime>
#include <QDebug>

#include <QSocketNotifier>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <sys/socket.h>
#include <syslog.h>
#include <unistd.h>

static bool g_verbose = false;
static bool g_useSyslog = false;

// Classic self-pipe: a signal handler may not touch Qt, so it only wakes the
// event loop, which then shuts the agent down through the normal path.
static int g_signalPipe[2] = {-1, -1};

static void forwardSignal(int)
{
    const char token = 1;
    const ssize_t written = ::write(g_signalPipe[0], &token, 1);
    (void)written;
}

static void installSignalHandling(QCoreApplication *app)
{
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, g_signalPipe) != 0)
        return;

    auto *notifier = new QSocketNotifier(g_signalPipe[1], QSocketNotifier::Read, app);
    QObject::connect(notifier, &QSocketNotifier::activated, app, [app]() {
        char token = 0;
        const ssize_t got = ::read(g_signalPipe[1], &token, 1);
        (void)got;
        qInfo().noquote() << "shutting down, closing open sessions";
        app->quit();
    });

    struct sigaction action {};
    action.sa_handler = forwardSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    ::sigaction(SIGTERM, &action, nullptr);
    ::sigaction(SIGINT, &action, nullptr);
    ::signal(SIGPIPE, SIG_IGN); // a client vanishing must not kill the agent
}

// One atomic write(2) per line, straight to the descriptor. Going through
// stdio here is a trap: a single failed write leaves the FILE* error flag set
// and every later log line is silently dropped - which is exactly what
// happened with systemd's journal stream once a session had started.
static void writeAll(int fd, const QByteArray &bytes)
{
    qint64 written = 0;
    while (written < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.constData() + written, size_t(bytes.size() - written));
        if (n > 0) {
            written += n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // The journal socket is full; wait briefly rather than lose the line.
            struct timespec pause { 0, 2 * 1000 * 1000 };
            ::nanosleep(&pause, nullptr);
            continue;
        }
        return; // the descriptor is gone for good
    }
}

static void logHandler(QtMsgType type, const QMessageLogContext &, const QString &message)
{
    if (type == QtDebugMsg && !g_verbose)
        return;

    const char *level = "INFO ";
    bool        toStdErr = false;
    switch (type) {
    case QtDebugMsg:    level = "DEBUG"; break;
    case QtInfoMsg:     level = "INFO "; break;
    case QtWarningMsg:  level = "WARN "; toStdErr = true; break;
    case QtCriticalMsg: level = "ERROR"; toStdErr = true; break;
    case QtFatalMsg:    level = "FATAL"; toStdErr = true; break;
    }

    if (g_useSyslog) {
        // systemd's stdout stream stops recording anything from this process
        // once a session has forked; syslog is what journald expects from a
        // daemon that spawns children anyway.
        int priority = LOG_INFO;
        switch (type) {
        case QtDebugMsg:    priority = LOG_DEBUG; break;
        case QtInfoMsg:     priority = LOG_INFO; break;
        case QtWarningMsg:  priority = LOG_WARNING; break;
        case QtCriticalMsg: priority = LOG_ERR; break;
        case QtFatalMsg:    priority = LOG_CRIT; break;
        }
        ::syslog(priority, "%s", message.toUtf8().constData());
        return;
    }

    QByteArray line = QDateTime::currentDateTime()
                          .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")).toLatin1();
    line += ' ';
    line += level;
    line += ' ';
    line += message.toUtf8();
    line += '\n';

    writeAll(toStdErr ? STDERR_FILENO : STDOUT_FILENO, line);
}

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("BTermAgent"));
    QCoreApplication::setApplicationVersion(QStringLiteral(BTERM_VERSION));
    qInstallMessageHandler(logHandler);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Bluetooth terminal agent: publishes an RFCOMM service and hands a paired "
                       "client a login shell on this machine."));
    parser.addHelpOption();
    parser.addVersionOption();

    const QCommandLineOption nameOption({QStringLiteral("n"), QStringLiteral("name")},
        QStringLiteral("Bluetooth name advertised by this box (default: hostname + adapter tail)."),
        QStringLiteral("alias"));
    const QCommandLineOption userOption({QStringLiteral("u"), QStringLiteral("allow-user")},
        QStringLiteral("Restrict logins to this user. Repeatable. Default: any regular account."),
        QStringLiteral("user"));
    const QCommandLineOption rootOption(QStringLiteral("allow-root"),
        QStringLiteral("Allow logging in as root."));
    const QCommandLineOption unpairedOption(QStringLiteral("allow-unpaired"),
        QStringLiteral("Accept passwords from unpaired clients. Insecure, for lab use only."));
    const QCommandLineOption adapterOption(QStringLiteral("adapter"),
        QStringLiteral("Bluetooth adapter address to use when the box has several."),
        QStringLiteral("address"));
    const QCommandLineOption sessionsOption(QStringLiteral("max-sessions"),
        QStringLiteral("Concurrent sessions allowed (default 4)."), QStringLiteral("n"),
        QStringLiteral("4"));
    const QCommandLineOption pamOption(QStringLiteral("pam-service"),
        QStringLiteral("PAM service name (default bterm)."), QStringLiteral("name"),
        QStringLiteral("bterm"));
    const QCommandLineOption minUidOption(QStringLiteral("min-uid"),
        QStringLiteral("Lowest uid allowed to log in (default 1000)."), QStringLiteral("uid"),
        QStringLiteral("1000"));
    const QCommandLineOption allowDiscoveryOption(QStringLiteral("allow-discovery"),
        QStringLiteral("Leave the adapter alone when another program puts it in discovery. "
                       "The box then becomes unreachable while that lasts."));
    const QCommandLineOption noUploadOption(QStringLiteral("no-upload"),
        QStringLiteral("Refuse file transfers from the client; hand out shells only."));
    const QCommandLineOption hideUsersOption(QStringLiteral("hide-users"),
        QStringLiteral("Do not offer the list of login accounts to paired clients."));
    const QCommandLineOption hostKeyOption(QStringLiteral("host-key"),
        QStringLiteral("Private host key, created on first start (default /var/lib/bterm/host_key)."),
        QStringLiteral("path"), QStringLiteral("/var/lib/bterm/host_key"));
    const QCommandLineOption fingerprintOption(QStringLiteral("fingerprint"),
        QStringLiteral("Print the host key fingerprint clients will be shown, then exit. Creates "
                       "the key if it does not exist yet."));
    const QCommandLineOption nonRootOption(QStringLiteral("allow-nonroot"),
        QStringLiteral("Start without root. Bluetooth works, logging in does not."));
    // No short form: addVersionOption() already owns -v.
    const QCommandLineOption verboseOption(QStringLiteral("verbose"),
        QStringLiteral("Log protocol-level detail."));
    const QCommandLineOption logOption(QStringLiteral("log"),
        QStringLiteral("Where log lines go: auto (syslog unless stdout is a terminal), "
                       "stdout or syslog."),
        QStringLiteral("target"), QStringLiteral("auto"));

    parser.addOptions({nameOption, userOption, rootOption, unpairedOption, adapterOption,
                       sessionsOption, pamOption, minUidOption, nonRootOption, verboseOption,
                       logOption, allowDiscoveryOption, noUploadOption, hideUsersOption,
                       hostKeyOption, fingerprintOption});
    parser.process(app);

    // Answered before anything else: the installer and the user both run it
    // to learn what a client should see on its first connection.
    if (parser.isSet(fingerprintOption)) {
        bterm::HostKey key;
        QString        error;
        bool           created = false;
        const QString  path = parser.value(hostKeyOption);
        const bool     ok = ::geteuid() == 0 ? bterm::HostKey::loadOrCreate(path, &key, &created, &error)
                                             : bterm::HostKey::load(path, &key, &error);
        if (!ok) {
            std::fprintf(stderr, "BTermAgent: %s%s\n", error.toLocal8Bit().constData(),
                         ::geteuid() == 0 ? "" : " (run as root)");
            return 1;
        }
        std::printf("%s\n", key.fingerprint().toLatin1().constData());
        return 0;
    }

    const QString logTarget = parser.value(logOption);
    g_useSyslog = logTarget == QLatin1String("syslog")
               || (logTarget != QLatin1String("stdout") && !::isatty(STDOUT_FILENO));
    if (g_useSyslog)
        ::openlog("BTermAgent", LOG_PID | LOG_NDELAY, LOG_DAEMON);

    AgentConfig config;
    config.alias = parser.value(nameOption);
    config.allowedUsers = parser.values(userOption);
    config.allowRoot = parser.isSet(rootOption);
    config.allowUnpaired = parser.isSet(unpairedOption);
    config.adapterAddress = parser.value(adapterOption);
    config.maxSessions = qMax(1, parser.value(sessionsOption).toInt());
    config.pamService = parser.value(pamOption);
    config.minUid = parser.value(minUidOption).toInt();
    config.keepDiscoveryOff = !parser.isSet(allowDiscoveryOption);
    config.allowUpload = !parser.isSet(noUploadOption);
    config.hideUsers = parser.isSet(hideUsersOption);
    config.hostKeyPath = parser.value(hostKeyOption);
    config.verbose = parser.isSet(verboseOption);
    g_verbose = config.verbose;

    if (::geteuid() != 0) {
        if (!parser.isSet(nonRootOption)) {
            qCritical().noquote()
                << "BTermAgent must run as root: PAM authentication and starting a shell as the "
                   "target user both require it. Use --allow-nonroot to test the Bluetooth side "
                   "only.";
            return 2;
        }
        qWarning().noquote() << "running without root: clients will be able to connect but not log in";
    }

    if (config.allowUnpaired)
        qWarning().noquote() << "--allow-unpaired is set: passwords may cross an unencrypted link";

    installSignalHandling(&app);

    AgentApp agent(config);
    QString error;
    if (!agent.start(&error)) {
        qCritical().noquote() << "startup failed:" << error;
        return 1;
    }

    return app.exec();
}
