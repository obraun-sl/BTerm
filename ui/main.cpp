// BTermUI - the desktop side of BTerm: find boxes running BTermAgent over
// Bluetooth, pair, sign in, get a shell.

#include "MainWindow.hpp"

#include <QApplication>
#include <QCommandLineParser>
#include <QIcon>

#include <clocale>

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("BTerm"));
    QCoreApplication::setApplicationName(QStringLiteral("BTerm"));
    QCoreApplication::setApplicationVersion(QStringLiteral(BTERM_VERSION));
    // Compiled in, so the window and the task bar are right whether the app
    // was installed, run from a build directory or run from the AppImage.
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/icons/bterm.png")));

    // wcwidth() decides how wide a glyph is; it needs a UTF-8 locale to get
    // CJK and emoji right.
    std::setlocale(LC_CTYPE, "C.UTF-8");

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Bluetooth terminal client for Linux devices running BTermAgent."));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.process(app);

    MainWindow window;
    window.resize(1100, 700);
    window.show();
    return app.exec();
}
