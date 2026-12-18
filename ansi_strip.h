// ansi_strip.h
//
// Remove terminal escape sequences (ANSI colours, cursor moves, window
// titles, hyperlinks) from captured child-process output.  Header-only,
// no dependencies.
//
// Why this exists
// ---------------
// PowerShell 7 colours its error view ("\x1b[31;1mParserError: \x1b[0m").
// BuildPowerShellPayload sets $PSStyle.OutputRendering = 'PlainText', but
// that line is part of the same script as the model's command: when the
// command has a syntax error, PowerShell rejects the whole script before
// running any of it, so the parse error arrives coloured.  The ESC bytes
// are invisible, the "[31;1m" bracket text is not: it cluttered the tool
// card, the chat export, and every later request to the model.  Python
// tools (pip, rich, colorama, tqdm) can emit the same codes.  Stripping at
// capture covers every case however the script fails.
//
// What is removed (ECMA-48):
//   * CSI   ESC [ <params 0x30-0x3F>* <intermediates 0x20-0x2F>* <final 0x40-0x7E>
//   * OSC   ESC ] ... ended by BEL, ESC \ , or end of text   (titles, hyperlinks)
//   * DCS / SOS / PM / APC   ESC P|X|^|_ ... ended by ESC \ or end of text
//   * nF    ESC <0x20-0x2F>+ <0x30-0x7E>                      (e.g. ESC ( B)
//   * Fp/Fe/Fs   ESC <0x30-0x7E>                               (e.g. ESC 7, ESC =)
//   * a lone ESC (truncated sequence at the end of a capped stream)
// The C1 single-character forms (U+009B CSI, U+009D OSC) are handled the same
// way, as their UTF-8 encodings C2 9B / C2 9D.  Everything else, including
// tabs, CR and LF, passes through unchanged.  Text without ESC or C1 is
// returned as is (fast path, no copy).
#pragma once

#include <cstddef>
#include <string>

namespace lb_ansi {

namespace detail {

// Index just past a string-type sequence body starting at i (after its
// introducer): ends at BEL (OSC only), ST as ESC \, or C1 ST (C2 9C).
inline std::size_t SkipStringBody(const std::string& s, std::size_t i, bool belEnds)
{
    const std::size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (belEnds && c == 0x07) return i + 1;
        if (c == 0x1B) {
            if (i + 1 < n && s[i + 1] == '\\') return i + 2;
            return i;                          // a new sequence starts: stop here
        }
        if (c == 0xC2 && i + 1 < n && static_cast<unsigned char>(s[i + 1]) == 0x9C)
            return i + 2;
        ++i;
    }
    return n;
}

// Index just past a CSI body starting at i (after ESC [ or C1 CSI).
inline std::size_t SkipCsiBody(const std::string& s, std::size_t i)
{
    const std::size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x40 && c <= 0x7E) return i + 1;        // final byte
        if (c < 0x20 || c > 0x3F) return i;              // malformed: drop what we have
        ++i;                                             // parameter / intermediate
    }
    return n;
}

// Length of the escape sequence starting at s[i] (ESC or C1 introducer),
// or 0 if s[i] does not start one.
inline std::size_t SequenceEnd(const std::string& s, std::size_t i)
{
    const std::size_t n = s.size();
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == 0xC2 && i + 1 < n) {
        const unsigned char d = static_cast<unsigned char>(s[i + 1]);
        if (d == 0x9B) return SkipCsiBody(s, i + 2);                 // C1 CSI
        if (d == 0x9D) return SkipStringBody(s, i + 2, true);        // C1 OSC
        if (d == 0x90 || d == 0x98 || d == 0x9E || d == 0x9F)        // C1 DCS/SOS/PM/APC
            return SkipStringBody(s, i + 2, false);
        return 0;
    }
    if (c != 0x1B) return 0;
    if (i + 1 >= n) return n;                                        // lone ESC at the end
    const unsigned char k = static_cast<unsigned char>(s[i + 1]);
    if (k == '[') return SkipCsiBody(s, i + 2);
    if (k == ']') return SkipStringBody(s, i + 2, true);
    if (k == 'P' || k == 'X' || k == '^' || k == '_') return SkipStringBody(s, i + 2, false);
    if (k >= 0x20 && k <= 0x2F) {                                    // nF: ESC ( B
        std::size_t j = i + 2;
        while (j < n && static_cast<unsigned char>(s[j]) >= 0x20 &&
               static_cast<unsigned char>(s[j]) <= 0x2F) ++j;
        if (j < n && static_cast<unsigned char>(s[j]) >= 0x30 &&
            static_cast<unsigned char>(s[j]) <= 0x7E) ++j;
        return j;
    }
    if (k >= 0x30 && k <= 0x7E) return i + 2;                        // ESC 7, ESC =, ESC \ ...
    return i + 1;                                                    // ESC + control/other: drop the ESC
}

inline bool MayContainEscapes(const std::string& s)
{
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0x1B) return true;
        if (c == 0xC2 && i + 1 < s.size()) {
            const unsigned char d = static_cast<unsigned char>(s[i + 1]);
            if (d == 0x9B || d == 0x9D || d == 0x90 || d == 0x98 || d == 0x9E || d == 0x9F)
                return true;
        }
    }
    return false;
}

} // namespace detail

// Returns `s` without terminal escape sequences.  If `removed` is non-null
// it receives the number of sequences removed.
inline std::string Strip(const std::string& s, std::size_t* removed = nullptr)
{
    if (removed) *removed = 0;
    if (!detail::MayContainEscapes(s)) return s;
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t end = detail::SequenceEnd(s, i);
        if (end > i) {
            if (removed) ++*removed;
            i = end;
        } else {
            out += s[i++];
        }
    }
    return out;
}

inline void StripInPlace(std::string& s)
{
    if (detail::MayContainEscapes(s)) s = Strip(s);
}

} // namespace lb_ansi
