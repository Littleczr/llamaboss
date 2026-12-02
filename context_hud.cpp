// context_hud.cpp -- see context_hud.h.

#include "context_hud.h"
#include "lb_ui_font.h"   // LbUiPt: macOS point-size parity

#include <wx/control.h>
#include <wx/display.h>
#include <wx/settings.h>

#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

namespace {

// Same warning colours as the ctx meter (LlamaBoss.cpp RefreshContextMeter),
// so amber/red mean the same thing in both places.
const wxColour kWarn(224, 175, 104);
const wxColour kDanger(224, 108, 117);

wxString U8(const std::string& s) { return wxString::FromUTF8(s.c_str()); }

wxColour Mix(const wxColour& a, const wxColour& b, double t)
{
    auto ch = [t](unsigned char x, unsigned char y) {
        return static_cast<unsigned char>(x + (y - x) * t + 0.5);
    };
    return wxColour(ch(a.Red(), b.Red()), ch(a.Green(), b.Green()), ch(a.Blue(), b.Blue()));
}

// "Filled by" segment colours, indexed by HudSegment::Slot (System ..
// Images).  A fixed colour per part, never per rank, so a part keeps its
// colour as others come and go.  Two steps of the same seven hues: one for
// dark panel surfaces, one for light ones.  Neighbouring pairs were
// checked for colour-blind separation on every theme's dialog surface;
// keep the order if a hue is ever swapped.
const wxColour kSegDark[]  = { wxColour(0x39, 0x87, 0xe5), wxColour(0xd9, 0x59, 0x26),
                               wxColour(0x19, 0x9e, 0x70), wxColour(0xc9, 0x85, 0x00),
                               wxColour(0xd5, 0x51, 0x81), wxColour(0x00, 0x83, 0x00),
                               wxColour(0x90, 0x85, 0xe9) };
const wxColour kSegLight[] = { wxColour(0x2a, 0x78, 0xd6), wxColour(0xeb, 0x68, 0x34),
                               wxColour(0x1b, 0xaf, 0x7a), wxColour(0xed, 0xa1, 0x00),
                               wxColour(0xe8, 0x7b, 0xa4), wxColour(0x00, 0x83, 0x00),
                               wxColour(0x62, 0x50, 0xd6) };

} // namespace

ContextHud::ContextHud(wxWindow* parent, const ThemeData& theme, HudModel model,
                       Actions actions)
    : wxPopupWindow(parent, wxBORDER_NONE)
    , m_theme(theme)
    , m_model(std::move(model))
    , m_actions(std::move(actions))
    , m_copiedTimer(this)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetBackgroundColour(m_theme.bgDialogSurface);

    // Same monospace family as the ctx meter and the Project/Skills strip.
    m_font = wxFont(LbUiPt(10), wxFONTFAMILY_TELETYPE, wxFONTSTYLE_NORMAL,
                    wxFONTWEIGHT_NORMAL, false, LbMonoFaceName());
    m_bold = m_font.Bold();

    RebuildButtons();

