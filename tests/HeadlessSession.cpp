// Drives a real BTerm session against a box, using the same connection code
// the UI uses, and prints what the terminal emulator ended up displaying.
//
//   bterm_headless <address> <user> [--trust-new] [--cols N] [--rows N]
//                  [--cmd "shell command"]... [--keys "raw bytes"]...
//                  [--send-file PATH [--dest REMOTE] [--no-overwrite]
//                   [--cancel-after MS]]
//
// The password comes from BTERM_PASSWORD or is asked on the terminal, never
// from the command line, where ps and the shell history would keep it.
// --trust-new accepts the box's host key on first contact (it is printed);
// without it a box seen for the first time is refused.

#include "BTermConnection.hpp"
#include "DeviceScanner.hpp"
#include "FileTransfer.hpp"
#include "terminal/Terminal.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QStringList>
#include <QTextStream>
#include <QTimer>

#include <clocale>
#include <cstdio>
#include <iostream>
#include <string>

#include <termios.h>
#include <unistd.h>

using namespace term;

namespace {

struct Step {
    QByteArray bytes;
    int        waitMs = 1200;
    QString    label;
};

void dumpScreen(const Terminal &terminal, const QString &label)
{
    QTextStream out(stdout);
    const TerminalBuffer &buffer = terminal.buffer();
    const int             width = buffer.cols();

    out << "\n+-- " << label << ' ' << QString(qMax(0, width - label.size() - 5), '-') << "+\n";
    for (int row = 0; row < buffer.rows(); ++row) {
        QString text;
        for (const Cell &cell : buffer.screenLine(row)) {
            if (cell.flags & Continuation)
                continue;
            text += QString::fromUcs4(&cell.ch, 1);
        }
        while (text.endsWith(QLatin1Char(' ')))
            text.chop(1);
        out << '|' << text.leftJustified(width, ' ') << "|\n";
    }
    out << '+' << QString(width, '-') << "+\n";

    // Prove that attributes survived the trip, not just the characters.
    int coloured = 0, bold = 0, wide = 0;
    for (int row = 0; row < buffer.rows(); ++row) {
        for (const Cell &cell : buffer.screenLine(row)) {
            if (cell.fg.kind != Color::Default || cell.bg.kind != Color::Default)
                ++coloured;
            if (cell.flags & Bold)
                ++bold;
            if (cell.flags & Wide)
                ++wide;
        }
    }
    out << QStringLiteral("cells: %1 coloured, %2 bold, %3 double-width | cursor %4,%5 | alt=%6\n")
               .arg(coloured).arg(bold).arg(wide)
               .arg(buffer.cursorX()).arg(buffer.cursorY())
               .arg(terminal.alternateScreen() ? "yes" : "no");
    out.flush();
}

QString readPassword()
{
    const QByteArray fromEnv = qgetenv("BTERM_PASSWORD");
    if (!fromEnv.isEmpty())
        return QString::fromUtf8(fromEnv);

    const bool tty = isatty(STDIN_FILENO);
    termios    saved{};
    if (tty && tcgetattr(STDIN_FILENO, &saved) == 0) {
        std::fprintf(stderr, "Password: ");
        std::fflush(stderr);
        termios quiet = saved;
        quiet.c_lflag &= ~tcflag_t(ECHO);
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
    }
    std::string line;
    std::getline(std::cin, line);
    if (tty) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
        std::fprintf(stderr, "\n");
    }
    return QString::fromStdString(line);
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::setlocale(LC_CTYPE, "C.UTF-8");

    QCoreApplication::setOrganizationName(QStringLiteral("BTerm"));
    QCoreApplication::setApplicationName(QStringLiteral("BTerm"));

    const QStringList args = QCoreApplication::arguments();

    // --scan exercises exactly what the UI's Boxes panel does, without a display.
    if (args.contains(QLatin1String("--scan"))) {
        auto *scanner = new DeviceScanner(&app);
        if (args.contains(QLatin1String("--all")))
            scanner->setProbeAllDeviceTypes(true);
        qInfo().noquote() << "adapter:" << scanner->adapterDescription();
        QObject::connect(scanner, &DeviceScanner::log,
                         [](const QString &text) { qInfo().noquote() << "[scan]" << text; });
        QObject::connect(scanner, &DeviceScanner::phaseChanged,
                         [](const QString &phase, bool) { qInfo().noquote() << "[scan]" << phase; });
        QObject::connect(scanner, &DeviceScanner::finished, [scanner, &app]() {
            QTextStream out(stdout);
            out << "\n" << QStringLiteral("%1  %2  %3  %4\n")
                               .arg(QStringLiteral("address"), -20)
                               .arg(QStringLiteral("name"), -26)
                               .arg(QStringLiteral("status"), -16)
                               .arg(QStringLiteral("rssi"));
            for (const DiscoveredDevice &device : scanner->devices()) {
                static const char *names[] = {"unknown", "probing", "COMPATIBLE",
                                              "no agent", "unreachable"};
                out << QStringLiteral("%1  %2  %3  %4\n")
                           .arg(device.address.toString(), -20)
                           .arg(device.name.isEmpty() ? QStringLiteral("-") : device.name, -26)
                           .arg(QString::fromLatin1(device.skipped
                                    && device.compatibility == DiscoveredDevice::Unknown
                                        ? "skipped" : names[device.compatibility]), -16)
                           .arg(device.rssi != 0 ? QString::number(device.rssi) : QStringLiteral("-"));
            }
            out.flush();
            app.quit();
        });
        scanner->start();
        QTimer::singleShot(180000, &app, [&app]() { app.exit(3); });
        return app.exec();
    }

