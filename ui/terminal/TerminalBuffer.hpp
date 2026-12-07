#pragma once

// The screen itself: a grid of cells, a scrollback, a cursor and a scrolling
// region. It knows nothing about escape sequences - VtParser and Terminal
// translate those into the calls below.

#include "terminal/TerminalTypes.hpp"

#include <QVector>

namespace term {

class TerminalBuffer
{
public:
    TerminalBuffer();

    void resize(int cols, int rows);
    int  cols() const { return m_cols; }
    int  rows() const { return m_rows; }

    // --- addressing ------------------------------------------------------
    // Absolute index 0 is the oldest scrollback line; the last m_rows entries
    // are the live screen.
    int         totalLines() const { return m_scrollback.size() + m_rows; }
    int         scrollbackLines() const { return m_scrollback.size(); }
    const Line &lineAt(int absoluteIndex) const;
    const Line &screenLine(int y) const { return m_screen[y]; }

    void setScrollbackLimit(int lines);
    void clearScrollback();

    // --- change tracking -------------------------------------------------
    // Lets a view keep a selection honest. Lines are numbered on a "stable"
    // axis that does not move when scrollback is trimmed: stable = absolute
    // index + droppedLines(). droppedLines() only ever grows (trimming,
    // clearing the scrollback, a reset); takeDirty() reports the stable range
    // of lines whose cells changed - or whose content moved - since the last
    // call, then forgets it.
    qint64 droppedLines() const { return m_droppedLines; }
    bool   takeDirty(qint64 *first, qint64 *last);

    // --- cursor ----------------------------------------------------------
    int  cursorX() const { return m_cursorX; }
    int  cursorY() const { return m_cursorY; }
    void setCursor(int x, int y);
    void moveCursor(int dx, int dy);
    bool cursorVisibleInRegion() const;

    void saveCursor();
    void restoreCursor();

    // --- writing ---------------------------------------------------------
    void writeCell(const Cell &cell, int width, bool autoWrap, bool insertMode);
    // Attaches a zero-width combining mark to the cell written last.
    void attachMark(char32_t mark);
    void carriageReturn() { m_cursorX = 0; m_wrapPending = false; }
    void lineFeed(const Cell &blank);
    void reverseIndex(const Cell &blank);

    // --- editing ---------------------------------------------------------
    void eraseInDisplay(int mode, const Cell &blank);
    void eraseInLine(int mode, const Cell &blank);
    void eraseChars(int count, const Cell &blank);
    void insertChars(int count, const Cell &blank);
    void deleteChars(int count, const Cell &blank);
    void insertLines(int count, const Cell &blank);
    void deleteLines(int count, const Cell &blank);
    void scrollUp(int count, const Cell &blank, bool keepHistory);
    void scrollDown(int count, const Cell &blank);

    // --- regions, tabs, screens -----------------------------------------
    bool setScrollRegion(int top, int bottom); // false: degenerate, ignored
    int  regionTop() const { return m_regionTop; }
    int  regionBottom() const { return m_regionBottom; }
    void resetScrollRegion();

    void resetTabStops();
    void setTabStop(int x);
    void clearTabStop(int x);
    void clearAllTabStops();
    int  nextTabStop(int x) const;
    int  previousTabStop(int x) const;

    bool alternateScreen() const { return m_alternate; }
    void setAlternateScreen(bool enabled, const Cell &blank);

    void reset(const Cell &blank);

private:
    Line makeLine(const Cell &blank) const;
    void clearLine(Line &line, const Cell &blank) const;
    void trimScrollback(bool force);
    void markDirty(int firstRow, int lastRow);
    void fixRightEdge(Line &line) const;

    int m_cols = 80;
    int m_rows = 24;

    QVector<Line> m_screen;
    QVector<Line> m_scrollback;
    QVector<Line> m_savedPrimary;   // primary screen while the alt screen is up
    int           m_scrollbackLimit = 5000;

    int  m_cursorX = 0;
    int  m_cursorY = 0;
    bool m_wrapPending = false;     // DEC-style deferred wrap at the margin

    int m_savedX = 0;
    int m_savedY = 0;

    int m_regionTop = 0;
    int m_regionBottom = 23;

    QVector<bool> m_tabStops;
    bool          m_alternate = false;

    qint64 m_droppedLines = 0;
    qint64 m_dirtyFirst = 0;
    qint64 m_dirtyLast = -1;        // empty when last < first
};

} // namespace term
