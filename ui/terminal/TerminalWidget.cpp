#include "terminal/TerminalWidget.hpp"

#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QFontDatabase>
#include <QKeyEvent>
#include <QMenu>
#include <QPainter>
#include <QScrollBar>
#include <QTimer>
#include <QtMath>

using namespace term;

namespace {

// Key -> escape sequence, following xterm. Cursor and keypad keys change shape
// when the application switches to "application" mode, which is why the
// terminal modes are consulted here.
QByteArray encodeKey(QKeyEvent *event, bool applicationCursorKeys)
{
    const int           key = event->key();
    const Qt::KeyboardModifiers modifiers = event->modifiers();
    const bool          control = modifiers.testFlag(Qt::ControlModifier);
    const bool          alt = modifiers.testFlag(Qt::AltModifier);
    const bool          shift = modifiers.testFlag(Qt::ShiftModifier);

    auto cursorSequence = [applicationCursorKeys](char letter) {
        return QByteArray(applicationCursorKeys ? "\033O" : "\033[").append(letter);
    };

    QByteArray sequence;
    switch (key) {
    case Qt::Key_Up:    sequence = cursorSequence('A'); break;
    case Qt::Key_Down:  sequence = cursorSequence('B'); break;
    case Qt::Key_Right: sequence = cursorSequence('C'); break;
    case Qt::Key_Left:  sequence = cursorSequence('D'); break;
    case Qt::Key_Home:  sequence = cursorSequence('H'); break;
    case Qt::Key_End:   sequence = cursorSequence('F'); break;
    case Qt::Key_Insert:   sequence = "\033[2~"; break;
    case Qt::Key_Delete:   sequence = "\033[3~"; break;
    case Qt::Key_PageUp:   sequence = "\033[5~"; break;
    case Qt::Key_PageDown: sequence = "\033[6~"; break;
    case Qt::Key_F1:  sequence = "\033OP"; break;
    case Qt::Key_F2:  sequence = "\033OQ"; break;
    case Qt::Key_F3:  sequence = "\033OR"; break;
    case Qt::Key_F4:  sequence = "\033OS"; break;
    case Qt::Key_F5:  sequence = "\033[15~"; break;
    case Qt::Key_F6:  sequence = "\033[17~"; break;
    case Qt::Key_F7:  sequence = "\033[18~"; break;
    case Qt::Key_F8:  sequence = "\033[19~"; break;
    case Qt::Key_F9:  sequence = "\033[20~"; break;
    case Qt::Key_F10: sequence = "\033[21~"; break;
    case Qt::Key_F11: sequence = "\033[23~"; break;
    case Qt::Key_F12: sequence = "\033[24~"; break;
    case Qt::Key_Backspace:
        sequence = control ? QByteArray("\010") : QByteArray("\177");
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        sequence = "\r";
        break;
    case Qt::Key_Tab:
        sequence = "\t";
        break;
    case Qt::Key_Backtab:
        sequence = "\033[Z";
        break;
    case Qt::Key_Escape:
        sequence = "\033";
        break;
    default:
        break;
    }

    if (!sequence.isEmpty()) {
        if (alt && !sequence.startsWith('\033'))
            sequence.prepend('\033');
        return sequence;
    }

    if (control) {
        // Ctrl+A..Z and the handful of control characters around them.
        if (key >= Qt::Key_A && key <= Qt::Key_Z)
            sequence = QByteArray(1, char(key - Qt::Key_A + 1));
        else if (key == Qt::Key_Space || key == Qt::Key_At)
            sequence = QByteArray(1, '\0');
        else if (key == Qt::Key_BracketLeft)  sequence = QByteArray(1, 27);
        else if (key == Qt::Key_Backslash)    sequence = QByteArray(1, 28);
        else if (key == Qt::Key_BracketRight) sequence = QByteArray(1, 29);
        else if (key == Qt::Key_AsciiCircum)  sequence = QByteArray(1, 30);
        else if (key == Qt::Key_Underscore || (shift && key == Qt::Key_Minus))
            sequence = QByteArray(1, 31);
        else if (key == Qt::Key_Question)     sequence = QByteArray(1, 127);

        if (!sequence.isEmpty()) {
            if (alt)
                sequence.prepend('\033');
            return sequence;
        }
    }

    const QString text = event->text();
    if (text.isEmpty())
        return {};

    sequence = text.toUtf8();
    if (alt)
        sequence.prepend('\033');
    return sequence;
}

} // namespace