#ifdef __WXMSW__
    // Belt and braces with MSWWindowProc below: a WS_EX_NOACTIVATE window
    // is never activated by clicks or by Windows restoring focus.
    const HWND hwnd = static_cast<HWND>(GetHWND());
    ::SetWindowLongPtr(hwnd, GWL_EXSTYLE,
                       ::GetWindowLongPtr(hwnd, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
#endif

    Bind(wxEVT_PAINT,        &ContextHud::OnPaint,  this);
    Bind(wxEVT_MOTION,       &ContextHud::OnMotion, this);
    Bind(wxEVT_LEAVE_WINDOW, &ContextHud::OnLeave,  this);
    Bind(wxEVT_LEFT_UP,      &ContextHud::OnLeftUp, this);
    Bind(wxEVT_MOUSEWHEEL,   &ContextHud::OnWheel,  this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { m_showCopied = false; Refresh(); },
         m_copiedTimer.GetId());
}

void ContextHud::RebuildButtons()
{
    m_buttons.clear();
    m_hoverButton = -1;

    Button copy;
    const bool retro = m_theme.name == "retro-hi-fi";
    copy.label  = retro ? "Copy stats" : "[ Copy stats ]";
    copy.action = [this]() {
        if (wxTheClipboard->Open()) {
            wxTheClipboard->SetData(new wxTextDataObject(U8(m_model.plainText)));
            wxTheClipboard->Close();
            m_showCopied = true;
            m_copiedTimer.StartOnce(1200);
            Refresh();
        }
    };
    m_buttons.push_back(copy);

    if (m_actions.openLog) {
        Button log;
        log.label  = retro ? "Open log" : "[ Open log ]";
        // Stays open: the panel is pinned, the log opens in its own app.
        log.action = [this]() { if (m_actions.openLog) m_actions.openLog(); };
        m_buttons.push_back(log);
    }

    Button close;
    close.label      = retro ? "Close" : "[ Close ]";
    close.alignRight = true;
    // The owner destroys us; CallAfter so we never die inside our own handler.
    close.action = [this]() {
        auto fn = m_actions.close;
        if (fn) CallAfter([fn]() { fn(); });
        else    Hide();
    };
    m_buttons.push_back(close);
}

void ContextHud::SetOpenLog(std::function<void()> openLog)
{
    const bool had = static_cast<bool>(m_actions.openLog);
    m_actions.openLog = std::move(openLog);
    if (had != static_cast<bool>(m_actions.openLog)) {
        RebuildButtons();
        Refresh();
    }
}

wxColour ContextHud::ToneColour(HudRow::Tone tone) const
{
    switch (tone) {
    case HudRow::Muted:  return m_theme.textMuted;
    case HudRow::Warn:   return kWarn;
    case HudRow::Danger: return kDanger;
    case HudRow::Good:   return LbInteractiveAccent(m_theme);
    default:             return m_theme.textPrimary;
    }
}

wxColour ContextHud::SegmentColour(int slot) const
{
    const wxColour& bg = m_theme.bgDialogSurface;
    // Not part of the last request: neutral, so the coloured parts read
    // as "what was sent" and these as "added since".
    if (slot == HudSegment::Latest) return Mix(bg, m_theme.textMuted, 0.80);
    if (slot == HudSegment::Draft)  return Mix(bg, m_theme.textMuted, 0.42);
    if (slot < 0 || slot > HudSegment::Images) return m_theme.textMuted;
    const int lum = (bg.Red() * 299 + bg.Green() * 587 + bg.Blue() * 114) / 1000;
    return lum < 128 ? kSegDark[slot] : kSegLight[slot];
}

wxSize ContextHud::Measure()
{
    wxClientDC dc(this);
    dc.SetFont(m_font);

    m_pad   = FromDIP(14);
    m_gap   = FromDIP(14);
    const bool retro = m_theme.name == "retro-hi-fi";
    m_barH  = FromDIP(retro ? 10 : 6);
    m_lineH = dc.GetCharHeight() + FromDIP(5);

    // Legend rows ("Filled by") carry a colour swatch before the label;
    // a square of the font's cap size plus a gap.
    m_swatch  = std::max(FromDIP(8), dc.GetCharHeight() * 5 / 8);
    m_swatchW = m_swatch + FromDIP(8);

    // Label column width (swatch included), then the widest full row.
    m_labelW = 0;
    int longest = 0;   // widest row / title line
    for (const HudSection& s : m_model.sections) {
        dc.SetFont(m_bold);
        int title = dc.GetTextExtent(U8(s.title)).x;
        dc.SetFont(m_font);
        if (!s.rightText.empty())
            title += m_gap + dc.GetTextExtent(U8(s.rightText)).x;
        longest = std::max(longest, title);

        for (const HudRow& r : s.rows)
            if (!r.label.empty())
                m_labelW = std::max(m_labelW, dc.GetTextExtent(U8(r.label)).x +
                                              (r.swatch >= 0 ? m_swatchW : 0));
    }
    for (const HudSection& s : m_model.sections) {
        for (const HudRow& r : s.rows) {
            const int lead = r.label.empty() ? 0 : m_labelW + m_gap;
            longest = std::max(longest, lead + dc.GetTextExtent(U8(r.value)).x);
        }
    }

    int buttons = 0;
    for (const Button& b : m_buttons)
        buttons += dc.GetTextExtent(b.label).x + m_gap + (retro ? FromDIP(16) : 0);

    const int inner  = std::max({ longest, buttons, FromDIP(360) });
    m_width = inner + 2 * m_pad;

    int sh = 0;
    for (size_t i = 0; i < m_model.sections.size(); ++i) {
        const HudSection& s = m_model.sections[i];
        if (i > 0) sh += FromDIP(10);                   // divider band
        sh += m_lineH;                                   // title
        if (s.headerBar >= 0)     sh += m_barH + FromDIP(8);
        if (!s.segments.empty())  sh += m_barH + FromDIP(8);
        sh += m_lineH * static_cast<int>(s.rows.size());
    }
    m_sectionsH = sh;
    m_footerH   = FromDIP(10) + m_lineH + (retro ? FromDIP(8) : 0);
    return wxSize(m_width, m_pad + m_sectionsH + m_footerH + m_pad);
}

wxRect ContextHud::WorkArea() const
{
    int d = wxNOT_FOUND;
    if (m_area) d = wxDisplay::GetFromWindow(m_area);
    if (d == wxNOT_FOUND) d = wxDisplay::GetFromWindow(this);
    if (d == wxNOT_FOUND) d = 0;
    return wxDisplay(static_cast<unsigned>(d)).GetClientArea();
}

wxSize ContextHud::FittedSize()
{
    wxSize size = Measure();
    // Leave a margin so the panel never touches the screen edges, and keep
    // room for at least the first rows + the footer on absurdly small
    // work areas.
    const wxRect work = WorkArea();
    const int margin = FromDIP(12);
    const int maxW = std::max(FromDIP(240), work.GetWidth()  - 2 * margin);
    const int maxH = std::max(2 * m_pad + m_footerH + 3 * m_lineH,
                              work.GetHeight() - 2 * margin);
    size.x = std::min(size.x, maxW);
    size.y = std::min(size.y, maxH);
    ClampScroll(size.y);
    return size;
}

int ContextHud::SectionsViewHeight(int clientH) const
{
    return std::max(0, clientH - 2 * m_pad - m_footerH);
}

void ContextHud::ClampScroll(int clientH)
{
    const int maxScroll = std::max(0, m_sectionsH - SectionsViewHeight(clientH));
    m_scrollY = std::max(0, std::min(m_scrollY, maxScroll));
}

void ContextHud::OnWheel(wxMouseEvent& e)
{
    const int clientH = GetClientSize().y;
    if (m_sectionsH <= SectionsViewHeight(clientH)) { e.Skip(); return; }
    const int delta = e.GetWheelDelta() > 0 ? e.GetWheelDelta() : 120;
    const int lines = e.GetLinesPerAction() > 0 ? e.GetLinesPerAction() : 3;
    const int before = m_scrollY;
    m_scrollY -= e.GetWheelRotation() * lines * m_lineH / delta;
    ClampScroll(clientH);
    if (m_scrollY != before) Refresh();
}

void ContextHud::ShowInCorner(wxWindow* area)
{
    m_area = area;
    SetSize(FittedSize());
    Reposition();
    if (!IsShown()) Show();
}

void ContextHud::Reposition()
{
    const wxSize size = GetSize();
    const wxRect screen = WorkArea();
    wxRect box = screen;
    if (m_area) box = m_area->GetScreenRect();
    const int inset  = FromDIP(12);
    const int scroll = wxSystemSettings::GetMetric(wxSYS_VSCROLL_X, m_area);
    wxPoint pos(box.GetRight()  - scroll - inset - size.x,
                box.GetBottom() - inset - size.y);
    // Keep the whole panel on screen even if the chat view is tiny.
    pos.x = std::max(screen.GetLeft(), std::min(pos.x, screen.GetRight()  - size.x));
    pos.y = std::max(screen.GetTop(),  std::min(pos.y, screen.GetBottom() - size.y));
    if (pos != GetPosition()) SetPosition(pos);
}

void ContextHud::SetModel(HudModel model)
{
    m_model = std::move(model);
    const wxSize size = FittedSize();
    if (size != GetSize()) {
        SetSize(size);
        Reposition();   // grows up and left from the pinned corner
    }
    Refresh();
}

void ContextHud::ApplyTheme(const ThemeData& theme)
{
    m_theme = theme;
    SetBackgroundColour(m_theme.bgDialogSurface);
    // Retro meters and button padding change the natural size. Re-measure
    // while open so theme switching neither clips the footer nor moves its
    // hit targets away from the visible controls.
    RebuildButtons();
    SetSize(FittedSize());
    Reposition();
    Refresh();
}

void ContextHud::OnPaint(wxPaintEvent&)
{
    wxAutoBufferedPaintDC dc(this);
    const wxSize sz = GetClientSize();
    const bool retro = m_theme.name == "retro-hi-fi";

    dc.SetBackground(wxBrush(m_theme.bgDialogSurface));
    dc.Clear();
    dc.SetPen(wxPen(m_theme.borderSubtle));
    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    dc.DrawRectangle(0, 0, sz.x, sz.y);

    const int left  = m_pad;
    const int right = sz.x - m_pad;
    const int valueX = left + m_labelW + m_gap;
    const wxColour track = Mix(m_theme.bgDialogSurface, m_theme.textMuted, 0.18);

    // maxW <= 0 means "no limit".  Text wider than the room it has (a
    // capped panel: long model name, huge scaling) is ellipsized rather
    // than drawn past the edge.
    auto text = [&](const wxString& s, int x, int y, const wxColour& c, int maxW = 0) {
        dc.SetTextForeground(c);
        wxString t = s;
        if (maxW > 0 && dc.GetTextExtent(t).x > maxW)
            t = wxControl::Ellipsize(t, dc, wxELLIPSIZE_END, maxW);
        dc.DrawText(t, x, y + (m_lineH - dc.GetCharHeight()) / 2);
    };
    auto bar = [&](int x, int y, int w, double frac, const wxColour& fill) {
        if (w <= 0) return;
        const int fw = static_cast<int>(w * std::min(1.0, std::max(0.0, frac)) + 0.5);
        dc.SetPen(*wxTRANSPARENT_PEN);
        if (retro) {
            // No timers or animation: draw only when the HUD already repaints.
            // A partially lit segment preserves the actual fraction; a zero
            // reading leaves every segment dark.
            const int segments = std::max(1, std::min(64, w / FromDIP(8)));
            const int gap = std::min(FromDIP(2), std::max(0, w / segments - 1));
            for (int i = 0; i < segments; ++i) {
                const int sx = w * i / segments;
                const int sw = std::max(1, w * (i + 1) / segments - sx - gap);
                dc.SetBrush(wxBrush(track));
                dc.DrawRectangle(x + sx, y, sw, m_barH);
                const int lit = std::min(sw, std::max(0, fw - sx));
                if (lit > 0) {
                    dc.SetBrush(wxBrush(fill));
                    dc.DrawRectangle(x + sx, y, lit, m_barH);
                }
            }
            return;
        }
        dc.SetBrush(wxBrush(track));
        dc.DrawRectangle(x, y, w, m_barH);
        if (fw > 0) {
            dc.SetBrush(wxBrush(fill));
            dc.DrawRectangle(x, y, std::max(fw, FromDIP(2)), m_barH);
        }
    };

    // Sections scroll inside [m_pad, m_pad + viewH); the footer stays put.
    const int viewTop = m_pad;
    const int viewH   = SectionsViewHeight(sz.y);
    const bool overflow = m_sectionsH > viewH;
    ClampScroll(sz.y);
    dc.SetClippingRegion(0, viewTop, sz.x, viewH);
    int y = viewTop - m_scrollY;
    for (size_t i = 0; i < m_model.sections.size(); ++i) {
        const HudSection& s = m_model.sections[i];
        if (i > 0) {
            dc.SetPen(wxPen(m_theme.borderSubtle));
            dc.DrawLine(left, y + FromDIP(4), right, y + FromDIP(4));
            y += FromDIP(10);
        }

        int titleRoom = right - left;
        if (!s.rightText.empty()) {
            const wxString r = U8(s.rightText);
            dc.SetFont(m_font);
            const int rw = std::min(dc.GetTextExtent(r).x, (right - left) / 2);
            text(r, right - rw, y,
                 s.headerBar >= 0 && s.headerTone != HudRow::Good
                     ? ToneColour(s.headerTone) : (retro ? m_theme.mdCode : m_theme.textMuted), rw);
            titleRoom -= rw + m_gap;
        }
        dc.SetFont(m_bold);
        text(U8(s.title), left, y, retro ? LbInteractiveAccent(m_theme) : m_theme.textPrimary,
             std::max(1, titleRoom));
        dc.SetFont(m_font);
        y += m_lineH;

        if (s.headerBar >= 0) {
            bar(left, y + FromDIP(2), right - left, s.headerBar, ToneColour(s.headerTone));
            // Threshold tick (where old tool output starts being trimmed),
            // overhanging the bar so it reads against fill and track alike.
            if (s.headerMarker >= 0 && s.headerMarker <= 1 && right > left) {
                const int markerX = left + static_cast<int>((right - left - 1) * s.headerMarker);
                dc.SetPen(wxPen(retro ? m_theme.mdCode : m_theme.textMuted,
                                std::max(1, FromDIP(1))));
                dc.DrawLine(markerX, y, markerX, y + m_barH + FromDIP(4));
            }
            y += m_barH + FromDIP(8);
        }

        // Stacked bar: the parts side by side across the full width, in
        // model order, with a sliver of surface between neighbours.  A part
        // too small for its share still gets a visible sliver; the widest
        // one gives up the difference so the bar never overflows.
        if (!s.segments.empty()) {
            const int w   = right - left;
            const int gap = std::max(1, FromDIP(2));
            const int n   = static_cast<int>(s.segments.size());
            const int minW = std::max(2, FromDIP(3));
            std::vector<int> widths(n, 0);
            const int room = w - gap * (n - 1);
            if (room >= n * minW) {
                int used = 0, widest = 0;
                for (int k = 0; k < n; ++k) {
                    const double f = std::min(1.0, std::max(0.0, s.segments[k].frac));
                    widths[k] = std::max(minW, static_cast<int>(room * f + 0.5));
                    used += widths[k];
                    if (widths[k] > widths[widest]) widest = k;
                }
                widths[widest] = std::max(minW, widths[widest] - (used - room));
                dc.SetPen(*wxTRANSPARENT_PEN);
                int sx = left;
                for (int k = 0; k < n; ++k) {
                    dc.SetBrush(wxBrush(SegmentColour(s.segments[k].slot)));
                    dc.DrawRectangle(sx, y + FromDIP(2), widths[k], m_barH);
                    sx += widths[k] + gap;
                }
            }
            y += m_barH + FromDIP(8);
        }

        for (const HudRow& r : s.rows) {
            const wxColour vc = ToneColour(r.tone);
            // Legend rows: a swatch in the part's bar colour, then the
            // label in ordinary text colour (the swatch carries identity).
            int labelX = left;
            if (r.swatch >= 0) {
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.SetBrush(wxBrush(SegmentColour(r.swatch)));
                dc.DrawRectangle(left, y + (m_lineH - m_swatch) / 2, m_swatch, m_swatch);
                labelX += m_swatchW;
            }
            if (!r.label.empty())
                text(U8(r.label), labelX, y, m_theme.textMuted,
                     std::max(1, std::min(m_labelW - (labelX - left), right - labelX)));
            text(U8(r.value), valueX, y, vc, std::max(1, right - valueX));
            y += m_lineH;
        }
    }

    dc.DestroyClippingRegion();

    // Scroll thumb: a thin bar on the right edge, only when the sections
    // are taller than the panel.  Wheel over the panel scrolls.
    if (overflow && viewH > 0) {
        const int trackW = FromDIP(3);
        const int thumbH = std::max(FromDIP(16),
                                    viewH * viewH / std::max(1, m_sectionsH));
        const int maxScroll = std::max(1, m_sectionsH - viewH);
        const int thumbY = viewTop + (viewH - thumbH) * m_scrollY / maxScroll;
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(track));
        dc.DrawRectangle(sz.x - trackW - FromDIP(3), viewTop, trackW, viewH);
        dc.SetBrush(wxBrush(m_theme.textMuted));
        dc.DrawRectangle(sz.x - trackW - FromDIP(3), thumbY, trackW, thumbH);
    }

    // Footer actions: pinned to the bottom so they stay reachable while
    // the sections scroll.
    y = viewTop + viewH + FromDIP(10);
    dc.SetFont(m_font);
    int x = left;
    for (size_t i = 0; i < m_buttons.size(); ++i) {
        Button& b = m_buttons[i];
        const wxString label = (i == 0 && m_showCopied)
            ? wxString(retro ? "Copied" : "[ Copied ]") : b.label;
        const wxSize ext = dc.GetTextExtent(b.label);
        const int padX = retro ? FromDIP(8) : 0;
        const int padY = retro ? FromDIP(4) : 0;
        const int bw = ext.x + 2 * padX;
        const int bx = b.alignRight ? right - bw : x;
        b.rect = wxRect(bx, y, bw, m_lineH + 2 * padY);
        const bool hover = static_cast<int>(i) == m_hoverButton;
        if (retro) {
            dc.SetPen(wxPen(hover || i == 0 ? LbInteractiveAccent(m_theme) : m_theme.borderSubtle));
            dc.SetBrush(wxBrush(hover ? m_theme.modelPillBg : m_theme.bgInputField));
            dc.DrawRoundedRectangle(b.rect, FromDIP(4));
        }
        text(label, bx + padX, y + padY, hover || (retro && i == 0)
            ? LbInteractiveAccent(m_theme) : (retro ? m_theme.textPrimary : m_theme.textMuted));
        if (!b.alignRight) x += bw + m_gap;
    }
}

void ContextHud::OnMotion(wxMouseEvent& e)
{
    int hit = -1;
    for (size_t i = 0; i < m_buttons.size(); ++i)
        if (m_buttons[i].rect.Contains(e.GetPosition())) hit = static_cast<int>(i);
    if (hit != m_hoverButton) {
        m_hoverButton = hit;
        SetCursor(hit >= 0 ? wxCursor(wxCURSOR_HAND) : wxNullCursor);
        Refresh();
    }
    e.Skip();
}

void ContextHud::OnLeave(wxMouseEvent& e)
{
    if (m_hoverButton != -1) {
        m_hoverButton = -1;
        SetCursor(wxNullCursor);
        Refresh();
    }
    e.Skip();
}

void ContextHud::OnLeftUp(wxMouseEvent& e)
{
    for (const Button& b : m_buttons) {
        if (b.rect.Contains(e.GetPosition()) && b.action) {
            b.action();
            return;
        }
    }
    e.Skip();
}

#ifdef __WXMSW__
WXLRESULT ContextHud::MSWWindowProc(WXUINT msg, WXWPARAM wParam, WXLPARAM lParam)
{
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;   // clicks still delivered
    return wxPopupWindow::MSWWindowProc(msg, wParam, lParam);
}
#endif
