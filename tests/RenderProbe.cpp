// Paints a fixed sample screen into a PNG. Catches font-metric, colour and
// wide-glyph regressions in TerminalWidget that a text-level test cannot see.
//
//   bterm_render [output.png]

#include "terminal/TerminalWidget.hpp"

#include <QApplication>
#include <QDebug>
#include <QEventLoop>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPixmap>
#include <QWheelEvent>
#include <QScrollBar>
#include <QTimer>

#include <clocale>

// Lets the widget's coalesced repaint timer fire.
static void settle()
{
    QEventLoop loop;
    QTimer::singleShot(60, &loop, &QEventLoop::quit);
    loop.exec();
}

static bool overrideAccepted(TerminalWidget &widget, int key, Qt::KeyboardModifiers modifiers,
                             const QString &text)
{
    QKeyEvent event(QEvent::ShortcutOverride, key, modifiers, text);
    event.ignore(); // Qt sends ShortcutOverride unaccepted
    QCoreApplication::sendEvent(&widget, &event);
    return event.isAccepted();
}

// Widget behaviour a text-level test cannot reach. Returns the failure count.
static int selfChecks()
{
    int failures = 0;
    const auto expect = [&failures](bool ok, const char *what) {
        if (!ok) {
            ++failures;
            qWarning().noquote() << "FAIL:" << what;
        }
    };

    // The alternate screen must show the live screen, not the oldest
    // scrollback lines of the primary one.
    {
        TerminalWidget widget;
        widget.resize(400, 200);
        widget.show();
        QByteArray history;
        for (int i = 0; i < 100; ++i)
            history += "old" + QByteArray::number(i) + "\r\n";
        widget.terminal()->feed(history);
        widget.terminal()->feed("\033[?1049h\033[HALTSCREEN");
        settle();
        const int scrollback = widget.terminal()->buffer().scrollbackLines();
        expect(scrollback > 0, "scrollback present before the alt screen");
        expect(widget.verticalScrollBar()->value() == scrollback,
               "alt screen view starts at the live screen");
        widget.terminal()->feed("\033[?1049l");
        settle();
        expect(widget.verticalScrollBar()->value() == widget.verticalScrollBar()->maximum(),
               "leaving the alt screen returns to the bottom");
    }

    // Terminal keys win over window shortcuts during a session; Ctrl+Shift
    // stays with the application.
    {
        TerminalWidget widget;
        expect(!overrideAccepted(widget, Qt::Key_D, Qt::ControlModifier, QString(QChar(4))),
               "no override without a session");
        widget.setSessionActive(true);
        expect(overrideAccepted(widget, Qt::Key_D, Qt::ControlModifier, QString(QChar(4))),
               "Ctrl+D goes to the shell");
        expect(overrideAccepted(widget, Qt::Key_F5, Qt::NoModifier, QString()),
               "F5 goes to the shell");
        expect(overrideAccepted(widget, Qt::Key_F, Qt::AltModifier, QStringLiteral("f")),
               "Alt+F goes to the shell");
        expect(!overrideAccepted(widget, Qt::Key_C, Qt::ControlModifier | Qt::ShiftModifier,
                                 QStringLiteral("C")),
               "Ctrl+Shift+C stays an application shortcut");
        expect(!overrideAccepted(widget, Qt::Key_Shift, Qt::ShiftModifier, QString()),
               "a bare modifier is not claimed");
    }

    // An application that turned the mouse on gets the wheel as buttons
    // 64/65, and a release names the button that was released.
    {
        TerminalWidget widget;
        widget.resize(400, 200);
        widget.show();
        settle();
        QByteArray sent;
        QObject::connect(&widget, &TerminalWidget::sendData,
                         [&sent](const QByteArray &bytes) { sent += bytes; });
        widget.terminal()->feed("\033[?1000h\033[?1006h");
        QWidget *view = widget.viewport();
        const QPointF at(1, 1);

        const auto wheel = [&](int delta, Qt::KeyboardModifiers modifiers) {
            QWheelEvent event(at, view->mapToGlobal(at.toPoint()), QPoint(), QPoint(0, delta),
                              Qt::NoButton, modifiers, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(view, &event);
        };
        const auto click = [&](QEvent::Type type, Qt::MouseButton button) {
            QMouseEvent event(type, at, view->mapToGlobal(at.toPoint()), button,
                              type == QEvent::MouseButtonPress ? Qt::MouseButtons(button)
                                                               : Qt::MouseButtons(Qt::NoButton),
                              Qt::NoModifier);
            QCoreApplication::sendEvent(view, &event);
        };

        sent.clear();
        wheel(120, Qt::NoModifier);
        expect(sent == "\033[<64;1;1M", "wheel up is reported as button 64");
        sent.clear();
        wheel(-240, Qt::NoModifier);
        expect(sent == "\033[<65;1;1M\033[<65;1;1M", "two wheel notches down, button 65 twice");
        sent.clear();
        wheel(120, Qt::ShiftModifier);
        expect(sent.isEmpty(), "Shift+wheel stays local");

        sent.clear();
        click(QEvent::MouseButtonPress, Qt::RightButton);
        click(QEvent::MouseButtonRelease, Qt::RightButton);
        expect(sent == "\033[<2;1;1M\033[<2;1;1m", "SGR release names the right button");

        widget.terminal()->feed("\033[?1006l");
        sent.clear();
        click(QEvent::MouseButtonPress, Qt::LeftButton);
        click(QEvent::MouseButtonRelease, Qt::LeftButton);
        expect(sent == QByteArray("\033[M !!\033[M#!!"), "legacy press and release");
    }
    return failures;
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    std::setlocale(LC_CTYPE, "C.UTF-8");

    const QString path = argc > 1 ? QString::fromLocal8Bit(argv[1])
                                  : QStringLiteral("bterm_render.png");

    TerminalWidget widget;
    widget.resize(760, 360);
    widget.show();
    widget.setSessionActive(true);

    const QByteArray sample =
        "\033[1;36muser@box\033[0m:\033[1;34m~\033[0m$ ls --color -l\r\n"
        "total 12\r\n"
        "drwxr-xr-x 2 user user 4096 \033[1;34mconfig\033[0m\r\n"
        "-rwxr-xr-x 1 user user 8192 \033[1;32mBTermAgent\033[0m\r\n"
        "-rw-r--r-- 1 user user  120 notes.txt\r\n"
        "\033[1;36muser@box\033[0m:\033[1;34m~\033[0m$ demo\r\n"
        "16 colours: \033[30m0\033[31m1\033[32m2\033[33m3\033[34m4\033[35m5\033[36m6\033[37m7"
        "\033[90m8\033[91m9\033[92mA\033[93mB\033[94mC\033[95mD\033[96mE\033[97mF\033[0m\r\n"
        "256 + truecolour: \033[38;5;208morange\033[0m \033[48;5;22m on green \033[0m "
        "\033[38;2;120;180;255mrgb(120,180,255)\033[0m\r\n"
        "attributes: \033[1mbold\033[0m \033[3mitalic\033[0m \033[4munderline\033[0m "
        "\033[7mreverse\033[0m \033[9mstrike\033[0m \033[2mdim\033[0m\r\n"
        "unicode: caf\xc3\xa9 \xc3\xa0\xc3\xbc\xc3\xb1 \xe6\xbc\xa2\xe5\xad\x97\xe3\x83\x86"
        "\xe3\x82\xb9\xe3\x83\x88 \xce\xbb \xe2\x9c\x93\r\n"
        "box drawing: \033(0lqqqwqqqk\033(B\r\n"
        "             \033(0x\033(B a \033(0x\033(B b \033(0x\033(B\r\n"
        "             \033(0mqqqvqqqj\033(B\r\n"
        "\033[1;36muser@box\033[0m:\033[1;34m~\033[0m$ ";

    widget.terminal()->feed(sample);

    // One event-loop turn so the coalesced repaint and the layout settle.
    QCoreApplication::processEvents();
    const QPixmap shot = widget.grab();
    QCoreApplication::processEvents();

    if (!widget.grab().save(path)) {
        qCritical().noquote() << "cannot write" << path;
        return 1;
    }
    qInfo().noquote() << QStringLiteral("wrote %1 (%2x%3), grid %4x%5")
                             .arg(path).arg(shot.width()).arg(shot.height())
                             .arg(widget.columns()).arg(widget.rows());

    const int failures = selfChecks();
    qInfo().noquote() << QStringLiteral("widget checks: %1 failure(s)").arg(failures);
    return failures == 0 ? 0 : 2;
}