TerminalWidget::TerminalWidget(QWidget *parent) : QAbstractScrollArea(parent)
{
    m_terminal = new Terminal(this);

    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    if (!QFontInfo(font).fixedPitch())
        font = QFont(QStringLiteral("DejaVu Sans Mono"));
    font.setStyleHint(QFont::Monospace, QFont::PreferDefault);
    font.setFixedPitch(true);
    font.setPointSize(11);
    m_font = font;

    viewport()->setCursor(Qt::IBeamCursor);
    viewport()->setAttribute(Qt::WA_OpaquePaintEvent, true);
    setFocusPolicy(Qt::StrongFocus);
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    // Output arrives in bursts; repainting on every frame of a `cat` would
    // spend more time drawing than reading.
    m_repaintTimer = new QTimer(this);
    m_repaintTimer->setSingleShot(true);
    m_repaintTimer->setInterval(16);
    connect(m_repaintTimer, &QTimer::timeout, this, [this]() {
        updateScrollBar(true);
        viewport()->update();
    });

    m_blinkTimer = new QTimer(this);
    m_blinkTimer->setInterval(600);
    connect(m_blinkTimer, &QTimer::timeout, this, [this]() {
        m_cursorOn = !m_cursorOn;
        viewport()->update();
    });

    connect(m_terminal, &Terminal::changed, this, &TerminalWidget::onTerminalChanged);
    connect(m_terminal, &Terminal::respond, this, &TerminalWidget::sendData);
    connect(m_terminal, &Terminal::outputArrived, this, [this]() {
        // Any output resets the blink phase so the cursor is visible where the
        // action is.
        m_cursorOn = true;
    });

    recomputeMetrics();
}

void TerminalWidget::scheduleRepaint()
{
    if (!m_repaintTimer->isActive())
        m_repaintTimer->start();
}

void TerminalWidget::onTerminalChanged()
{
    // Lines trimmed off the top of the scrollback renumber everything below
    // them. A user reading back through the history keeps looking at the
    // same text instead of having it slide away under them.
    const TerminalBuffer &buffer = m_terminal->buffer();
    const qint64 shift = buffer.droppedLines() - m_seenDroppedLines;
    QScrollBar *bar = verticalScrollBar();
    if (shift > 0 && !buffer.alternateScreen() && bar->value() < bar->maximum())
        bar->setValue(int(qMax<qint64>(0, bar->value() - shift)));

    syncSelectionWithBuffer();
    scheduleRepaint();
}

void TerminalWidget::clearSelection()
{
    if (!m_hasSelection && !m_selecting)
        return;
    m_hasSelection = false;
    m_selecting = false;
    viewport()->update();
}

void TerminalWidget::syncSelectionWithBuffer()
{
    // A selection must never come to mean different text from what the user
    // highlighted: the box could otherwise rewrite the cells between the
    // drag and Ctrl+Shift+C. Lines trimmed off the scrollback shift the
    // absolute numbering; any change to a selected line drops the selection.
    TerminalBuffer &buffer = m_terminal->buffer();
    qint64       dirtyFirst = 0;
    qint64       dirtyLast = -1;
    const bool   dirty = buffer.takeDirty(&dirtyFirst, &dirtyLast);
    const qint64 dropped = buffer.droppedLines();
    const qint64 shift = dropped - m_seenDroppedLines;
    m_seenDroppedLines = dropped;

    if (!m_hasSelection && !m_selecting)
        return;

    const qint64 anchor = qint64(m_selectionAnchor.line) - shift;
    const qint64 end = qint64(m_selectionEnd.line) - shift;
    if (anchor < 0 || end < 0) {
        clearSelection(); // fell off the top of the scrollback
        return;
    }
    m_selectionAnchor.line = int(anchor);
    m_selectionEnd.line = int(end);

    if (dirty) {
        const qint64 first = dirtyFirst - dropped;
        const qint64 last = dirtyLast - dropped;
        if (last >= qMin(anchor, end) && first <= qMax(anchor, end))
            clearSelection();
    }
}

