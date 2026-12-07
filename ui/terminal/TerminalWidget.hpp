#pragma once

// The visible terminal: draws the buffer, turns key and mouse events into the
// bytes a remote shell expects, and handles selection and clipboard.

#include "terminal/Terminal.hpp"

#include <QAbstractScrollArea>
#include <QFont>
#include <QPoint>

class QTimer;

class TerminalWidget : public QAbstractScrollArea
{
    Q_OBJECT

public:
    explicit TerminalWidget(QWidget *parent = nullptr);

    term::Terminal *terminal() { return m_terminal; }

    int  columns() const { return m_columns; }
    int  rows() const { return m_rows; }

    void setTerminalFont(const QFont &font);
    QFont terminalFont() const { return m_font; }
    void  changeFontSize(int delta);

    // Greys the view and stops the cursor blinking when the link is down.
    // While a session is active the terminal also claims every key it can
    // send (Ctrl+D, F5, Alt+letter...) ahead of window shortcuts; only
    // Ctrl+Shift combinations stay with the application.
    void setSessionActive(bool active);
    bool sessionActive() const { return m_sessionActive; }

public slots:
    void copySelectionToClipboard();
    void pasteFromClipboard();
    void clearScreen();
    void resetTerminal();
    void scrollToBottom();

signals:
    void sendData(const QByteArray &bytes);
    void geometryChanged(int columns, int rows);

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    bool event(QEvent *event) override; // Tab and terminal keys reach the shell

private:
    struct Position {
        int line = 0;   // absolute index, scrollback included
        int column = 0;
        bool operator<(const Position &o) const
        {
            return line != o.line ? line < o.line : column < o.column;
        }
        bool operator==(const Position &o) const { return line == o.line && column == o.column; }
    };

    void     recomputeMetrics();
    void     updateGeometryForSize();
    void     updateScrollBar(bool keepAtBottom);
    Position positionAt(const QPoint &viewportPoint) const;
    bool     isSelected(int line, int column) const;
    QString  selectedText() const;
    void     paste(const QByteArray &text);
    bool     reportMouse(QMouseEvent *event, bool release, bool motion);
    void     sendMouseReport(int button, const QPoint &pos, Qt::KeyboardModifiers modifiers,
                             bool release);
    void     selectWordAt(const Position &position);
    void     scheduleRepaint();
    void     onTerminalChanged();
    void     syncSelectionWithBuffer();
    void     clearSelection();

    term::Terminal *m_terminal = nullptr;
    QFont           m_font;
    int             m_cellWidth = 8;
    int             m_cellHeight = 16;
    int             m_baseline = 12;
    int             m_columns = 80;
    int             m_rows = 24;

    QTimer *m_repaintTimer = nullptr;
    QTimer *m_blinkTimer = nullptr;
    bool    m_cursorOn = true;
    bool    m_sessionActive = false;

    bool     m_selecting = false;
    bool     m_hasSelection = false;
    Position m_selectionAnchor;
    Position m_selectionEnd;
    qint64   m_seenDroppedLines = 0; // buffer's droppedLines() at the last sync
};
