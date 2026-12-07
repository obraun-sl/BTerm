#include "terminal/Terminal.hpp"

#include <QtGlobal>

namespace term {

namespace {

int param(const QVector<int> &params, int index, int fallback)
{
    if (index >= params.size())
        return fallback;
    const int value = params[index];
    return value < 0 ? fallback : value;
}

// DEC special graphics: what turns `mc`, `dialog` and friends into boxes
// instead of a mess of letters.
char32_t decSpecialGraphic(char32_t ch)
{
    switch (ch) {
    case U'`': return U'◆'; case U'a': return U'▒';
    case U'b': return U'␉'; case U'c': return U'␌';
    case U'd': return U'␍'; case U'e': return U'␊';
    case U'f': return U'°'; case U'g': return U'±';
    case U'h': return U'␤'; case U'i': return U'␋';
    case U'j': return U'┘'; case U'k': return U'┐';
    case U'l': return U'┌'; case U'm': return U'└';
    case U'n': return U'┼'; case U'o': return U'⎺';
    case U'p': return U'⎻'; case U'q': return U'─';
    case U'r': return U'⎼'; case U's': return U'⎽';
    case U't': return U'├'; case U'u': return U'┤';
    case U'v': return U'┴'; case U'w': return U'┬';
    case U'x': return U'│'; case U'y': return U'≤';
    case U'z': return U'≥'; case U'{': return U'π';
    case U'|': return U'≠'; case U'}': return U'£';
    case U'~': return U'·';
    default:   return ch;
    }
}

} // namespace

Terminal::Terminal(QObject *parent)
    : QObject(parent), m_parser(this), m_palette(Palette::dark())
{
}

void Terminal::setPalette(const Palette &palette)
{
    m_palette = palette;
    emit changed();
}

void Terminal::feed(const QByteArray &bytes)
{
    m_parser.parse(bytes);
    emit outputArrived();
    emit changed();
}

void Terminal::resize(int cols, int rows)
{
    m_buffer.resize(cols, rows);
    emit changed();
}

void Terminal::reset()
{
    m_pen = Cell();
    m_buffer.reset(Cell());
    m_parser.reset();
    m_cursorVisible = true;
    m_autoWrap = true;
    m_insertMode = false;
    m_originMode = false;
    m_applicationCursorKeys = false;
    m_applicationKeypad = false;
    m_bracketedPaste = false;
    m_mouseMode = 0;
    m_mouseSgr = false;
    m_charset[0] = m_charset[1] = 'B';
    m_activeCharset = 0;
    emit changed();
}

Cell Terminal::blankCell() const
{
    // Erasing fills with the current background ("background colour erase"),
    // which is what makes themed full-screen apps look right.
    Cell blank;
    blank.bg = m_pen.bg;
    return blank;
}

char32_t Terminal::mapCharset(char32_t ch) const
{
    if (m_charset[m_activeCharset] == '0' && ch >= 0x60 && ch <= 0x7E)
        return decSpecialGraphic(ch);
    return ch;
}

void Terminal::vtPrint(char32_t ch)
{
    Cell cell = m_pen;
    cell.ch = mapCharset(ch);

    const int width = characterWidth(cell.ch);
    if (width == 0) {
        // Combining mark: attach it to the previous cell rather than dropping
        // it. C1 code points and DEL are zero-width too, but are not marks.
        if (cell.ch > 0x9F)
            m_buffer.attachMark(cell.ch);
        return;
    }
    m_buffer.writeCell(cell, width, m_autoWrap, m_insertMode);
}

QByteArray Terminal::pastePayload(const QByteArray &text) const
{
    // Clipboard content is untrusted: an embedded ESC[201~ would end
    // bracketed paste early and run the rest as typed commands, and other
    // controls (^C, ^D, ESC sequences) act on the remote line editor. Only
    // tab and line breaks survive; C1 controls (UTF-8 C2 80..C2 9F) go too.
    QByteArray normalised = text;
    normalised.replace("\r\n", "\n");

    QByteArray payload;
    payload.reserve(normalised.size());
    for (int i = 0; i < normalised.size(); ++i) {
        const quint8 byte = quint8(normalised[i]);
        if (byte == '\n' || byte == '\r') {
            payload.append('\r');
            continue;
        }
        if (byte == '\t') {
            payload.append('\t');
            continue;
        }
        if (byte < 0x20 || byte == 0x7F)
            continue;
        if (byte == 0xC2 && i + 1 < normalised.size()) {
            const quint8 next = quint8(normalised[i + 1]);
            if (next >= 0x80 && next <= 0x9F) {
                ++i;
                continue;
            }
        }
        payload.append(char(byte));
    }

    if (m_bracketedPaste)
        payload = QByteArray("\033[200~") + payload + "\033[201~";
    return payload;
}

void Terminal::vtControl(quint8 code)
{
    switch (code) {
    case 0x07: emit bell(); break;
    case 0x08: // BS
        if (m_buffer.cursorX() > 0)
            m_buffer.moveCursor(-1, 0);
        break;
    case 0x09: // HT
        m_buffer.setCursor(m_buffer.nextTabStop(m_buffer.cursorX()), m_buffer.cursorY());
        break;
    case 0x0A: case 0x0B: case 0x0C: // LF, VT, FF
        m_buffer.lineFeed(blankCell());
        break;
    case 0x0D: m_buffer.carriageReturn(); break;
    case 0x0E: m_activeCharset = 1; break; // SO
    case 0x0F: m_activeCharset = 0; break; // SI
    default: break;
    }
}

void Terminal::setCursorPosition(int row, int column)
{
    if (m_originMode) {
        const int top = m_buffer.regionTop();
        const int bottom = m_buffer.regionBottom();
        m_buffer.setCursor(column, qBound(top, top + row, bottom));
    } else {
        m_buffer.setCursor(column, row);
    }
}

void Terminal::vtCsi(char finalByte, const QVector<int> &params, const QByteArray &intermediates,
                     char privateMarker)
{
    const Cell blank = blankCell();
    const bool isPrivate = privateMarker == '?';

    // Intermediates belong to sequences we do not implement (DECSCUSR,
    // " q", is only a cursor shape hint).
    if (!intermediates.isEmpty())
        return;

    // A private marker makes it a different sequence altogether: ESC[?u is a
    // keyboard-protocol query, not "restore cursor", and ESC[>4;2m sets a key
    // modifier option, not underline and dim. Only the private forms that
    // are actually implemented get through.
    if (privateMarker != 0) {
        const bool supported =
            (privateMarker == '?' && (finalByte == 'h' || finalByte == 'l'
                                      || finalByte == 'J' || finalByte == 'K'))
            || (privateMarker == '>' && finalByte == 'c');
        if (!supported)
            return;
    }

    switch (finalByte) {
    case '@': m_buffer.insertChars(param(params, 0, 1), blank); break;
    case 'A': m_buffer.moveCursor(0, -param(params, 0, 1)); break;
    case 'B': m_buffer.moveCursor(0, param(params, 0, 1)); break;
    case 'C': m_buffer.moveCursor(param(params, 0, 1), 0); break;
    case 'D': m_buffer.moveCursor(-param(params, 0, 1), 0); break;
    case 'E': m_buffer.setCursor(0, m_buffer.cursorY() + param(params, 0, 1)); break;
    case 'F': m_buffer.setCursor(0, m_buffer.cursorY() - param(params, 0, 1)); break;
    case 'G': case '`': m_buffer.setCursor(param(params, 0, 1) - 1, m_buffer.cursorY()); break;
    case 'H': case 'f':
        setCursorPosition(param(params, 0, 1) - 1, param(params, 1, 1) - 1);
        break;
    case 'I': { // CHT
        // More stops than columns cannot move the cursor any further, and an
        // uncapped count turns 9 bytes into a million loop turns.
        int x = m_buffer.cursorX();
        for (int i = 0, n = qMin(param(params, 0, 1), m_buffer.cols()); i < n; ++i) {
            const int next = m_buffer.nextTabStop(x);
            if (next == x)
                break; // at the margin already
            x = next;
        }
        m_buffer.setCursor(x, m_buffer.cursorY());
        break;
    }
    case 'J': m_buffer.eraseInDisplay(param(params, 0, 0), blank); break;
    case 'K': m_buffer.eraseInLine(param(params, 0, 0), blank); break;
    case 'L': m_buffer.insertLines(param(params, 0, 1), blank); break;
    case 'M': m_buffer.deleteLines(param(params, 0, 1), blank); break;
    case 'P': m_buffer.deleteChars(param(params, 0, 1), blank); break;
    case 'S': m_buffer.scrollUp(param(params, 0, 1), blank, false); break;
    case 'T': m_buffer.scrollDown(param(params, 0, 1), blank); break;
    case 'X': m_buffer.eraseChars(param(params, 0, 1), blank); break;
    case 'Z': { // CBT
        int x = m_buffer.cursorX();
        for (int i = 0, n = qMin(param(params, 0, 1), m_buffer.cols()); i < n; ++i) {
            const int previous = m_buffer.previousTabStop(x);
            if (previous == x)
                break;
            x = previous;
        }
        m_buffer.setCursor(x, m_buffer.cursorY());
        break;
    }
    case 'a': m_buffer.moveCursor(param(params, 0, 1), 0); break;
    case 'b': break; // REP: repeating the last glyph is rarely used
    case 'd': setCursorPosition(param(params, 0, 1) - 1, m_buffer.cursorX()); break;
    case 'e': m_buffer.moveCursor(0, param(params, 0, 1)); break;
    case 'g':
        if (param(params, 0, 0) == 3)
            m_buffer.clearAllTabStops();
        else
            m_buffer.clearTabStop(m_buffer.cursorX());
        break;
    case 'h': case 'l': {
        const bool enable = finalByte == 'h';
        for (int value : params)
            if (value >= 0)
                setMode(value, enable, isPrivate);
        break;
    }
    case 'm': applySgr(params); break;
    case 'n': // device status report
        if (param(params, 0, 0) == 5) {
            emit respond("\033[0n");
        } else if (param(params, 0, 0) == 6) {
            const int row = m_originMode ? m_buffer.cursorY() - m_buffer.regionTop()
                                         : m_buffer.cursorY();
            emit respond(QByteArray("\033[") + QByteArray::number(row + 1) + ';'
                         + QByteArray::number(m_buffer.cursorX() + 1) + 'R');
        }
        break;
    case 'r': { // DECSTBM; an omitted or zero bound means the screen edge
        const int top = qMax(1, param(params, 0, 1));
        const int bottom = param(params, 1, 0) > 0 ? param(params, 1, 0) : m_buffer.rows();
        // A degenerate region is ignored outright, cursor included, as on a VT.
        if (!m_buffer.setScrollRegion(top - 1, bottom - 1))
            break;
        m_buffer.setCursor(0, m_originMode ? m_buffer.regionTop() : 0);
        break;
    }
    case 's': m_buffer.saveCursor(); break;
    case 'u': m_buffer.restoreCursor(); break;
    case 'c': // device attributes: claim to be a VT220
        emit respond(privateMarker == '>' ? "\033[>0;100;0c" : "\033[?62;1;6c");
        break;
    case 't': // window manipulation; only the size report is meaningful here
        if (param(params, 0, 0) == 18) {
            emit respond(QByteArray("\033[8;") + QByteArray::number(m_buffer.rows()) + ';'
                         + QByteArray::number(m_buffer.cols()) + 't');
        }
        break;
    default:
        break;
    }
}

void Terminal::setMode(int mode, bool enabled, bool privateMode)
{
    if (!privateMode) {
        if (mode == 4)
            m_insertMode = enabled;
        return;
    }

    switch (mode) {
    case 1: m_applicationCursorKeys = enabled; break;
    case 6: // DECOM
        m_originMode = enabled;
        m_buffer.setCursor(0, enabled ? m_buffer.regionTop() : 0);
        break;
    case 7: m_autoWrap = enabled; break;
    case 25: m_cursorVisible = enabled; break;
    case 1000: case 1002: case 1003:
        m_mouseMode = enabled ? mode : 0;
        break;
    case 1005: case 1015: break;           // legacy encodings, not implemented
    case 1006: m_mouseSgr = enabled; break;
    case 1004: break;                       // focus reporting
    case 1047: case 1049:
        if (mode == 1049 && enabled)
            m_buffer.saveCursor();
        m_buffer.setAlternateScreen(enabled, blankCell());
        if (mode == 1049 && !enabled)
            m_buffer.restoreCursor();
        break;
    case 1048:
        if (enabled)
            m_buffer.saveCursor();
        else
            m_buffer.restoreCursor();
        break;
    case 2004: m_bracketedPaste = enabled; break;
    default: break;
    }
}

void Terminal::applySgr(const QVector<int> &params)
{
    if (params.isEmpty()) {
        m_pen = Cell();
        return;
    }

    for (int i = 0; i < params.size(); ++i) {
        const int code = params[i] < 0 ? 0 : params[i];
        switch (code) {
        case 0:  m_pen = Cell(); break;
        case 1:  m_pen.flags |= Bold; break;
        case 2:  m_pen.flags |= Dim; break;
        case 3:  m_pen.flags |= Italic; break;
        case 4:  m_pen.flags |= Underline; break;
        case 5: case 6: m_pen.flags |= Blink; break;
        case 7:  m_pen.flags |= Reverse; break;
        case 8:  m_pen.flags |= Hidden; break;
        case 9:  m_pen.flags |= Strike; break;
        case 21: case 22: m_pen.flags &= ~(Bold | Dim); break;
        case 23: m_pen.flags &= ~Italic; break;
        case 24: m_pen.flags &= ~Underline; break;
        case 25: m_pen.flags &= ~Blink; break;
        case 27: m_pen.flags &= ~Reverse; break;
        case 28: m_pen.flags &= ~Hidden; break;
        case 29: m_pen.flags &= ~Strike; break;
        case 39: m_pen.fg = Color(); break;
        case 49: m_pen.bg = Color(); break;
        case 38: case 48: {
            // 38;5;n (indexed) or 38;2;r;g;b (direct)
            Color     colour;
            const int kind = param(params, i + 1, -1);
            if (kind == 5 && i + 2 < params.size()) {
                colour = Color::indexed(qBound(0, params[i + 2], 255));
                i += 2;
            } else if (kind == 2 && i + 4 < params.size()) {
                colour = Color::direct(qRgb(qBound(0, params[i + 2], 255),
                                            qBound(0, params[i + 3], 255),
                                            qBound(0, params[i + 4], 255)));
                i += 4;
            } else {
                i = params.size(); // malformed: stop rather than misread the rest
                break;
            }
            if (code == 38)
                m_pen.fg = colour;
            else
                m_pen.bg = colour;
            break;
        }
        default:
            if (code >= 30 && code <= 37)
                m_pen.fg = Color::indexed(code - 30);
            else if (code >= 40 && code <= 47)
                m_pen.bg = Color::indexed(code - 40);
            else if (code >= 90 && code <= 97)
                m_pen.fg = Color::indexed(code - 90 + 8);
            else if (code >= 100 && code <= 107)
                m_pen.bg = Color::indexed(code - 100 + 8);
            break;
        }
    }
}

void Terminal::vtEsc(char finalByte, const QByteArray &intermediates)
{
    if (!intermediates.isEmpty()) {
        // Character set selection: ESC ( X for G0, ESC ) X for G1.
        const char target = intermediates[0];
        if (target == '(' || target == ')')
            m_charset[target == '(' ? 0 : 1] = finalByte;
        return;
    }

    switch (finalByte) {
    case '7': m_buffer.saveCursor(); break;
    case '8': m_buffer.restoreCursor(); break;
    case 'D': m_buffer.lineFeed(blankCell()); break;
    case 'E': m_buffer.carriageReturn(); m_buffer.lineFeed(blankCell()); break;
    case 'M': m_buffer.reverseIndex(blankCell()); break;
    case 'H': m_buffer.setTabStop(m_buffer.cursorX()); break;
    case 'c': reset(); break;
    case '=': m_applicationKeypad = true; break;
    case '>': m_applicationKeypad = false; break;
    default: break;
    }
}

void Terminal::vtOsc(int command, const QByteArray &data)
{
    switch (command) {
    case 0: case 1: case 2: {
        const QString title = QString::fromUtf8(data);
        if (title != m_title) {
            m_title = title;
            emit titleChanged(m_title);
        }
        break;
    }
    case 10: case 11:
        // Applications query these to decide whether the theme is dark.
        if (data.startsWith('?')) {
            const QRgb colour = command == 10 ? m_palette.foreground : m_palette.background;
            emit respond(QByteArray("\033]") + QByteArray::number(command)
                         + ";rgb:"
                         + QByteArray::number(qRed(colour), 16).rightJustified(2, '0').repeated(2) + '/'
                         + QByteArray::number(qGreen(colour), 16).rightJustified(2, '0').repeated(2) + '/'
                         + QByteArray::number(qBlue(colour), 16).rightJustified(2, '0').repeated(2)
                         + "\007");
        }
        break;
    default:
        break; // colour palette changes, clipboard, hyperlinks: ignored
    }
}

} // namespace term
