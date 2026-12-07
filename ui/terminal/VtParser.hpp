#pragma once

// Byte-level ANSI/VT state machine. It splits the stream into printable
// characters, C0 controls, CSI/ESC/OSC sequences and hands them to a sink;
// what they *mean* is Terminal's business.

#include <QByteArray>
#include <QVector>

namespace term {

class VtSink
{
public:
    virtual ~VtSink() = default;

    virtual void vtPrint(char32_t ch) = 0;
    virtual void vtControl(quint8 code) = 0;
    // params use -1 for "omitted"; ':' sub-parameters are flattened onto ';'
    // which is enough for 38:2:r:g:b and friends.
    virtual void vtCsi(char finalByte, const QVector<int> &params,
                       const QByteArray &intermediates, char privateMarker) = 0;
    virtual void vtEsc(char finalByte, const QByteArray &intermediates) = 0;
    virtual void vtOsc(int command, const QByteArray &data) = 0;
};

class VtParser
{
public:
    explicit VtParser(VtSink *sink) : m_sink(sink) {}

    void parse(const QByteArray &bytes);
    void reset();

    // Bounds on what one sequence may carry. Real sequences stay far below
    // them (38:2:r:g:b is the longest common one); anything beyond is junk or
    // an attempt to make the parser grow without limit, and is ignored.
    static constexpr int kMaxParams = 32;
    static constexpr int kMaxIntermediates = 4;
    static constexpr int kMaxOscBytes = 4096;

private:
    enum class State {
        Ground, Escape, EscapeIntermediate, EscapeIgnore,
        CsiEntry, CsiParam, CsiIntermediate, CsiIgnore,
        OscString, StringIgnore,
    };

    void processByte(quint8 byte);
    void enterEscape();
    void endString(); // the string state just saw its terminator
    void handleGround(quint8 byte);
    void feedUtf8(quint8 byte);
    void flushUtf8();
    void dispatchCsi(quint8 finalByte);
    void dispatchOsc();

    VtSink *m_sink = nullptr;
    State   m_state = State::Ground;

    QVector<int> m_params;
    int          m_currentParam = -1;
    bool         m_paramStarted = false;
    QByteArray   m_intermediates;
    char         m_private = 0;
    QByteArray   m_oscBuffer;
    // An ESC seen inside an OSC/DCS string: the next byte decides whether it
    // was the first half of ST. Kept across parse() calls, since the two
    // bytes can arrive in different Bluetooth reads.
    bool         m_stringEscape = false;

    // Incremental UTF-8 decoding: a multi-byte character can be split across
    // two Bluetooth reads.
    char32_t m_utf8Value = 0;
    int      m_utf8Remaining = 0;
    int      m_utf8Expected = 0;
};

// Display width of a code point (0, 1 or 2 columns).
int characterWidth(char32_t ch);

} // namespace term
