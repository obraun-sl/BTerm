#pragma once

// Screen cell model and colour handling for the terminal emulator.

#include <QRgb>
#include <QString>
#include <QVector>

namespace term {

enum Attr : quint16 {
    NoAttr       = 0,
    Bold         = 1u << 0,
    Dim          = 1u << 1,
    Italic       = 1u << 2,
    Underline    = 1u << 3,
    Blink        = 1u << 4,
    Reverse      = 1u << 5,
    Hidden       = 1u << 6,
    Strike       = 1u << 7,
    Wide         = 1u << 8,  // first half of a double-width glyph
    Continuation = 1u << 9,  // second half; never drawn on its own
};

// SGR colours come in three flavours and the difference matters: "default"
// follows the theme, bright variants of 0-7 depend on the bold attribute.
struct Color {
    enum Kind : quint8 { Default, Indexed, Rgb };

    Kind   kind = Default;
    quint8 index = 0;
    QRgb   rgb = 0;

    static Color indexed(int i) { Color c; c.kind = Indexed; c.index = quint8(i & 0xFF); return c; }
    static Color direct(QRgb v) { Color c; c.kind = Rgb; c.rgb = v; return c; }

    bool operator==(const Color &o) const
    {
        return kind == o.kind
            && (kind != Indexed || index == o.index)
            && (kind != Rgb || rgb == o.rgb);
    }
    bool operator!=(const Color &o) const { return !(*this == o); }
};

// Combining marks (accents, variation selectors...) are stored inline as
// UTF-16 code units, so a non-BMP mark takes two slots. Three units fit in
// the struct's existing alignment padding plus one word: a Cell stays a
// small, trivially copyable value whether or not it carries marks.
constexpr int kMaxMarkUnits = 3;

struct Cell {
    char32_t ch = U' ';
    Color    fg;
    Color    bg;
    quint16  flags = NoAttr;
    char16_t marks[kMaxMarkUnits] = {0, 0, 0}; // 0-terminated unless full

    bool sameStyle(const Cell &o) const
    {
        return flags == o.flags && fg == o.fg && bg == o.bg;
    }
    bool hasMarks() const { return marks[0] != 0; }

    // Appends a zero-width mark; false (mark dropped) when it does not fit.
    bool addMark(char32_t mark);
};

// Every screen and scrollback cell is one of these: keep it small.
static_assert(sizeof(Cell) <= 28, "Cell grew; scrollback memory grows with it");

// Base character plus its combining marks, ready to draw or copy.
QString cellText(const Cell &cell);
void    appendCellText(QString &out, const Cell &cell);

using Line = QVector<Cell>;

struct Palette {
    QRgb foreground   = qRgb(0xD4, 0xD8, 0xDE);
    QRgb background   = qRgb(0x10, 0x14, 0x18);
    QRgb cursor       = qRgb(0x7A, 0xC8, 0xFF);
    QRgb selection    = qRgb(0x2C, 0x4C, 0x6E);
    QRgb ansi[256];

    static Palette dark();
};

// Resolves an SGR colour to a concrete RGB value. Bold promotes the first
// eight indices to their bright counterparts, the way xterm does.
QRgb resolve(const Color &color, const Palette &palette, bool isForeground, bool bold);

} // namespace term
