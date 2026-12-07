#include "terminal/TerminalTypes.hpp"

namespace term {

bool Cell::addMark(char32_t mark)
{
    char16_t units[2];
    int      needed = 1;
    if (mark >= 0x10000) {
        if (mark > 0x10FFFF)
            return false;
        const char32_t v = mark - 0x10000;
        units[0] = char16_t(0xD800 + (v >> 10));
        units[1] = char16_t(0xDC00 + (v & 0x3FF));
        needed = 2;
    } else {
        units[0] = char16_t(mark);
    }

    int used = 0;
    while (used < kMaxMarkUnits && marks[used] != 0)
        ++used;
    if (used + needed > kMaxMarkUnits)
        return false;
    for (int i = 0; i < needed; ++i)
        marks[used + i] = units[i];
    return true;
}

void appendCellText(QString &out, const Cell &cell)
{
    out += QString::fromUcs4(&cell.ch, 1);
    for (int i = 0; i < kMaxMarkUnits && cell.marks[i] != 0; ++i)
        out += QChar(ushort(cell.marks[i]));
}

QString cellText(const Cell &cell)
{
    QString text;
    appendCellText(text, cell);
    return text;
}

Palette Palette::dark()
{
    Palette p;

    // The usual 16, picked for legibility on a near-black background.
    static const QRgb base[16] = {
        qRgb(0x1C, 0x21, 0x27), qRgb(0xE0, 0x5A, 0x5A), qRgb(0x6F, 0xC2, 0x76), qRgb(0xD6, 0xA9, 0x4A),
        qRgb(0x55, 0x9F, 0xE8), qRgb(0xB4, 0x7A, 0xDD), qRgb(0x45, 0xB8, 0xB8), qRgb(0xC5, 0xCB, 0xD3),
        qRgb(0x4C, 0x55, 0x60), qRgb(0xFF, 0x7B, 0x72), qRgb(0x8E, 0xE0, 0x95), qRgb(0xF2, 0xC8, 0x6B),
        qRgb(0x79, 0xBB, 0xFF), qRgb(0xD2, 0xA8, 0xFF), qRgb(0x62, 0xD8, 0xD8), qRgb(0xF0, 0xF4, 0xF8),
    };
    for (int i = 0; i < 16; ++i)
        p.ansi[i] = base[i];

    // 6x6x6 colour cube.
    static const int steps[6] = {0, 95, 135, 175, 215, 255};
    for (int r = 0; r < 6; ++r)
        for (int g = 0; g < 6; ++g)
            for (int b = 0; b < 6; ++b)
                p.ansi[16 + 36 * r + 6 * g + b] = qRgb(steps[r], steps[g], steps[b]);

    // 24 greys.
    for (int i = 0; i < 24; ++i) {
        const int v = 8 + i * 10;
        p.ansi[232 + i] = qRgb(v, v, v);
    }
    return p;
}

QRgb resolve(const Color &color, const Palette &palette, bool isForeground, bool bold)
{
    switch (color.kind) {
    case Color::Rgb:
        return color.rgb;
    case Color::Indexed: {
        int index = color.index;
        if (bold && isForeground && index < 8)
            index += 8;
        return palette.ansi[index];
    }
    case Color::Default:
    default:
        return isForeground ? palette.foreground : palette.background;
    }
}

} // namespace term