void TerminalWidget::setTerminalFont(const QFont &font)
{
    m_font = font;
    m_font.setFixedPitch(true);
    recomputeMetrics();
    updateGeometryForSize();
    viewport()->update();
}

void TerminalWidget::changeFontSize(int delta)
{
    QFont font = m_font;
    font.setPointSize(qBound(6, font.pointSize() + delta, 40));
    setTerminalFont(font);
}

void TerminalWidget::setSessionActive(bool active)
{
    m_sessionActive = active;
    if (active)
        m_blinkTimer->start();
    else
        m_blinkTimer->stop();
    m_cursorOn = true;
    viewport()->update();
}

void TerminalWidget::recomputeMetrics()
{
    const QFontMetricsF metrics(m_font);
    m_cellWidth = qMax(1, qRound(metrics.horizontalAdvance(QLatin1Char('M'))));
    m_cellHeight = qMax(1, qRound(metrics.height()));
    m_baseline = qRound(metrics.ascent());
}

void TerminalWidget::updateGeometryForSize()
{
    const int columns = qMax(1, viewport()->width() / m_cellWidth);
    const int rows = qMax(1, viewport()->height() / m_cellHeight);
    if (columns == m_columns && rows == m_rows)
        return;

    m_columns = columns;
    m_rows = rows;
    m_terminal->resize(columns, rows);
    updateScrollBar(true);
    emit geometryChanged(columns, rows);
}

void TerminalWidget::updateScrollBar(bool keepAtBottom)
{
    QScrollBar *bar = verticalScrollBar();
    const bool  wasAtBottom = bar->value() >= bar->maximum();
    // The alternate screen has no scrollback of its own: pin the view to the
    // live screen, which sits after the primary screen's scrollback lines.
    const int   maximum = m_terminal->buffer().scrollbackLines();
    const int   minimum = m_terminal->alternateScreen() ? maximum : 0;

    bar->setRange(minimum, maximum);
    bar->setPageStep(m_rows);
    bar->setSingleStep(1);
    if (keepAtBottom && wasAtBottom)
        bar->setValue(maximum);
}

void TerminalWidget::scrollToBottom()
{
    verticalScrollBar()->setValue(verticalScrollBar()->maximum());
}

void TerminalWidget::resizeEvent(QResizeEvent *event)
{
    QAbstractScrollArea::resizeEvent(event);
    updateGeometryForSize();
}

// ------------------------------------------------------------- painting ----

