#pragma once

// Turns the parser's events into screen operations, and owns the terminal
// modes an application can switch (cursor keys, mouse reporting, alternate
// screen, bracketed paste...). The widget reads this; the connection feeds it.

#include "terminal/TerminalBuffer.hpp"
#include "terminal/VtParser.hpp"

#include <QObject>
#include <QString>

namespace term {

class Terminal : public QObject, public VtSink
{
    Q_OBJECT

public:
    explicit Terminal(QObject *parent = nullptr);

    void feed(const QByteArray &bytes);
    void resize(int cols, int rows);
    void reset();

    TerminalBuffer       &buffer() { return m_buffer; }
    const TerminalBuffer &buffer() const { return m_buffer; }

    const Palette &palette() const { return m_palette; }
    void           setPalette(const Palette &palette);

    bool    cursorVisible() const { return m_cursorVisible; }
    bool    applicationCursorKeys() const { return m_applicationCursorKeys; }
    bool    applicationKeypad() const { return m_applicationKeypad; }
    bool    bracketedPaste() const { return m_bracketedPaste; }
    int     mouseMode() const { return m_mouseMode; }      // 0, 1000, 1002 or 1003
    bool    mouseSgrEncoding() const { return m_mouseSgr; }
    bool    alternateScreen() const { return m_buffer.alternateScreen(); }
    QString title() const { return m_title; }

    // What to send for pasted text: control characters stripped (so the
    // clipboard cannot escape bracketed paste or type ^C/^D), line breaks
    // turned into CR, wrapped in ESC[200~ ... ESC[201~ when the application
    // asked for bracketed paste.
    QByteArray pastePayload(const QByteArray &text) const;

signals:
    void changed();
    void bell();
    void titleChanged(const QString &title);
    void respond(const QByteArray &bytes);      // answers the shell expects back
    void outputArrived();                       // scroll the view to the bottom

private:
    // VtSink
    void vtPrint(char32_t ch) override;
    void vtControl(quint8 code) override;
    void vtCsi(char finalByte, const QVector<int> &params, const QByteArray &intermediates,
               char privateMarker) override;
    void vtEsc(char finalByte, const QByteArray &intermediates) override;
    void vtOsc(int command, const QByteArray &data) override;

    void applySgr(const QVector<int> &params);
    void setMode(int mode, bool enabled, bool privateMode);
    void setCursorPosition(int row, int column);
    Cell blankCell() const;
    char32_t mapCharset(char32_t ch) const;

    TerminalBuffer m_buffer;
    VtParser       m_parser;
    Palette        m_palette;

    Cell    m_pen;                 // style applied to the next printed cell
    QString m_title;

    bool m_cursorVisible = true;
    bool m_autoWrap = true;
    bool m_insertMode = false;
    bool m_originMode = false;
    bool m_applicationCursorKeys = false;
    bool m_applicationKeypad = false;
    bool m_bracketedPaste = false;
    int  m_mouseMode = 0;
    bool m_mouseSgr = false;

    // G0/G1 character sets; only DEC line drawing is actually interesting.
    char m_charset[2] = {'B', 'B'};
    int  m_activeCharset = 0;
};

} // namespace term