    if (args.size() < 3 || args[1].startsWith(QLatin1Char('-')) || args[2].startsWith(QLatin1Char('-'))) {
        qCritical().noquote() << "usage: bterm_headless <address> <user> [--trust-new] "
                                 "[--cols N] [--rows N] [--cmd \"...\"]... [--keys \"...\"]...\n"
                                 "password: BTERM_PASSWORD, or asked on the terminal";
        return 2;
    }

    const QString address = args[1];
    const QString user = args[2];
    bool          trustNew = false;
    int           columns = 100;
    int           rows = 30;
    QString       sendFile;
    QString       sendDest = QStringLiteral("~/");
    bool          overwrite = true;
    int           cancelAfterMs = 0;
    QString       preCmd; // runs before the transfer, to exercise interleaving
    QVector<Step> script;

    for (int i = 3; i < args.size(); ++i) {
        if (args[i] == QLatin1String("--trust-new"))
            trustNew = true;
        else if (args[i] == QLatin1String("--cols") && i + 1 < args.size())
            columns = args[++i].toInt();
        else if (args[i] == QLatin1String("--rows") && i + 1 < args.size())
            rows = args[++i].toInt();
        else if (args[i] == QLatin1String("--cmd") && i + 1 < args.size())
            script.append({args[i + 1].toUtf8() + "\r", 1500, args[++i]});
        else if (args[i] == QLatin1String("--keys") && i + 1 < args.size())
            script.append({QByteArray::fromStdString(args[i + 1].toStdString()), 1500,
                           QStringLiteral("keys %1").arg(args[++i])});
        else if (args[i] == QLatin1String("--send-file") && i + 1 < args.size())
            sendFile = args[++i];
        else if (args[i] == QLatin1String("--dest") && i + 1 < args.size())
            sendDest = args[++i];
        else if (args[i] == QLatin1String("--pre-cmd") && i + 1 < args.size())
            preCmd = args[++i];
        else if (args[i] == QLatin1String("--cancel-after") && i + 1 < args.size())
            cancelAfterMs = args[++i].toInt();
        else if (args[i] == QLatin1String("--no-overwrite"))
            overwrite = false;
        else if (args[i] == QLatin1String("--wait") && i + 1 < args.size())
            script.append({QByteArray(), args[++i].toInt(), QStringLiteral("wait")});
    }

    const QString password = readPassword();

    if (script.isEmpty()) {
        script = {
            {"echo \"term=$TERM cols=$COLUMNS rows=$LINES user=$(whoami) tty=$(tty)\"\r", 1500,
             "environment"},
            {"printf '\\033[31mRED\\033[0m \\033[1;32mBOLDGREEN\\033[0m \\033[38;5;208m256\\033[0m "
             "\\033[38;2;80;160;240mTRUE\\033[0m\\n'\r", 1500, "colours"},
            {"uname -m; nproc\r", 1500, "system"},
        };
    }

    auto *terminal = new Terminal(&app);
    terminal->resize(columns, rows);

    auto *connection = new BTermConnection(&app);
    int   step = 0;
    bool  done = false;

    QObject::connect(terminal, &Terminal::respond, connection, &BTermConnection::sendData);
    QObject::connect(connection, &BTermConnection::dataReceived, terminal, &Terminal::feed);
    QObject::connect(connection, &BTermConnection::log,
                     [](const QString &text) { qInfo().noquote() << "[bt]" << text; });
    QObject::connect(connection, &BTermConnection::failed, [&app](const QString &reason) {
        qCritical().noquote() << "[bt] failed:" << reason;
        app.exit(1);
    });
    QObject::connect(connection, &BTermConnection::stateChanged,
                     [](BTermConnection::State, const QString &detail) {
                         qInfo().noquote() << "[bt]" << detail;
                     });
    QObject::connect(connection, &BTermConnection::hostKeyChanged,
                     [](const QString &remembered, const QString &presented) {
                         qCritical().noquote()
                             << "[bt] HOST KEY CHANGED: remembered" << remembered << "presented"
                             << presented;
                     });
    QObject::connect(connection, &BTermConnection::pairingConfirmationRequested,
                     [connection](const QString &code) {
                         qCritical().noquote() << "[bt] declining a pairing confirmation (code"
                                               << code << "): pair from the desktop first";
                         connection->confirmPairing(false);
                     });
    QObject::connect(connection, &BTermConnection::readyToSignIn,
                     [&](const QJsonObject &info) {
                         const QString fingerprint = connection->peerFingerprint();
                         if (info.value(QStringLiteral("first_contact")).toBool()) {
                             if (!trustNew) {
                                 qCritical().noquote()
                                     << "[bt] first contact with this box, host key" << fingerprint
                                     << "\n     compare it with 'sudo BTermAgent --fingerprint' on "
                                        "the box, then run again with --trust-new";
                                 app.exit(6);
                                 return;
                             }
                             qInfo().noquote() << "[bt] trusting new host key" << fingerprint;
                             connection->trustPeerKey();
                         }
                         if (!connection->authenticate(user, password, columns, rows)) {
                             qCritical().noquote() << "[bt] refused to send credentials";
                             app.exit(6);
                         }
                     });
    QObject::connect(connection, &BTermConnection::sessionEnded,
                     [&](int code, const QString &reason) {
                         qInfo().noquote() << "[bt] session ended:" << code << reason;
                         if (!done) {
                             done = true;
                             dumpScreen(*terminal, QStringLiteral("final"));
                             app.quit();
                         }
                     });