void TerminalWidget::paintEvent(QPaintEvent *event)
{
    QPainter painter(viewport());
    const Palette &palette = m_terminal->palette();
    const TerminalBuffer &buffer = m_terminal->buffer();

    painter.fillRect(event->rect(), QColor(palette.background));
    painter.setFont(m_font);

    const int topLine = verticalScrollBar()->value();
    const int firstRow = qMax(0, event->rect().top() / m_cellHeight);
    const int lastRow = qMin(m_rows - 1, event->rect().bottom() / m_cellHeight);

    for (int row = firstRow; row <= lastRow; ++row) {
        const int absolute = topLine + row;
        if (absolute >= buffer.totalLines())
            break;
        const Line &line = buffer.lineAt(absolute);
        const int   y = row * m_cellHeight;

        int column = 0;
        while (column < line.size() && column < m_columns) {
            const Cell &cell = line[column];
            if (cell.flags & Continuation) {
                ++column;
                continue;
            }

            // Collect the longest run sharing a style and selection state.
            const bool selected = isSelected(absolute, column);
            int        end = column + 1;
            const int  cellSpan = (cell.flags & Wide) ? 2 : 1;
            if (cellSpan == 1) {
                while (end < line.size() && end < m_columns
                       && !(line[end].flags & (Wide | Continuation))
                       && line[end].sameStyle(cell)
                       && isSelected(absolute, end) == selected) {
                    ++end;
                }
            }

            bool reverse = cell.flags & Reverse;
            QRgb foreground = resolve(cell.fg, palette, true, cell.flags & Bold);
            QRgb background = resolve(cell.bg, palette, false, false);
            if (reverse)
                std::swap(foreground, background);
            if (selected) {
                background = palette.selection;
                foreground = palette.foreground;
            }
            if (cell.flags & Dim)
                foreground = QColor(foreground).darker(160).rgb();
            if (cell.flags & Hidden)
                foreground = background;

            const int span = (end - column) + (cellSpan == 2 ? 1 : 0);
            const QRect rect(column * m_cellWidth, y, span * m_cellWidth, m_cellHeight);
            if (background != palette.background || selected)
                painter.fillRect(rect, QColor(background));

            QString text;
            bool    asciiOnly = true;
            for (int i = column; i < end; ++i) {
                if (line[i].ch >= 0x80 || line[i].hasMarks())
                    asciiOnly = false;
                appendCellText(text, line[i]);
            }

            if (!text.trimmed().isEmpty() || (cell.flags & (Underline | Strike))) {
                QFont font = m_font;
                if (cell.flags & Bold)
                    font.setBold(true);
                if (cell.flags & Italic)
                    font.setItalic(true);
                painter.setFont(font);
                painter.setPen(QColor(foreground));

                if (asciiOnly && cellSpan == 1) {
                    // Monospace ASCII lines up on its own - one call per run.
                    painter.drawText(QPoint(column * m_cellWidth, y + m_baseline), text);
                } else {
                    // Anything else is placed cell by cell so the grid cannot drift.
                    for (int i = column; i < end; ++i) {
                        const QString glyph = cellText(line[i]);
                        if (glyph.trimmed().isEmpty())
                            continue;
                        // Same baseline as the fast path, so a line mixing
                        // ASCII and CJK does not look staggered.
                        painter.drawText(QPoint(i * m_cellWidth, y + m_baseline), glyph);
                    }
                }

                if (cell.flags & Underline) {
                    const int uy = y + m_baseline + 2;
                    painter.drawLine(rect.left(), uy, rect.right(), uy);
                }
                if (cell.flags & Strike) {
                    const int sy = y + m_baseline - qRound(m_cellHeight * 0.25);
                    painter.drawLine(rect.left(), sy, rect.right(), sy);
                }
            }

            column = end + (cellSpan == 2 ? 1 : 0);
        }
    }

    // --- cursor ---
    const int cursorAbsolute = buffer.scrollbackLines() + buffer.cursorY();
    const int cursorRow = cursorAbsolute - topLine;
    if (m_terminal->cursorVisible() && cursorRow >= 0 && cursorRow < m_rows) {
        const QRect cursorRect(buffer.cursorX() * m_cellWidth, cursorRow * m_cellHeight,
                               m_cellWidth, m_cellHeight);
        if (!hasFocus()) {
            painter.setPen(QColor(palette.cursor));
            painter.drawRect(cursorRect.adjusted(0, 0, -1, -1));
        } else if (m_cursorOn || !m_sessionActive) {
            painter.fillRect(cursorRect, QColor(palette.cursor));
            const Cell &cell = buffer.screenLine(buffer.cursorY()).value(buffer.cursorX());
            if ((cell.ch != U' ' && cell.ch != 0) || cell.hasMarks()) {
                painter.setPen(QColor(palette.background));
                painter.setFont(m_font);
                painter.drawText(QPoint(cursorRect.left(), cursorRect.top() + m_baseline),
                                 cellText(cell));
            }
        }
    }
}

// ---------------------------------------------------------------- input ----

bool TerminalWidget::event(QEvent *event)
{
    // During a session every key the terminal can encode belongs to the
    // remote program: Ctrl+D is EOF, F5 is a key in mc and htop, Alt+F moves
    // a word in readline. Accepting the override stops window shortcuts from
    // swallowing them. Ctrl+Shift combinations stay with the application -
    // that is where its own shortcuts live, Ctrl+Shift+C/V included.
    if (event->type() == QEvent::ShortcutOverride && m_sessionActive) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        const Qt::KeyboardModifiers modifiers = keyEvent->modifiers();
        const bool reserved = modifiers.testFlag(Qt::ControlModifier)
                           && modifiers.testFlag(Qt::ShiftModifier);
        if (!reserved && !encodeKey(keyEvent, m_terminal->applicationCursorKeys()).isEmpty()) {
            keyEvent->accept();
            return true;
        }
    }

    // Tab belongs to the shell, not to focus navigation.
    if (event->type() == QEvent::KeyPress) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        if (keyEvent->key() == Qt::Key_Tab || keyEvent->key() == Qt::Key_Backtab) {
            keyPressEvent(keyEvent);
            return true;
        }
    }
    return QAbstractScrollArea::event(event);
}

