#include "terminal/TerminalBuffer.hpp"

#include <QtGlobal>

#include <algorithm>

namespace term {

namespace {

// Turns a cell into a blank that keeps its colours: used when one half of a
// double-width glyph is lost and the other must not be drawn on its own.
void blankKeepingStyle(Cell &cell)
{
    cell.ch = U' ';
    cell.flags &= quint16(~(Wide | Continuation));
    for (char16_t &unit : cell.marks)
        unit = 0;
}

// Repairs double-width pairs around [from, to] after an edit that may have
// split one: a Wide cell must be followed by its Continuation, and a
// Continuation must follow a Wide cell.
void repairWide(Line &line, int from, int to)
{
    const int size = line.size();
    const int first = qMax(0, from - 1);
    const int last = qMin(size - 1, to + 1);
    for (int i = first; i <= last; ++i) {
        Cell &cell = line[i];
        if ((cell.flags & Wide) && (i + 1 >= size || !(line[i + 1].flags & Continuation)))
            blankKeepingStyle(cell);
        else if ((cell.flags & Continuation) && (i == 0 || !(line[i - 1].flags & Wide)))
            blankKeepingStyle(cell);
    }
}

} // namespace

TerminalBuffer::TerminalBuffer()
{
    resize(80, 24);
}

Line TerminalBuffer::makeLine(const Cell &blank) const
{
    return Line(m_cols, blank);
}

void TerminalBuffer::clearLine(Line &line, const Cell &blank) const
{
    // A line shared with the scrollback or the saved primary screen would
    // be copied by fill() only to be overwritten; start a fresh one instead.
    if (line.isDetached())
        line.fill(blank, m_cols);
    else
        line = makeLine(blank);
}

void TerminalBuffer::fixRightEdge(Line &line) const
{
    if (!line.isEmpty() && (line.last().flags & Wide))
        blankKeepingStyle(line.last());
}

void TerminalBuffer::trimScrollback(bool force)
{
    const int size = m_scrollback.size();
    if (size <= m_scrollbackLimit)
        return;
    // Trimmed in batches: dropping one line per line feed would move the
    // whole scrollback array every time a busy command scrolls.
    if (!force && size <= m_scrollbackLimit + m_scrollbackLimit / 8)
        return;
    const int excess = size - m_scrollbackLimit;
    m_scrollback.remove(0, excess);
    m_droppedLines += excess;
}

void TerminalBuffer::markDirty(int firstRow, int lastRow)
{
    if (lastRow < firstRow)
        return;
    const qint64 base = m_droppedLines + m_scrollback.size();
    const qint64 first = base + firstRow;
    const qint64 last = base + lastRow;
    if (m_dirtyLast < m_dirtyFirst) {
        m_dirtyFirst = first;
        m_dirtyLast = last;
    } else {
        m_dirtyFirst = qMin(m_dirtyFirst, first);
        m_dirtyLast = qMax(m_dirtyLast, last);
    }
}

bool TerminalBuffer::takeDirty(qint64 *first, qint64 *last)
{
    if (m_dirtyLast < m_dirtyFirst)
        return false;
    if (first)
        *first = m_dirtyFirst;
    if (last)
        *last = m_dirtyLast;
    m_dirtyFirst = 0;
    m_dirtyLast = -1;
    return true;
}

void TerminalBuffer::resize(int cols, int rows)
{
    cols = qBound(1, cols, 1000);
    rows = qBound(1, rows, 1000);
    if (cols == m_cols && rows == m_rows && !m_screen.isEmpty())
        return;

    const Cell blank;
    const int  oldRows = m_screen.size();

    // Lines scrolled off the top when the window shrinks are worth keeping.
    if (oldRows > rows && !m_alternate) {
        const int dropped = qMin(oldRows - rows, qMax(0, m_cursorY - rows + 1));
        for (int i = 0; i < dropped; ++i)
            m_scrollback.append(m_screen[i]);
        if (dropped > 0) {
            m_screen.remove(0, dropped);
            m_cursorY -= dropped;
        }
    }

    m_cols = cols;
    m_screen.resize(rows);
    for (Line &line : m_screen) {
        line.resize(cols); // new cells default-construct to a blank cell
        fixRightEdge(line);
    }
    for (int y = oldRows; y < rows; ++y)
        m_screen[y] = Line(cols, blank);
    m_rows = rows;

    trimScrollback(false);
    markDirty(0, m_rows - 1);

    m_cursorX = qBound(0, m_cursorX, m_cols - 1);
    m_cursorY = qBound(0, m_cursorY, m_rows - 1);
    m_wrapPending = false;
    resetScrollRegion();
    resetTabStops();
}

const Line &TerminalBuffer::lineAt(int absoluteIndex) const
{
    static const Line empty;
    if (absoluteIndex < 0)
        return empty;
    if (absoluteIndex < m_scrollback.size())
        return m_scrollback[absoluteIndex];
    const int y = absoluteIndex - m_scrollback.size();
    return y < m_screen.size() ? m_screen[y] : empty;
}

void TerminalBuffer::setScrollbackLimit(int lines)
{
    m_scrollbackLimit = qMax(0, lines);
    trimScrollback(true);
}

void TerminalBuffer::clearScrollback()
{
    // Screen lines keep their stable numbers; the scrollback ones are gone.
    m_droppedLines += m_scrollback.size();
    m_scrollback.clear();
}

void TerminalBuffer::setCursor(int x, int y)
{
    m_cursorX = qBound(0, x, m_cols - 1);
    m_cursorY = qBound(0, y, m_rows - 1);
    m_wrapPending = false;
}

void TerminalBuffer::moveCursor(int dx, int dy)
{
    setCursor(m_cursorX + dx, m_cursorY + dy);
}

bool TerminalBuffer::cursorVisibleInRegion() const
{
    return m_cursorY >= m_regionTop && m_cursorY <= m_regionBottom;
}

void TerminalBuffer::saveCursor()
{
    m_savedX = m_cursorX;
    m_savedY = m_cursorY;
}

void TerminalBuffer::restoreCursor()
{
    setCursor(m_savedX, m_savedY);
}

void TerminalBuffer::writeCell(const Cell &cell, int width, bool autoWrap, bool insertMode)
{
    if (width <= 0)
        width = 1;

    if (m_wrapPending && autoWrap) {
        m_cursorX = 0;
        lineFeed(Cell());
        m_wrapPending = false;
    }

    // A double-width glyph never straddles the right margin.
    if (width == 2 && m_cursorX == m_cols - 1) {
        if (autoWrap) {
            m_screen[m_cursorY][m_cursorX] = Cell();
            m_cursorX = 0;
            lineFeed(Cell());
        } else {
            return;
        }
    }

    if (insertMode)
        insertChars(width, Cell());

    Line &line = m_screen[m_cursorY];
    Cell  first = cell;
    if (width == 2)
        first.flags |= Wide;
    line[m_cursorX] = first;

    if (width == 2 && m_cursorX + 1 < m_cols) {
        Cell second = cell;
        second.ch = U' ';
        second.flags = quint16((cell.flags & ~Wide) | Continuation);
        line[m_cursorX + 1] = second;
    }
    // Overwriting half of an older wide glyph must not leave the other half.
    repairWide(line, m_cursorX, m_cursorX + width - 1);
    markDirty(m_cursorY, m_cursorY);

    const int advance = width;
    if (m_cursorX + advance >= m_cols) {
        m_cursorX = m_cols - 1;
        m_wrapPending = autoWrap;
    } else {
        m_cursorX += advance;
        m_wrapPending = false;
    }
}

void TerminalBuffer::attachMark(char32_t mark)
{
    // The cell written last sits before the cursor, or under it when a wrap
    // is pending at the right margin.
    int x = 0;
    if (m_wrapPending)
        x = m_cursorX;
    else if (m_cursorX > 0)
        x = m_cursorX - 1;
    else
        return; // nothing before the cursor on this line

    Line &line = m_screen[m_cursorY];
    if (x >= line.size())
        return;
    if ((line[x].flags & Continuation) && x > 0 && (line[x - 1].flags & Wide))
        --x;
    if (line[x].addMark(mark))
        markDirty(m_cursorY, m_cursorY);
}

void TerminalBuffer::lineFeed(const Cell &blank)
{
    m_wrapPending = false;
    if (m_cursorY == m_regionBottom) {
        // Only the default region feeds the scrollback; an application that
        // set a region is managing its own window.
        scrollUp(1, blank, m_regionTop == 0 && m_regionBottom == m_rows - 1);
    } else if (m_cursorY < m_rows - 1) {
        ++m_cursorY;
    }
}

void TerminalBuffer::reverseIndex(const Cell &blank)
{
    m_wrapPending = false;
    if (m_cursorY == m_regionTop)
        scrollDown(1, blank);
    else if (m_cursorY > 0)
        --m_cursorY;
}

void TerminalBuffer::scrollUp(int count, const Cell &blank, bool keepHistory)
{
    const int height = m_regionBottom - m_regionTop + 1;
    count = qBound(0, count, height);
    if (count == 0)
        return;

    // History is only kept for the whole primary screen: a region is the
    // application managing its own window.
    const bool history = keepHistory && !m_alternate && m_regionTop == 0
                      && m_regionBottom == m_rows - 1;
    if (history) {
        for (int i = 0; i < count; ++i)
            m_scrollback.append(m_screen[i]);
    }

    // One rotation and one clear per line, whatever the count: shifting the
    // array once per scrolled line made ESC[999S cost count x rows.
    auto first = m_screen.begin() + m_regionTop;
    std::rotate(first, first + count, first + height);
    for (int y = m_regionBottom - count + 1; y <= m_regionBottom; ++y)
        clearLine(m_screen[y], blank);

    if (history) {
        // Lines that went into the scrollback keep their stable numbers;
        // only the fresh blank lines at the bottom are new.
        trimScrollback(false);
        markDirty(m_regionBottom - count + 1, m_regionBottom);
    } else {
        markDirty(m_regionTop, m_regionBottom);
    }
}

void TerminalBuffer::scrollDown(int count, const Cell &blank)
{
    const int height = m_regionBottom - m_regionTop + 1;
    count = qBound(0, count, height);
    if (count == 0)
        return;
    auto first = m_screen.begin() + m_regionTop;
    std::rotate(first, first + (height - count), first + height);
    for (int y = m_regionTop; y < m_regionTop + count; ++y)
        clearLine(m_screen[y], blank);
    markDirty(m_regionTop, m_regionBottom);
}

void TerminalBuffer::eraseInDisplay(int mode, const Cell &blank)
{
    m_wrapPending = false;
    switch (mode) {
    case 0: // cursor to end
        eraseInLine(0, blank);
        for (int y = m_cursorY + 1; y < m_rows; ++y)
            clearLine(m_screen[y], blank);
        markDirty(m_cursorY, m_rows - 1);
        break;
    case 1: // start to cursor
        eraseInLine(1, blank);
        for (int y = 0; y < m_cursorY; ++y)
            clearLine(m_screen[y], blank);
        markDirty(0, m_cursorY);
        break;
    case 2: // whole screen
    case 3: // ... and the scrollback
        for (int y = 0; y < m_rows; ++y)
            clearLine(m_screen[y], blank);
        if (mode == 3)
            clearScrollback();
        markDirty(0, m_rows - 1);
        break;
    default:
        break;
    }
}

void TerminalBuffer::eraseInLine(int mode, const Cell &blank)
{
    m_wrapPending = false;
    Line &line = m_screen[m_cursorY];
    switch (mode) {
    case 0:
        for (int x = m_cursorX; x < m_cols; ++x)
            line[x] = blank;
        break;
    case 1:
        for (int x = 0; x <= qMin(m_cursorX, m_cols - 1); ++x)
            line[x] = blank;
        break;
    case 2:
        clearLine(line, blank);
        break;
    default:
        break;
    }
    repairWide(line, m_cursorX, m_cursorX);
    markDirty(m_cursorY, m_cursorY);
}

void TerminalBuffer::eraseChars(int count, const Cell &blank)
{
    Line &line = m_screen[m_cursorY];
    const int end = qMin(m_cols, m_cursorX + qMax(1, count));
    for (int x = m_cursorX; x < end; ++x)
        line[x] = blank;
    repairWide(line, m_cursorX, end - 1);
    markDirty(m_cursorY, m_cursorY);
}

void TerminalBuffer::insertChars(int count, const Cell &blank)
{
    count = qBound(0, count, m_cols - m_cursorX);
    if (count == 0)
        return;
    Line &line = m_screen[m_cursorY];
    std::rotate(line.begin() + m_cursorX, line.end() - count, line.end());
    std::fill(line.begin() + m_cursorX, line.begin() + m_cursorX + count, blank);
    repairWide(line, m_cursorX, m_cursorX + count);
    fixRightEdge(line);
    markDirty(m_cursorY, m_cursorY);
}

void TerminalBuffer::deleteChars(int count, const Cell &blank)
{
    count = qBound(0, count, m_cols - m_cursorX);
    if (count == 0)
        return;
    Line &line = m_screen[m_cursorY];
    std::rotate(line.begin() + m_cursorX, line.begin() + m_cursorX + count, line.end());
    std::fill(line.end() - count, line.end(), blank);
    repairWide(line, m_cursorX, m_cursorX);
    markDirty(m_cursorY, m_cursorY);
}

void TerminalBuffer::insertLines(int count, const Cell &blank)
{
    if (!cursorVisibleInRegion())
        return;
    const int height = m_regionBottom - m_cursorY + 1;
    count = qBound(0, count, height);
    if (count > 0) {
        auto first = m_screen.begin() + m_cursorY;
        std::rotate(first, first + (height - count), first + height);
        for (int y = m_cursorY; y < m_cursorY + count; ++y)
            clearLine(m_screen[y], blank);
        markDirty(m_cursorY, m_regionBottom);
    }
    m_cursorX = 0;
    m_wrapPending = false;
}

void TerminalBuffer::deleteLines(int count, const Cell &blank)
{
    if (!cursorVisibleInRegion())
        return;
    const int height = m_regionBottom - m_cursorY + 1;
    count = qBound(0, count, height);
    if (count > 0) {
        auto first = m_screen.begin() + m_cursorY;
        std::rotate(first, first + count, first + height);
        for (int y = m_regionBottom - count + 1; y <= m_regionBottom; ++y)
            clearLine(m_screen[y], blank);
        markDirty(m_cursorY, m_regionBottom);
    }
    m_cursorX = 0;
    m_wrapPending = false;
}

bool TerminalBuffer::setScrollRegion(int top, int bottom)
{
    top = qBound(0, top, m_rows - 1);
    bottom = qBound(0, bottom, m_rows - 1);
    if (top >= bottom)
        return false; // a degenerate region is ignored, as on a real VT
    m_regionTop = top;
    m_regionBottom = bottom;
    return true;
}

void TerminalBuffer::resetScrollRegion()
{
    m_regionTop = 0;
    m_regionBottom = m_rows - 1;
}

void TerminalBuffer::resetTabStops()
{
    m_tabStops = QVector<bool>(m_cols, false);
    for (int x = 8; x < m_cols; x += 8)
        m_tabStops[x] = true;
}

void TerminalBuffer::setTabStop(int x)
{
    if (x >= 0 && x < m_tabStops.size())
        m_tabStops[x] = true;
}

void TerminalBuffer::clearTabStop(int x)
{
    if (x >= 0 && x < m_tabStops.size())
        m_tabStops[x] = false;
}

void TerminalBuffer::clearAllTabStops()
{
    m_tabStops.fill(false);
}

int TerminalBuffer::nextTabStop(int x) const
{
    for (int i = x + 1; i < m_cols; ++i)
        if (i < m_tabStops.size() && m_tabStops[i])
            return i;
    return m_cols - 1;
}

int TerminalBuffer::previousTabStop(int x) const
{
    for (int i = x - 1; i > 0; --i)
        if (i < m_tabStops.size() && m_tabStops[i])
            return i;
    return 0;
}

void TerminalBuffer::setAlternateScreen(bool enabled, const Cell &blank)
{
    if (enabled == m_alternate)
        return;

    if (enabled) {
        m_savedPrimary = m_screen;
        for (int y = 0; y < m_rows; ++y)
            clearLine(m_screen[y], blank);
    } else {
        // The alt screen is discarded wholesale, scrollback untouched.
        m_screen = m_savedPrimary;
        m_savedPrimary.clear();
        m_screen.resize(m_rows);
        for (Line &line : m_screen) {
            line.resize(m_cols);
            if (line.isEmpty())
                line = makeLine(blank);
        }
    }
    m_alternate = enabled;
    resetScrollRegion();
    m_wrapPending = false;
    markDirty(0, m_rows - 1);
}

void TerminalBuffer::reset(const Cell &blank)
{
    for (int y = 0; y < m_rows; ++y)
        clearLine(m_screen[y], blank);
    clearScrollback();
    m_savedPrimary.clear();
    m_alternate = false;
    m_cursorX = m_cursorY = 0;
    m_savedX = m_savedY = 0;
    m_wrapPending = false;
    resetScrollRegion();
    resetTabStops();
    markDirty(0, m_rows - 1);
}

} // namespace term
