// theme_custom.h
// The one "Custom" theme slot: a small text file with six colours, from
// which the app works out every other colour it needs.
//
//   {
//     "llamaboss_theme": 1,
//     "name": "Harbor",
//     "layout": "web",              // "web" or "classic"
//     "colors": {
//       "background": "#101521",    // chat area
//       "surface":    "#151E2B",    // input box, cards, menus
//       "text":       "#E6EBF1",
//       "accent":     "#80D3A2",    // buttons, names, links
//       "code":       "#E8BE64",
//       "bubble":     "#1F354D"     // your own messages
//     }
//   }
//
// The file carries data only.  Anything that is not a six-digit hex colour,
// a short name or a known layout is rejected or ignored, so a theme from a
// stranger cannot do more than look ugly.
//
// The theme builder page draws its preview with the same rules (Derive()
// ported to JavaScript).  Change one and you must change the other.
#pragma once

#include <wx/colour.h>
#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/stdpaths.h>
#include <Poco/Dynamic/Var.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <algorithm>
#include <cmath>
#include <string>
#include "theme.h"

namespace LbCustomTheme {

struct Spec {
    std::string name = "Custom";
    bool web = true;
    wxColour background, surface, text, accent, code, bubble;
};

// ── Colour rules ─────────────────────────────────────────────────

inline double Luminance(const wxColour& c)
{
    const auto ch = [](unsigned char v) {
        const double s = v / 255.0;
        return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * ch(c.Red()) + 0.7152 * ch(c.Green()) + 0.0722 * ch(c.Blue());
}

inline double Contrast(const wxColour& a, const wxColour& b)
{
    const double x = Luminance(a), y = Luminance(b);
    return x > y ? (x + 0.05) / (y + 0.05) : (y + 0.05) / (x + 0.05);
}

inline wxColour Mix(const wxColour& a, const wxColour& b, int percentB)
{
    const auto ch = [percentB](int x, int y) {
        return static_cast<unsigned char>((x * (100 - percentB) + y * percentB + 50) / 100);
    };
    return wxColour(ch(a.Red(), b.Red()), ch(a.Green(), b.Green()), ch(a.Blue(), b.Blue()));
}

// Moves a text colour toward black or white, whichever can stand out more
// from `on`, until it reaches 4.5:1.  Readable colours come back unchanged.
inline wxColour Readable(const wxColour& c, const wxColour& on)
{
    const wxColour toward = Contrast(*wxWHITE, on) >= Contrast(*wxBLACK, on)
        ? *wxWHITE : *wxBLACK;
    for (int p = 0; p < 100; p += 5) {
        const wxColour m = Mix(c, toward, p);
        if (Contrast(m, on) >= 4.5) return m;
    }
    return toward;
}

inline wxColour InkOn(const wxColour& fill)
{
    const wxColour dark(16, 20, 24);
    if (Contrast(dark, fill) >= 4.5) return dark;
    return Contrast(*wxWHITE, fill) >= 4.5 ? *wxWHITE : *wxBLACK;
}

// Fades a surface toward the background until `text` can be read on it.
inline wxColour Behind(const wxColour& text, const wxColour& surface, const wxColour& bg)
{
    for (int p = 0; p < 100; p += 5) {
        const wxColour m = Mix(surface, bg, p);
        if (Contrast(text, m) >= 4.5) return m;
    }
    return bg;
}

inline ThemeData Derive(const Spec& s)
{
    const wxColour& bg = s.background;
    const bool dark = Contrast(*wxWHITE, bg) >= Contrast(*wxBLACK, bg);
    const wxColour text = Readable(s.text, bg);
    const wxColour surface = Behind(text, s.surface, bg);

    ThemeData t;
    t.name    = "custom";
    t.webLook = s.web;

    t.bgMain          = bg;
    t.bgSidebar       = Mix(bg, *wxBLACK, dark ? 28 : 4);
    t.bgToolbar       = s.web ? bg : surface;
    t.bgInputField    = s.web ? surface : Mix(surface, text, 8);
    t.bgInputArea     = surface;
    t.bgDialogSurface = surface;
    t.modalScrim      = *wxBLACK;

    t.textPrimary = text;
    t.textMuted   = Readable(Readable(Mix(text, surface, 38), t.bgInputField), bg);

    t.accentButton     = s.accent;
    t.accentButtonText = InkOn(s.accent);
    t.stopButton       = dark ? wxColour(236, 122, 122) : wxColour(200, 50, 50);
    t.stopButtonText   = InkOn(t.stopButton);
    t.borderSubtle     = Mix(surface, text, 14);

    t.modelPillBg     = Mix(surface, s.accent, 28);
    t.sidebarHover    = Mix(t.bgSidebar, text, 7);
    t.sidebarSelected = Mix(t.bgSidebar, s.accent, 20);
    t.attachIndicator = Readable(s.accent, surface);
    t.attachChipBg    = Mix(surface, text, 8);

    t.chatUser       = Readable(Mix(s.accent, text, 40), bg);
    t.chatAssistant  = text;
    t.chatAssistantB = Readable(wxColour(232, 168, 124), bg);
    t.chatSystem     = t.textMuted;
    t.chatThought    = Readable(Mix(text, bg, 45), bg);

    t.userBubble = Behind(text, s.bubble, bg);   // your messages use the text colour

    t.mdCode           = Readable(s.code, bg);
    t.mdHeading        = text;
    t.mdCodeLabel      = Readable(Mix(text, bg, 50), bg);
    t.mdHorizontalRule = Mix(bg, text, 22);
    return t;
}

// ── Reading ──────────────────────────────────────────────────────

inline bool ParseHex(const std::string& s, wxColour& out)
{
    if (s.size() != 7 || s[0] != '#') return false;
    int v[6];
    for (int i = 0; i < 6; ++i) {
        const char c = s[static_cast<size_t>(i) + 1];
        if      (c >= '0' && c <= '9') v[i] = c - '0';
        else if (c >= 'a' && c <= 'f') v[i] = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v[i] = c - 'A' + 10;
        else return false;
    }
    const auto byte = [&v](int i) { return static_cast<unsigned char>(v[i] * 16 + v[i + 1]); };
    out = wxColour(byte(0), byte(2), byte(4));
    return true;
}

// Fills `out` from theme text.  On failure returns false with a sentence
// for the user in `error`.
inline bool Parse(const std::string& json, Spec& out, std::string& error)
{
    if (json.size() > 16 * 1024) {
        error = "That is too large to be a LlamaBoss theme.";
        return false;
    }
    try {
        Poco::JSON::Parser parser;
        const auto root = parser.parse(json).extract<Poco::JSON::Object::Ptr>();
        if (!root || !root->has("llamaboss_theme")) {
            error = "That is not a LlamaBoss theme.";
            return false;
        }
        if (root->getValue<int>("llamaboss_theme") != 1) {
            error = "This theme was made for a newer version of LlamaBoss.";
            return false;
        }
        Spec s;
        s.web = root->optValue<std::string>("layout", "web") != "classic";

        const auto colors = root->getObject("colors");
        struct { const char* key; wxColour* to; } slots[] = {
            { "background", &s.background }, { "surface", &s.surface },
            { "text", &s.text }, { "accent", &s.accent },
            { "code", &s.code }, { "bubble", &s.bubble },
        };
        for (const auto& slot : slots) {
            if (!colors || !ParseHex(colors->optValue<std::string>(slot.key, ""), *slot.to)) {
                error = std::string("The theme's \"") + slot.key +
                        "\" color is missing or not in the form #1A2B3C.";
                return false;
            }
        }

        // One short line, no control characters.
        wxString name = wxString::FromUTF8(root->optValue<std::string>("name", ""));
        wxString clean;
        for (const wxUniChar c : name)
            if (c.GetValue() >= 32 && c.GetValue() != 127) clean += c;
        clean = clean.Trim(true).Trim(false).Left(40);
        if (!clean.empty()) s.name = std::string(clean.ToUTF8().data());

        out = s;
        return true;
    }
    catch (...) {
        error = "That is not a LlamaBoss theme.";
        return false;
    }
}

// ── The saved theme (%LOCALAPPDATA%\LlamaBoss\custom_theme.json) ──

inline wxString FilePath()
{
    return wxFileName(wxStandardPaths::Get().GetUserLocalDataDir(),
                      "custom_theme.json").GetFullPath();
}

inline bool ReadFile(const wxString& path, std::string& out)
{
    if (!wxFileExists(path)) return false;
    wxLogNull quiet;
    wxFFile f(path, "rb");
    if (!f.IsOpened()) return false;
    const wxFileOffset size = f.Length();
    if (size < 0 || size > 64 * 1024) return false;
    out.resize(static_cast<size_t>(size));
    if (size > 0 && f.Read(&out[0], out.size()) != out.size()) return false;
    if (out.compare(0, 3, "\xEF\xBB\xBF") == 0) out.erase(0, 3);
    return true;
}

inline bool Load(Spec& out)
{
    std::string json, error;
    return ReadFile(FilePath(), json) && Parse(json, out, error);
}

inline bool Save(const std::string& json)
{
    wxLogNull quiet;
    const wxString path = FilePath();
    wxFileName::Mkdir(wxFileName(path).GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL);
    // Write beside it and swap in, so a failed save keeps the old theme.
    const wxString temp = path + ".tmp";
    {
        wxFFile f(temp, "wb");
        if (!f.IsOpened() || f.Write(json.data(), json.size()) != json.size() ||
            !f.Close()) return false;
    }
    return wxRenameFile(temp, path, /*overwrite=*/true);
}

} // namespace LbCustomTheme