void TerminalWidget::keyPressEvent(QKeyEvent *event)
{
    const Qt::KeyboardModifiers modifiers = event->modifiers();

    // Local shortcuts first.
    if (modifiers.testFlag(Qt::ControlModifier) && modifiers.testFlag(Qt::ShiftModifier)) {
        switch (event->key()) {
        case Qt::Key_C: copySelectionToClipboard(); return;
        case Qt::Key_V: pasteFromClipboard(); return;
        default: break;
        }
    }
    if (modifiers.testFlag(Qt::ShiftModifier)) {
        switch (event->key()) {
        case Qt::Key_PageUp:
            verticalScrollBar()->triggerAction(QAbstractSlider::SliderPageStepSub);
            return;
        case Qt::Key_PageDown:
            verticalScrollBar()->triggerAction(QAbstractSlider::SliderPageStepAdd);
            return;
        default: break;
        }
    }

    const QByteArray bytes = encodeKey(event, m_terminal->applicationCursorKeys());
    if (bytes.isEmpty()) {
        QAbstractScrollArea::keyPressEvent(event);
        return;
    }

    scrollToBottom();
    if (m_hasSelection) {
        m_hasSelection = false;
        viewport()->update();
    }
    emit sendData(bytes);
    event->accept();
}

TerminalWidget::Position TerminalWidget::positionAt(const QPoint &point) const
{
    Position position;
    position.line = verticalScrollBar()->value() + qBound(0, point.y() / m_cellHeight, m_rows - 1);
    // Snap to the nearest cell boundary so a drag past the right edge can
    // select the last column; the selection end is exclusive.
    position.column = qBound(0, (point.x() + m_cellWidth / 2) / m_cellWidth, m_columns);
    return position;
}

bool TerminalWidget::isSelected(int line, int column) const
{
    if (!m_hasSelection)
        return false;
    Position start = m_selectionAnchor;
    Position end = m_selectionEnd;
    if (end < start)
        std::swap(start, end);
    const Position here{line, column};
    return !(here < start) && here < end;
}

QString TerminalWidget::selectedText() const
{
    if (!m_hasSelection)
        return {};

    Position start = m_selectionAnchor;
    Position end = m_selectionEnd;
    if (end < start)
        std::swap(start, end);

    const TerminalBuffer &buffer = m_terminal->buffer();
    QString               text;
    for (int lineIndex = start.line; lineIndex <= end.line; ++lineIndex) {
        if (lineIndex >= buffer.totalLines())
            break;
        const Line &line = buffer.lineAt(lineIndex);
        const int   from = lineIndex == start.line ? start.column : 0;
        const int   to = lineIndex == end.line ? qMin(end.column, line.size()) : line.size();

        QString piece;
        for (int i = from; i < to; ++i) {
            if (line[i].flags & Continuation)
                continue;
            appendCellText(piece, line[i]);
        }
        // Trailing blanks are padding, not content.
        while (piece.endsWith(QLatin1Char(' ')))
            piece.chop(1);
        text += piece;
        if (lineIndex != end.line)
            text += QLatin1Char('\n');
    }
    return text;
}

bool TerminalWidget::reportMouse(QMouseEvent *event, bool release, bool motion)
{
    const int mode = m_terminal->mouseMode();
    if (mode == 0 || event->modifiers().testFlag(Qt::ShiftModifier))
        return false; // Shift always gives the user local selection back
    if (motion && mode == 1000)
        return false;
    if (motion && mode == 1002 && event->buttons() == Qt::NoButton)
        return false;

    // The button the event is about: the one pressed or released, or for a
    // motion the one held (3 = none, which is also the legacy "release").
    const Qt::MouseButtons which = event->button() != Qt::NoButton
                                       ? Qt::MouseButtons(event->button())
                                       : event->buttons();
    int button = 3;
    if (which & Qt::LeftButton)
        button = 0;
    else if (which & Qt::MiddleButton)
        button = 1;
    else if (which & Qt::RightButton)
        button = 2;
    if (motion)
        button += 32;

    sendMouseReport(button, event->pos(), event->modifiers(), release);
    return true;
}

