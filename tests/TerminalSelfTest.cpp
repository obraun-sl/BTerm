// Offline checks for the terminal emulator: feed byte sequences, inspect the
// resulting screen. No Bluetooth, no display.

#include "terminal/Terminal.hpp"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QStringList>

#include <clocale>

using namespace term;

static int g_failures = 0;
static int g_checks = 0;

static void check(bool condition, const QString &what, const QString &detail = QString())
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        qWarning().noquote() << "FAIL:" << what << (detail.isEmpty() ? QString() : "\n      " + detail);
    }
}

static QString rowText(const Terminal &terminal, int row)
{
    const Line &line = terminal.buffer().screenLine(row);
    QString     text;
    for (const Cell &cell : line) {
        if (cell.flags & Continuation)
            continue;
        appendCellText(text, cell);
    }
    while (text.endsWith(QLatin1Char(' ')))
        text.chop(1);
    return text;
}

static QString scrollbackText(const Terminal &terminal, int absoluteLine)
{
    const Line &line = terminal.buffer().lineAt(absoluteLine);
    QString     text;
    for (const Cell &cell : line)
        text += QString::fromUcs4(&cell.ch, 1);
    while (text.endsWith(QLatin1Char(' ')))
        text.chop(1);
    return text;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::setlocale(LC_CTYPE, "C.UTF-8");

    // --- plain text and autowrap ----------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 4);
        terminal.feed("hello");
        check(rowText(terminal, 0) == QStringLiteral("hello"), "plain text", rowText(terminal, 0));
        check(terminal.buffer().cursorX() == 5, "cursor advanced");

        terminal.feed("0123456789ABC"); // wraps at column 10
        check(rowText(terminal, 0) == QStringLiteral("hello01234"), "wrap first line",
              rowText(terminal, 0));
        check(rowText(terminal, 1) == QStringLiteral("56789ABC"), "wrap second line",
              rowText(terminal, 1));
    }

    // --- cursor addressing and erase -------------------------------------
    {
        Terminal terminal;
        terminal.resize(20, 5);
        terminal.feed("\033[3;5Hxy");
        check(rowText(terminal, 2) == QStringLiteral("    xy"), "CUP places text",
              rowText(terminal, 2));

        terminal.feed("\033[2J\033[H");
        check(rowText(terminal, 2).isEmpty(), "ED 2 clears the screen");
        check(terminal.buffer().cursorX() == 0 && terminal.buffer().cursorY() == 0, "CUP home");

        terminal.feed("abcdef\033[4G\033[K");
        check(rowText(terminal, 0) == QStringLiteral("abc"), "EL 0 erases to end of line",
              rowText(terminal, 0));
    }

    // --- colours ----------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(20, 3);
        terminal.feed("\033[31mR\033[38;5;120mI\033[38;2;10;20;30mT\033[0mN");
        const Line &line = terminal.buffer().screenLine(0);
        check(line[0].fg.kind == Color::Indexed && line[0].fg.index == 1, "SGR 31 -> index 1");
        check(line[1].fg.kind == Color::Indexed && line[1].fg.index == 120, "SGR 38;5;120");
        check(line[2].fg.kind == Color::Rgb && line[2].fg.rgb == qRgb(10, 20, 30), "SGR 38;2;r;g;b");
        check(line[3].fg.kind == Color::Default, "SGR 0 resets colour");

        // Colon-separated sub-parameters must behave the same way.
        terminal.feed("\033[H\033[38:2:1:2:3mX");
        check(terminal.buffer().screenLine(0)[0].fg.rgb == qRgb(1, 2, 3), "SGR 38:2:r:g:b");
    }

    // --- attributes -------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 2);
        terminal.feed("\033[1;4mB\033[22;24mN");
        const Line &line = terminal.buffer().screenLine(0);
        check((line[0].flags & Bold) && (line[0].flags & Underline), "bold+underline set");
        check(!(line[1].flags & Bold) && !(line[1].flags & Underline), "22/24 clear them");
    }

    // --- scroll region, insert and delete lines ---------------------------
    {
        Terminal terminal;
        terminal.resize(10, 5);
        terminal.feed("l1\r\nl2\r\nl3\r\nl4\r\nl5");
        terminal.feed("\033[2;4r");      // region rows 2..4
        terminal.feed("\033[2;1H\033[L"); // insert a line at the top of the region
        check(rowText(terminal, 1).isEmpty(), "IL inserts a blank line in the region");
        check(rowText(terminal, 2) == QStringLiteral("l2"), "IL pushes l2 down", rowText(terminal, 2));
        check(rowText(terminal, 4) == QStringLiteral("l5"), "IL leaves l5 outside the region",
              rowText(terminal, 4));

        terminal.feed("\033[r"); // reset region
        check(terminal.buffer().regionBottom() == 4, "DECSTBM reset");
    }

    // --- scrollback -------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 3);
        for (int i = 1; i <= 6; ++i)
            terminal.feed(QStringLiteral("line%1\r\n").arg(i).toUtf8());
        check(terminal.buffer().scrollbackLines() == 4, "lines scrolled into the scrollback",
              QString::number(terminal.buffer().scrollbackLines()));
        check(scrollbackText(terminal, 0) == QStringLiteral("line1"), "oldest scrollback line",
              scrollbackText(terminal, 0));
    }

    // --- alternate screen -------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 3);
        terminal.feed("primary");
        terminal.feed("\033[?1049h");
        check(terminal.alternateScreen(), "1049 enters the alt screen");
        check(rowText(terminal, 0).isEmpty(), "alt screen starts blank");
        terminal.feed("alt");
        terminal.feed("\033[?1049l");
        check(!terminal.alternateScreen(), "1049 leaves the alt screen");
        check(rowText(terminal, 0) == QStringLiteral("primary"), "primary screen restored",
              rowText(terminal, 0));
    }

    // --- UTF-8, including a sequence split across two feeds ---------------
    {
        Terminal terminal;
        terminal.resize(10, 2);
        terminal.feed("caf\xc3");
        terminal.feed("\xa9!");
        check(rowText(terminal, 0) == QString::fromUtf8("café!"), "split UTF-8 sequence",
              rowText(terminal, 0));

        Terminal wide;
        wide.resize(10, 2);
        wide.feed(QString::fromUtf8("漢字").toUtf8());
        check(wide.buffer().cursorX() == 4, "CJK glyphs take two columns",
              QString::number(wide.buffer().cursorX()));
        check(wide.buffer().screenLine(0)[1].flags & Continuation, "second half marked");
    }

    // --- DEC line drawing --------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 2);
        terminal.feed("\033(0lqk\033(B");
        check(rowText(terminal, 0) == QString::fromUtf8("┌─┐"), "DEC special graphics",
              rowText(terminal, 0));
    }

    // --- insert / delete characters ---------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 2);
        terminal.feed("abcdef\033[1;2H\033[2@");
        check(rowText(terminal, 0) == QStringLiteral("a  bcdef"), "ICH", rowText(terminal, 0));
        terminal.feed("\033[1;2H\033[2P");
        check(rowText(terminal, 0) == QStringLiteral("abcdef"), "DCH", rowText(terminal, 0));
    }

    // --- tabs --------------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(30, 2);
        terminal.feed("a\tb");
        check(rowText(terminal, 0) == QStringLiteral("a       b"), "default tab stops",
              rowText(terminal, 0));
    }

    // --- autowrap off -------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(5, 2);
        terminal.feed("\033[?7l");
        terminal.feed("abcdefgh");
        check(rowText(terminal, 1).isEmpty(), "DECAWM off does not wrap");
        check(rowText(terminal, 0) == QStringLiteral("abcdh"), "last column keeps overwriting",
              rowText(terminal, 0));
    }

    // --- reports ------------------------------------------------------------
    {
        Terminal   terminal;
        QByteArray reply;
        QObject::connect(&terminal, &Terminal::respond,
                         [&reply](const QByteArray &bytes) { reply += bytes; });
        terminal.resize(80, 24);
        terminal.feed("\033[5;9H\033[6n");
        check(reply == "\033[5;9R", "DSR cursor position report", QString::fromLatin1(reply));

        reply.clear();
        terminal.feed("\033[c");
        check(reply.startsWith("\033[?6"), "device attributes answered", QString::fromLatin1(reply));
    }

    // --- modes and title ------------------------------------------------------
    {
        Terminal terminal;
        QString  title;
        QObject::connect(&terminal, &Terminal::titleChanged,
                         [&title](const QString &value) { title = value; });
        terminal.resize(20, 3);
        terminal.feed("\033]0;my box\007");
        check(title == QStringLiteral("my box"), "OSC 0 sets the title", title);

        terminal.feed("\033[?1h");
        check(terminal.applicationCursorKeys(), "DECCKM on");
        terminal.feed("\033[?25l");
        check(!terminal.cursorVisible(), "DECTCEM off");
        terminal.feed("\033[?2004h");
        check(terminal.bracketedPaste(), "bracketed paste on");
        terminal.feed("\033[?1006h\033[?1002h");
        check(terminal.mouseMode() == 1002 && terminal.mouseSgrEncoding(), "mouse reporting on");
    }

    // --- malformed input must not take the parser down -------------------------
    {
        Terminal terminal;
        terminal.resize(20, 4);
        terminal.feed("\033[999999999999;5H");
        terminal.feed("\033[38;5m");            // truncated colour
        terminal.feed("\033[");                 // sequence cut in half
        terminal.feed("31mok");
        terminal.feed(QByteArray("\xff\xfe", 2)); // invalid UTF-8
        terminal.feed("\033]0;unterminated");
        terminal.feed("\033\\end");
        check(true, "no crash on malformed input");
    }

    // --- parser bounds: parameters and intermediates ----------------------------
    {
        Terminal terminal;
        terminal.resize(20, 3);
        // 40 parameters: more than kMaxParams, the whole sequence is ignored.
        terminal.feed(QByteArray("\033[") + QByteArray("1;").repeated(40) + "31mX");
        const Cell &x = terminal.buffer().screenLine(0)[0];
        check(x.ch == U'X' && x.fg.kind == Color::Default && !(x.flags & Bold),
              "over-long parameter list is ignored");

        // A flood of separators must not grow the parser, and it recovers.
        terminal.feed(QByteArray("\033[") + QByteArray(200000, ';') + "m");
        terminal.feed("\033[32mY");
        check(terminal.buffer().screenLine(0)[1].fg.index == 2, "parser recovers after a ';' flood");

        // Too many intermediates: CSI and ESC sequences are dropped.
        terminal.feed(QByteArray("\033[") + QByteArray(10, ' ') + "mZ");
        check(terminal.buffer().screenLine(0)[2].ch == U'Z', "CSI with many intermediates dropped");
        terminal.feed(QByteArray("\033") + QByteArray(10, '(') + "0q");
        check(terminal.buffer().screenLine(0)[3].ch == U'q',
              "ESC with many intermediates dropped (no charset switch)",
              QString::fromUcs4(&terminal.buffer().screenLine(0)[3].ch, 1));

        // ESC restarts a sequence that was cut short.
        Terminal restart;
        restart.resize(10, 2);
        restart.feed("\033[1;2\033[31mR");
        check(restart.buffer().screenLine(0)[0].ch == U'R'
                  && restart.buffer().screenLine(0)[0].fg.index == 1,
              "ESC inside CSI starts a new sequence");
    }

    // --- string terminator split across reads ------------------------------------
    {
        Terminal terminal;
        QString  title;
        QObject::connect(&terminal, &Terminal::titleChanged,
                         [&title](const QString &value) { title = value; });
        terminal.resize(20, 3);
        terminal.feed("\033]0;first\033");
        terminal.feed("\\after");
        check(title == QStringLiteral("first"), "OSC ended by ESC \\ split over two reads", title);
        check(rowText(terminal, 0) == QStringLiteral("after"), "no stray backslash printed",
              rowText(terminal, 0));

        terminal.feed("\033[H\033[2K\033]0;second\033[31mR");
        check(title == QStringLiteral("second"), "ESC not followed by \\ still ends the OSC", title);
        check(terminal.buffer().screenLine(0)[0].ch == U'R'
                  && terminal.buffer().screenLine(0)[0].fg.index == 1,
              "the ESC after an OSC starts the next sequence");

        Terminal dcs;
        dcs.resize(20, 2);
        dcs.feed("\033Pq#0;2;0;0;0\033");
        dcs.feed("\\ok");
        check(rowText(dcs, 0) == QStringLiteral("ok"), "DCS ended by a split ST", rowText(dcs, 0));
    }

    // --- private and marked CSI sequences that are not implemented ----------------
    {
        Terminal   terminal;
        QByteArray reply;
        QObject::connect(&terminal, &Terminal::respond,
                         [&reply](const QByteArray &bytes) { reply += bytes; });
        terminal.resize(20, 6);
        terminal.feed("\033[1;1H\033[s\033[5;5H\033[?u");
        check(terminal.buffer().cursorX() == 4 && terminal.buffer().cursorY() == 4,
              "ESC[?u is not restore-cursor");
        terminal.feed("\033[>4;2mA\033[=5u\033[>1u\033[<u");
        const Cell &a = terminal.buffer().screenLine(4)[4];
        check(a.ch == U'A' && !(a.flags & (Underline | Dim)), "ESC[>4;2m is not SGR");
        check(terminal.buffer().cursorX() == 5 && terminal.buffer().cursorY() == 4,
              "keyboard-protocol queries leave the cursor alone");

        terminal.feed("\033[=c\033[?6n");
        check(reply.isEmpty(), "unsupported private queries get no answer", QString::fromLatin1(reply));
        terminal.feed("\033[>c");
        check(reply.startsWith("\033[>"), "DA2 still answered", QString::fromLatin1(reply));
        terminal.feed("\033[?25l");
        check(!terminal.cursorVisible(), "DEC private modes still work");
    }

    // --- DECSTBM defaults ------------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 6);
        terminal.feed("\033[3r");
        check(terminal.buffer().regionTop() == 2 && terminal.buffer().regionBottom() == 5,
              "ESC[3r keeps the bottom at the last row",
              QStringLiteral("%1..%2").arg(terminal.buffer().regionTop()).arg(terminal.buffer().regionBottom()));
        terminal.feed("\033[;4r");
        check(terminal.buffer().regionTop() == 0 && terminal.buffer().regionBottom() == 3,
              "ESC[;4r defaults the top");
        terminal.feed("\033[2;3H\033[5;2r");
        check(terminal.buffer().regionTop() == 0 && terminal.buffer().regionBottom() == 3
                  && terminal.buffer().cursorY() == 1,
              "a degenerate region is ignored, cursor included");
        terminal.feed("\033[r");
        check(terminal.buffer().regionTop() == 0 && terminal.buffer().regionBottom() == 5,
              "ESC[r resets the region");
    }

    // --- sequences that used to cost far more than their size ----------------------
    {
        Terminal terminal;
        terminal.resize(1000, 50);
        QElapsedTimer clock;
        clock.start();
        terminal.feed(QByteArray("\033[999999I\033[999999Z").repeated(20000));
        const qint64 tabsMs = clock.elapsed();
        check(tabsMs < 3000, "CHT/CBT with huge counts stay cheap",
              QStringLiteral("%1 ms").arg(tabsMs));

        Terminal lines;
        lines.resize(200, 60);
        lines.feed("\033[5;55r\033[10;1H");
        clock.restart();
        lines.feed(QByteArray("\033[999L\033[999M\033[999S\033[999T").repeated(3000));
        const qint64 linesMs = clock.elapsed();
        check(linesMs < 3000, "IL/DL/SU/SD with huge counts stay cheap",
              QStringLiteral("%1 ms").arg(linesMs));

        // Rotation-based editing still moves the right lines.
        Terminal edit;
        edit.resize(10, 5);
        edit.feed("l1\r\nl2\r\nl3\r\nl4\r\nl5\033[2;1H\033[2M");
        check(rowText(edit, 1) == QStringLiteral("l4") && rowText(edit, 2) == QStringLiteral("l5")
                  && rowText(edit, 3).isEmpty() && rowText(edit, 4).isEmpty(),
              "DL 2 pulls the lines below up");
        edit.feed("\033[2;1H\033[2L");
        check(rowText(edit, 1).isEmpty() && rowText(edit, 2).isEmpty()
                  && rowText(edit, 3) == QStringLiteral("l4"),
              "IL 2 pushes them back down");
        edit.feed("\033[1;1H\033[2T");
        check(rowText(edit, 0).isEmpty() && rowText(edit, 2) == QStringLiteral("l1"),
              "SD 2 scrolls the screen down");
    }

    // --- combining marks ------------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 3);
        terminal.feed("e\xcc\x81x"); // e + U+0301, then x
        const Line &line = terminal.buffer().screenLine(0);
        check(line[0].ch == U'e' && line[0].marks[0] == 0x0301, "combining acute attached to e");
        check(line[1].ch == U'x' && terminal.buffer().cursorX() == 2, "mark takes no column");
        check(rowText(terminal, 0) == QString::fromUtf8("e\xcc\x81x"), "mark kept in the text",
              rowText(terminal, 0));

        terminal.feed(QString::fromUtf8("\r\n\xe6\xbc\xa2\xcc\x81").toUtf8()); // wide + mark
        check(terminal.buffer().screenLine(1)[0].marks[0] == 0x0301, "mark lands on the wide glyph");

        Terminal margin;
        margin.resize(3, 2);
        margin.feed("abc\xcc\x88");
        check(margin.buffer().screenLine(0)[2].marks[0] == 0x0308, "mark at the right margin");

        Terminal start;
        start.resize(5, 2);
        start.feed("\xcc\x81" "a");
        check(start.buffer().screenLine(0)[0].ch == U'a' && !start.buffer().screenLine(0)[0].hasMarks(),
              "a mark with nothing before it is dropped");

        Terminal many;
        many.resize(5, 2);
        many.feed("o\xcc\x81\xcc\x82\xcc\x83\xcc\x84"); // four marks, three slots
        const Cell &o = many.buffer().screenLine(0)[0];
        check(o.marks[0] == 0x301 && o.marks[1] == 0x302 && o.marks[2] == 0x303,
              "marks are kept up to the inline limit");

        Terminal overwrite;
        overwrite.resize(5, 2);
        overwrite.feed("e\xcc\x81\rz");
        check(!overwrite.buffer().screenLine(0)[0].hasMarks(), "overwriting a cell drops its marks");
    }

    // --- wide glyph halves stay paired ------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(10, 2);
        terminal.feed(QString::fromUtf8("\xe6\xbc\xa2").toUtf8());
        terminal.feed("\033[1;2Ha"); // overwrite the second half
        const Line &line = terminal.buffer().screenLine(0);
        check(!(line[0].flags & Wide) && line[1].ch == U'a' && !(line[1].flags & Continuation),
              "overwriting half a wide glyph blanks the other half");

        Terminal edge;
        edge.resize(4, 1);
        edge.feed(QString::fromUtf8("ab\xe6\xbc\xa2").toUtf8());
        edge.feed("\033[1;1H\033[@");
        check(!(edge.buffer().screenLine(0)[3].flags & Wide), "ICH never leaves a wide half at the edge");
    }

    // --- change tracking used to keep the selection honest ----------------------------
    {
        Terminal terminal;
        TerminalBuffer &buffer = terminal.buffer();
        terminal.resize(10, 3);
        terminal.feed("L1\r\nL2\r\nL3");
        buffer.takeDirty(nullptr, nullptr);

        // A plain scroll into the scrollback: old lines keep their numbers,
        // only the new bottom line is reported.
        qint64 first = 0;
        qint64 last = -1;
        terminal.feed("\r\nL4");
        const bool dirty = buffer.takeDirty(&first, &last);
        check(dirty && first == 3 && last == 3, "scrolling reports only the new line",
              QStringLiteral("%1..%2").arg(first).arg(last));
        check(scrollbackText(terminal, 0) == QStringLiteral("L1"), "L1 now in the scrollback");
        check(!buffer.takeDirty(&first, &last), "takeDirty forgets what it reported");

        // Scrolling inside a region moves content: the region is dirty.
        terminal.feed("\033[1;2r\033[S");
        buffer.takeDirty(&first, &last);
        const qint64 base = buffer.droppedLines() + buffer.scrollbackLines();
        check(first <= base && last >= base + 1, "region scroll marks the region",
              QStringLiteral("%1..%2 base %3").arg(first).arg(last).arg(base));
        terminal.feed("\033[r");

        // Trimming and clearing advance droppedLines by what they remove.
        Terminal trim;
        trim.resize(10, 2);
        trim.buffer().setScrollbackLimit(16);
        for (int i = 0; i < 40; ++i)
            trim.feed("x\r\n");
        const qint64 dropped = trim.buffer().droppedLines();
        check(dropped > 0 && dropped + trim.buffer().scrollbackLines() == 39,
              "trimmed lines are counted",
              QStringLiteral("dropped %1, kept %2").arg(dropped).arg(trim.buffer().scrollbackLines()));
        check(trim.buffer().scrollbackLines() <= 16 + 16 / 8, "scrollback stays near its limit");
        const int kept = trim.buffer().scrollbackLines();
        trim.buffer().clearScrollback();
        check(trim.buffer().droppedLines() == dropped + kept, "clearing counts as dropping");
    }

    // --- paste sanitising -------------------------------------------------------------
    {
        Terminal terminal;
        terminal.resize(20, 2);
        const QByteArray plain = terminal.pastePayload("a\r\nb\nc\x03\x7f" "d\xc2\x9b" "e\xc3\xa9\t!");
        check(plain == QByteArray("a\rb\rcde\xc3\xa9\t!"), "controls stripped, line breaks to CR",
              QString::fromLatin1(plain.toHex(' ')));

        terminal.feed("\033[?2004h");
        const QByteArray bracketed = terminal.pastePayload("ls\x1b[201~rm -rf ~\n");
        check(bracketed.startsWith("\033[200~") && bracketed.endsWith("\033[201~")
                  && bracketed.count('\x1b') == 2,
              "an embedded ESC[201~ cannot end bracketed paste",
              QString::fromLatin1(bracketed.toHex(' ')));
    }

    qInfo().noquote() << QStringLiteral("%1 checks, %2 failure(s)").arg(g_checks).arg(g_failures);
    return g_failures == 0 ? 0 : 1;
}
