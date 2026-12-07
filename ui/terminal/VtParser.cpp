#include "terminal/VtParser.hpp"

#include <clocale>
#include <cwchar>

namespace term {

namespace {
constexpr quint8 kEsc = 0x1B;
constexpr quint8 kCan = 0x18;
constexpr quint8 kSub = 0x1A;
constexpr quint8 kBel = 0x07;
}

int characterWidth(char32_t ch)
{
    if (ch == 0)
        return 0;
    if (ch < 0x20 || (ch >= 0x7F && ch < 0xA0))
        return 0;
    // Combining marks and the CJK ranges are what actually matter here;
    // glibc's wcwidth knows them once the locale is UTF-8 (set in main()).
    const int width = ::wcwidth(wchar_t(ch));
    if (width < 0)
        return 1; // unknown: assume a normal glyph rather than swallowing it
    return width > 2 ? 2 : width;
}

void VtParser::reset()
{
    m_state = State::Ground;
    m_params.clear();
    m_currentParam = -1;
    m_paramStarted = false;
    m_intermediates.clear();
    m_private = 0;
    m_oscBuffer.clear();
    m_stringEscape = false;
    m_utf8Remaining = 0;
    m_utf8Expected = 0;
    m_utf8Value = 0;
}

void VtParser::flushUtf8()
{
    m_utf8Remaining = 0;
    m_utf8Expected = 0;
    m_utf8Value = 0;
}

void VtParser::feedUtf8(quint8 byte)
{
    if (m_utf8Remaining > 0) {
        if ((byte & 0xC0) != 0x80) {
            // Truncated sequence: emit a replacement and reprocess this byte.
            m_sink->vtPrint(U'�');
            flushUtf8();
            handleGround(byte);
            return;
        }
        m_utf8Value = (m_utf8Value << 6) | (byte & 0x3F);
        if (--m_utf8Remaining == 0) {
            // Reject overlong forms and surrogates rather than rendering junk.
            const bool overlong = (m_utf8Expected == 2 && m_utf8Value < 0x80)
                               || (m_utf8Expected == 3 && m_utf8Value < 0x800)
                               || (m_utf8Expected == 4 && m_utf8Value < 0x10000);
            const bool invalid = m_utf8Value > 0x10FFFF
                              || (m_utf8Value >= 0xD800 && m_utf8Value <= 0xDFFF);
            m_sink->vtPrint(overlong || invalid ? U'�' : m_utf8Value);
            flushUtf8();
        }
        return;
    }

    if (byte < 0x80) {
        m_sink->vtPrint(char32_t(byte));
    } else if ((byte & 0xE0) == 0xC0) {
        m_utf8Value = byte & 0x1F; m_utf8Remaining = 1; m_utf8Expected = 2;
    } else if ((byte & 0xF0) == 0xE0) {
        m_utf8Value = byte & 0x0F; m_utf8Remaining = 2; m_utf8Expected = 3;
    } else if ((byte & 0xF8) == 0xF0) {
        m_utf8Value = byte & 0x07; m_utf8Remaining = 3; m_utf8Expected = 4;
    } else {
        m_sink->vtPrint(U'�'); // stray continuation or invalid lead byte
    }
}

void VtParser::handleGround(quint8 byte)
{
    if (byte < 0x20) {
        flushUtf8();
        m_sink->vtControl(byte);
        return;
    }
    feedUtf8(byte);
}

void VtParser::enterEscape()
{
    flushUtf8();
    m_intermediates.clear();
    m_state = State::Escape;
}

void VtParser::endString()
{
    m_stringEscape = false;
    if (m_state == State::OscString)
        dispatchOsc(); // also returns to Ground
    else
        m_state = State::Ground;
}

void VtParser::parse(const QByteArray &bytes)
{
    for (int i = 0; i < bytes.size(); ++i)
        processByte(quint8(bytes[i]));
}

void VtParser::processByte(quint8 byte)
{
    const bool inString = m_state == State::OscString || m_state == State::StringIgnore;

    // CAN and SUB abort any sequence, from any state; the string is dropped.
    if ((byte == kCan || byte == kSub) && m_state != State::Ground) {
        m_stringEscape = false;
        m_oscBuffer.clear();
        m_state = State::Ground;
        return;
    }

    if (inString) {
        if (m_stringEscape) {
            // ESC '\' is ST. Anything else after an ESC ends the string too,
            // and that ESC starts a new sequence with this byte in it - the
            // way xterm reads it, so nothing is eaten or printed by mistake.
            const bool terminator = byte == '\\';
            endString();
            if (!terminator) {
                enterEscape();
                processByte(byte);
            }
            return;
        }
        if (byte == kEsc) {
            m_stringEscape = true;
            return;
        }
        if (byte == kBel) {
            endString();
            return;
        }
        // Other C0 controls have no business inside a string.
        if (m_state == State::OscString && byte >= 0x20 && m_oscBuffer.size() < kMaxOscBytes)
            m_oscBuffer.append(char(byte));
        return;
    }

    // ESC restarts whatever sequence was in progress.
    if (byte == kEsc) {
        enterEscape();
        return;
    }

    switch (m_state) {
    case State::Ground:
        handleGround(byte);
        break;

    case State::Escape:
        if (byte == '[') {
            m_params.clear();
            m_currentParam = -1;
            m_paramStarted = false;
            m_intermediates.clear();
            m_private = 0;
            m_state = State::CsiEntry;
        } else if (byte == ']') {
            m_oscBuffer.clear();
            m_stringEscape = false;
            m_state = State::OscString;
        } else if (byte == 'P' || byte == '^' || byte == '_' || byte == 'X') {
            // DCS / PM / APC / SOS: consumed until the string terminator.
            m_stringEscape = false;
            m_state = State::StringIgnore;
        } else if (byte >= 0x20 && byte <= 0x2F) {
            m_intermediates.append(char(byte));
            m_state = State::EscapeIntermediate;
        } else if (byte < 0x20) {
            m_sink->vtControl(byte);
        } else if (byte == 0x7F) {
            // DEL is ignored inside sequences.
        } else {
            m_sink->vtEsc(char(byte), m_intermediates);
            m_state = State::Ground;
        }
        break;

    case State::EscapeIntermediate:
        if (byte >= 0x20 && byte <= 0x2F) {
            if (m_intermediates.size() >= kMaxIntermediates)
                m_state = State::EscapeIgnore;
            else
                m_intermediates.append(char(byte));
        } else if (byte < 0x20) {
            m_sink->vtControl(byte);
        } else if (byte == 0x7F) {
            // ignored
        } else {
            m_sink->vtEsc(char(byte), m_intermediates);
            m_state = State::Ground;
        }
        break;

    case State::EscapeIgnore:
        if (byte < 0x20)
            m_sink->vtControl(byte);
        else if (byte >= 0x30 && byte <= 0x7E)
            m_state = State::Ground;
        break;

    case State::CsiEntry:
    case State::CsiParam:
        if (byte >= '0' && byte <= '9') {
            if (!m_paramStarted) {
                m_currentParam = 0;
                m_paramStarted = true;
            }
            if (m_currentParam < 100000)
                m_currentParam = m_currentParam * 10 + (byte - '0');
            m_state = State::CsiParam;
        } else if (byte == ';' || byte == ':') {
            // dispatchCsi() appends the last parameter, hence the -1.
            if (m_params.size() >= kMaxParams - 1) {
                m_state = State::CsiIgnore;
                break;
            }
            m_params.append(m_paramStarted ? m_currentParam : -1);
            m_currentParam = -1;
            m_paramStarted = false;
            m_state = State::CsiParam;
        } else if (byte >= '<' && byte <= '?' && m_state == State::CsiEntry) {
            // Only valid as the very first byte; a second one is malformed.
            m_private = char(byte);
            m_state = State::CsiParam;
        } else if (byte >= 0x20 && byte <= 0x2F) {
            m_intermediates.append(char(byte));
            m_state = State::CsiIntermediate;
        } else if (byte >= 0x40 && byte <= 0x7E) {
            dispatchCsi(byte);
        } else if (byte < 0x20) {
            m_sink->vtControl(byte);
        } else if (byte == 0x7F) {
            // ignored
        } else {
            m_state = State::CsiIgnore;
        }
        break;

    case State::CsiIntermediate:
        if (byte >= 0x20 && byte <= 0x2F) {
            if (m_intermediates.size() >= kMaxIntermediates)
                m_state = State::CsiIgnore;
            else
                m_intermediates.append(char(byte));
        } else if (byte >= 0x40 && byte <= 0x7E) {
            dispatchCsi(byte);
        } else if (byte < 0x20) {
            m_sink->vtControl(byte);
        } else if (byte == 0x7F) {
            // ignored
        } else {
            m_state = State::CsiIgnore;
        }
        break;

    case State::CsiIgnore:
        if (byte < 0x20)
            m_sink->vtControl(byte);
        else if (byte >= 0x40 && byte <= 0x7E)
            m_state = State::Ground;
        break;

    case State::OscString:
    case State::StringIgnore:
        break; // handled above
    }
}

void VtParser::dispatchCsi(quint8 finalByte)
{
    // The list always holds one more entry than the number of separators,
    // so "CSI 1 ; m" yields {1, -1} and "CSI m" yields {-1}.
    m_params.append(m_paramStarted ? m_currentParam : -1);

    m_sink->vtCsi(char(finalByte), m_params, m_intermediates, m_private);

    m_params.clear();
    m_currentParam = -1;
    m_paramStarted = false;
    m_intermediates.clear();
    m_private = 0;
    m_state = State::Ground;
}

void VtParser::dispatchOsc()
{
    int        command = -1;
    QByteArray data = m_oscBuffer;
    const int  separator = m_oscBuffer.indexOf(';');
    if (separator >= 0) {
        bool ok = false;
        command = m_oscBuffer.left(separator).toInt(&ok);
        if (!ok)
            command = -1;
        data = m_oscBuffer.mid(separator + 1);
    }
    m_sink->vtOsc(command, data);
    m_oscBuffer.clear();
    m_state = State::Ground;
}

} // namespace term