void TerminalWidget::sendMouseReport(int button, const QPoint &pos, Qt::KeyboardModifiers modifiers,
                                     bool release)
{
    if (modifiers.testFlag(Qt::AltModifier))
        button += 8;
    if (modifiers.testFlag(Qt::ControlModifier))
        button += 16;

    const int column = qBound(0, pos.x() / m_cellWidth, m_columns - 1) + 1;
    const int row = qBound(0, pos.y() / m_cellHeight, m_rows - 1) + 1;

    QByteArray report;
    if (m_terminal->mouseSgrEncoding()) {
        // SGR names the released button; the legacy encoding cannot.
        report = QByteArray("\033[<") + QByteArray::number(button) + ';'
                 + QByteArray::number(column) + ';' + QByteArray::number(row)
                 + (release ? 'm' : 'M');
    } else {
        const int legacy = release ? ((button & ~3) | 3) : button;
        report = "\033[M";
        report.append(char(32 + qMin(legacy, 223)));
        report.append(char(32 + qMin(column, 223)));
        report.append(char(32 + qMin(row, 223)));
    }
    emit sendData(report);
}

void TerminalWidget::mousePressEvent(QMouseEvent *event)
{
    setFocus();

    if (event->button() == Qt::MiddleButton) {
        // X11 convention: middle click pastes the primary selection.
        const QString text = QApplication::clipboard()->text(QClipboard::Selection);
        if (!text.isEmpty())
            paste(text.toUtf8());
        return;
    }

    if (reportMouse(event, false, false))
        return;

    if (event->button() == Qt::LeftButton) {
        m_selecting = true;
        m_selectionAnchor = positionAt(event->pos());
        m_selectionEnd = m_selectionAnchor;
        m_hasSelection = false;
        viewport()->update();
    }
}

void TerminalWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (!m_selecting) {
        reportMouse(event, false, true);
        return;
    }

    m_selectionEnd = positionAt(event->pos());
    m_hasSelection = !(m_selectionEnd == m_selectionAnchor);

    // Dragging past an edge scrolls the view.
    if (event->pos().y() < 0)
        verticalScrollBar()->setValue(verticalScrollBar()->value() - 1);
    else if (event->pos().y() > viewport()->height())
        verticalScrollBar()->setValue(verticalScrollBar()->value() + 1);

    viewport()->update();
}

void TerminalWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (!m_selecting) {
        reportMouse(event, true, false);
        return;
    }
    m_selecting = false;
    if (m_hasSelection) {
        const QString text = selectedText();
        if (!text.isEmpty())
            QApplication::clipboard()->setText(text, QClipboard::Selection);
    }
}

void TerminalWidget::selectWordAt(const Position &position)
{
    const TerminalBuffer &buffer = m_terminal->buffer();
    if (position.line >= buffer.totalLines())
        return;
    const Line &line = buffer.lineAt(position.line);
    if (position.column >= line.size())
        return;

    auto isWordCharacter = [](char32_t ch) {
        return ch == U'_' || ch == U'-' || ch == U'.' || ch == U'/' || ch == U'~'
            || QChar::isLetterOrNumber(uint(ch));
    };
    if (!isWordCharacter(line[position.column].ch))
        return;

    int start = position.column;
    int end = position.column;
    while (start > 0 && isWordCharacter(line[start - 1].ch))
        --start;
    while (end + 1 < line.size() && isWordCharacter(line[end + 1].ch))
        ++end;

    m_selectionAnchor = {position.line, start};
    m_selectionEnd = {position.line, end + 1};
    m_hasSelection = true;
    QApplication::clipboard()->setText(selectedText(), QClipboard::Selection);
    viewport()->update();
}

void TerminalWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() != Qt::LeftButton)
        return;
    selectWordAt(positionAt(event->pos()));
}

