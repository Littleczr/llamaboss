// ansi_strip_tests.cpp
//
// Regression harness for ansi_strip.h.  No dependencies:
//   g++ -std=c++17 -I . ansi_strip_tests.cpp && ./a.out
//   cl /std:c++17 /EHsc /utf-8 ansi_strip_tests.cpp && ansi_strip_tests.exe
//
// The first fixture is the PowerShell 7 parse error from a real chat
// (2026-12-17, the "dance" turn): the model's script failed to parse, so
// the PlainText prefix never ran and the error view came back coloured.
#include "ansi_strip.h"
#include <iostream>
#include <string>

using lb_ansi::Strip;
static int fails = 0, passes = 0;
static void check(bool ok, const std::string& w)
{ (ok ? passes : fails)++; std::cout << (ok ? "PASS " : "FAIL ") << w << "\n"; }
static void eq(const std::string& got, const std::string& want, const std::string& w)
{
    check(got == want, w);
    if (got != want) std::cout << "  got:  [" << got << "]\n  want: [" << want << "]\n";
}

#define E "\x1b"

static const char* kParseError =
    E "[31;1mParserError: " E "[0m\r\n"
    E "[31;1m" E "[36;1mLine |" E "[0m\r\n"
    E "[31;1m" E "[36;1m" E "[36;1m   6 | " E "[0m   '  ' + '-' " E "[36;1m.ToString" E "[0m() * 22 + '       /-\\\\      '," E "[0m\r\n"
    E "[31;1m" E "[36;1m" E "[36;1m" E "[0m" E "[36;1m" E "[0m" E "[36;1m     | " E "[31;1m              ~~~~~~~~~" E "[0m\r\n"
    E "[31;1m" E "[36;1m" E "[36;1m" E "[0m" E "[36;1m" E "[0m" E "[36;1m" E "[31;1m" E "[31;1m" E "[36;1m     | " E "[31;1mUnexpected token '.ToString' in expression or statement." E "[0m\r\n";

static const char* kParseErrorPlain =
    "ParserError: \r\n"
    "Line |\r\n"
    "   6 |    '  ' + '-' .ToString() * 22 + '       /-\\\\      ',\r\n"
    "     |               ~~~~~~~~~\r\n"
    "     | Unexpected token '.ToString' in expression or statement.\r\n";

int main()
{
    std::size_t n = 0;
    eq(Strip(kParseError, &n), kParseErrorPlain, "real PowerShell 7 parse error comes out plain");
    check(n > 20, "counts the removed sequences");

    const std::string plain = "Name   Length\r\n----   ------\r\nsong.mp3 4349645\r\n\tindented\n";
    eq(Strip(plain, &n), plain, "plain text with CR, LF and tab is unchanged");
    check(n == 0, "nothing counted when nothing removed");

    const std::string utf8 = "caf\xC3\xA9 \xE2\x80\x94 \xC2\xA9 2026 \xC2\xA0nbsp \xF0\x9F\x95\xBA [31;1m literal";
    eq(Strip(utf8), utf8, "UTF-8 (incl. C2 A9, C2 A0, emoji) and bracket text without ESC untouched");

    eq(Strip("a" E "[0mb"), "ab", "SGR reset");
    eq(Strip("a" E "[mb"), "ab", "SGR with no parameters");
    eq(Strip("a" E "[38;2;255;100;0mrgb" E "[39m!"), "argb!", "24-bit colour");
    eq(Strip("50%" E "[2K" E "[1G100%"), "50%100%", "erase line / cursor column");
    eq(Strip("x" E "[?25ly" E "[?25h"), "xy", "private-mode cursor hide/show");
    eq(Strip("x" E "[1;2 qy"), "xy", "CSI with an intermediate byte");
    eq(Strip(E "]0;Window title" "\x07" "after"), "after", "OSC title ended by BEL");
    eq(Strip("see " E "]8;;https://example.com" E "\\link" E "]8;;" E "\\ here"),
       "see link here", "OSC 8 hyperlink ended by ST");
    eq(Strip("a" E "(Bb"), "ab", "nF charset designation");
    eq(Strip("a" E "7b" E "8c" E "=d"), "abcd", "Fp/Fe single-character escapes");
    eq(Strip("a" E "Pq#0;2;0;0;0" E "\\b"), "ab", "DCS string");
    eq(Strip("end" E), "end", "lone ESC at the end (capped stream)");
    eq(Strip("end" E "[31;"), "end", "truncated CSI at the end");
    eq(Strip(E "]unterminated title"), "", "unterminated OSC drops to the end");
    eq(Strip(E "]a" E "[31mred"), "red", "OSC cut short by a new ESC sequence");
    eq(Strip("a" E "[31\nb"), "a\nb", "malformed CSI keeps the line break");
    eq(Strip("a\xC2\x9B" "1mb"), "ab", "C1 CSI (UTF-8 C2 9B)");
    eq(Strip("a\xC2\x9D" "0;t\x07" "b"), "ab", "C1 OSC (UTF-8 C2 9D)");

    std::string s = kParseError;
    lb_ansi::StripInPlace(s);
    eq(s, kParseErrorPlain, "StripInPlace");

    std::cout << "\n" << passes << " passed, " << fails << " failed\n";
    return fails ? 1 : 0;
}