    std::function<void()> runNext = [&]() {
        if (step >= script.size()) {
            dumpScreen(*terminal, QStringLiteral("final"));
            done = true;
            connection->sendData("exit\r");
            QTimer::singleShot(1500, &app, &QCoreApplication::quit);
            return;
        }
        const Step current = script[step++];
        if (!current.bytes.isEmpty())
            connection->sendData(current.bytes);
        QTimer::singleShot(current.waitMs, &app, [&, current]() {
            dumpScreen(*terminal, current.label);
            runNext();
        });
    };

    QObject::connect(connection, &BTermConnection::authenticationResult,
                     [&](bool ok, const QString &message, bool) {
                         if (!ok) {
                             qCritical().noquote() << "[bt] sign-in refused:" << message;
                             app.exit(1);
                             return;
                         }
                         qInfo().noquote() << "[bt] signed in";
                         if (!preCmd.isEmpty()) {
                             qInfo().noquote() << "[bt] pre-command:" << preCmd;
                             connection->sendData(preCmd.toUtf8() + "\r");
                         }
                         if (!sendFile.isEmpty()) {
                             qInfo().noquote()
                                 << "[file] upload supported by the agent:"
                                 << (connection->supportsFileUpload() ? "yes" : "no");
                             auto *transfer = new FileTransfer(connection, &app);
                             QObject::connect(transfer, &FileTransfer::accepted,
                                              [](const QString &path) {
                                                  qInfo().noquote() << "[file] accepted ->" << path;
                                              });
                             QObject::connect(transfer, &FileTransfer::progress,
                                              [](qint64 done, qint64 total, double rate) {
                                                  qInfo().noquote()
                                                      << "[file]" << done << "/" << total
                                                      << QStringLiteral("(%1 kB/s)")
                                                             .arg(rate / 1024, 0, 'f', 1);
                                              });
                             QObject::connect(transfer, &FileTransfer::finished,
                                              [&](bool ok, const QString &message) {
                                                  qInfo().noquote()
                                                      << "[file]" << (ok ? "OK" : "FAILED")
                                                      << message;
                                                  if (!ok && cancelAfterMs == 0) {
                                                      app.exit(5);
                                                      return;
                                                  }
                                                  runNext();
                                              });
                             if (cancelAfterMs > 0) {
                                 QTimer::singleShot(cancelAfterMs, transfer, [transfer]() {
                                     qInfo().noquote() << "[file] cancelling on purpose";
                                     transfer->cancel();
                                 });
                             }
                             QString error;
                             if (!transfer->start(sendFile, sendDest, overwrite, &error)) {
                                 qCritical().noquote() << "[file] cannot start:" << error;
                                 app.exit(5);
                             }
                             return;
                         }
                         QTimer::singleShot(1200, &app, [&]() {
                             dumpScreen(*terminal, QStringLiteral("login"));
                             runNext();
                         });
                     });

    // --via-scan mirrors what the UI does: discover the box first and connect
    // with the service record from the scan, so no SDP query is needed.
    if (args.contains(QLatin1String("--via-scan"))) {
        auto *scanner = new DeviceScanner(&app);
        QObject::connect(scanner, &DeviceScanner::phaseChanged,
                         [](const QString &phase, bool) { qInfo().noquote() << "[scan]" << phase; });
        QObject::connect(scanner, &DeviceScanner::finished, [scanner, connection, address, &app]() {
            const int index = scanner->indexOf(QBluetoothAddress(address));
            if (index < 0) {
                qCritical().noquote() << "[scan] box not found";
                app.exit(4);
                return;
            }
            const DiscoveredDevice device = scanner->devices()[index];
            qInfo().noquote() << "[scan] connecting with the discovered record, channel"
                              << device.service.serverChannel();
            connection->start(device.address, device.name, device.service);
        });
        scanner->start();
    } else {
        connection->start(QBluetoothAddress(address), QString(), QBluetoothServiceInfo());
    }

    QTimer::singleShot(sendFile.isEmpty() ? 120000 : 900000, &app, [&app]() {
        qCritical().noquote() << "[bt] timed out";
        app.exit(3);
    });
    return app.exec();
}