void TerminalWidget::wheelEvent(QWheelEvent *event)
{
    if (event->modifiers().testFlag(Qt::ControlModifier)) {
        changeFontSize(event->angleDelta().y() > 0 ? 1 : -1);
        event->accept();
        return;
    }

    // An application that asked for the mouse gets the wheel too, as buttons
    // 64 (up) and 65 (down): htop, vim with mouse=a, tmux. Shift keeps the
    // wheel local, like it keeps selection local.
    if (m_terminal->mouseMode() != 0 && !event->modifiers().testFlag(Qt::ShiftModifier)) {
        const int delta = event->angleDelta().y();
        if (delta != 0) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
            const QPoint where = event->position().toPoint();
#else
            const QPoint where = event->pos(); // Qt 5.12, the AppImage's
#endif
            const int button = delta > 0 ? 64 : 65;
            const int steps = qBound(1, qAbs(delta) / 120, 10);
            for (int i = 0; i < steps; ++i)
                sendMouseReport(button, where, event->modifiers(), false);
        }
        event->accept();
        return;
    }

    // In the alternate screen there is no scrollback, so the wheel drives the
    // application instead - that is what makes less and man behave.
    if (m_terminal->alternateScreen() && m_terminal->mouseMode() == 0) {
        const int steps = qAbs(event->angleDelta().y()) / 40;
        const QByteArray key = event->angleDelta().y() > 0
                                   ? (m_terminal->applicationCursorKeys() ? "\033OA" : "\033[A")
                                   : (m_terminal->applicationCursorKeys() ? "\033OB" : "\033[B");
        QByteArray bytes;
        for (int i = 0; i < qMax(1, steps); ++i)
            bytes += key;
        emit sendData(bytes);
        event->accept();
        return;
    }

    QAbstractScrollArea::wheelEvent(event);
}

void TerminalWidget::focusInEvent(QFocusEvent *event)
{
    QAbstractScrollArea::focusInEvent(event);
    viewport()->update();
}

void TerminalWidget::focusOutEvent(QFocusEvent *event)
{
    QAbstractScrollArea::focusOutEvent(event);
    viewport()->update();
}

void TerminalWidget::contextMenuEvent(QContextMenuEvent *event)
{
    if (m_terminal->mouseMode() != 0 && !event->modifiers().testFlag(Qt::ShiftModifier))
        return;

    QMenu menu(this);
    QAction *copy = menu.addAction(tr("Copy"));
    copy->setEnabled(m_hasSelection);
    QAction *pasteAction = menu.addAction(tr("Paste"));
    menu.addSeparator();
    QAction *bigger = menu.addAction(tr("Zoom in"));
    QAction *smaller = menu.addAction(tr("Zoom out"));
    menu.addSeparator();
    QAction *clear = menu.addAction(tr("Clear scrollback"));

    QAction *chosen = menu.exec(event->globalPos());
    if (chosen == copy)
        copySelectionToClipboard();
    else if (chosen == pasteAction)
        pasteFromClipboard();
    else if (chosen == bigger)
        changeFontSize(1);
    else if (chosen == smaller)
        changeFontSize(-1);
    else if (chosen == clear)
        clearScreen();
}

void TerminalWidget::copySelectionToClipboard()
{
    const QString text = selectedText();
    if (!text.isEmpty())
        QApplication::clipboard()->setText(text, QClipboard::Clipboard);
}

void TerminalWidget::pasteFromClipboard()
{
    const QString text = QApplication::clipboard()->text(QClipboard::Clipboard);
    if (!text.isEmpty())
        paste(text.toUtf8());
}

void TerminalWidget::paste(const QByteArray &text)
{
    const QByteArray payload = m_terminal->pastePayload(text);
    if (payload.isEmpty())
        return;
    scrollToBottom();
    emit sendData(payload);
}

void TerminalWidget::clearScreen()
{
    m_terminal->buffer().clearScrollback();
    clearSelection();
    syncSelectionWithBuffer(); // catch up with the lines just dropped
    updateScrollBar(true);
    viewport()->update();
}

void TerminalWidget::resetTerminal()
{
    m_terminal->reset();
    m_terminal->resize(m_columns, m_rows);
    m_hasSelection = false;
    updateScrollBar(true);
    viewport()->update();
}
