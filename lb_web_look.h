// lb_web_look.h
// Shared pieces of the "LlamaBoss" theme's modern web look: antialiased
// rounded shapes, a rounded container panel, and the shared column width of
// the transcript and composer.
//
// Everything here is switched by ThemeData::webLook.  Themes that leave the
// flag off never take these paths and draw exactly as before.
#pragma once

#include <wx/wx.h>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <algorithm>
#include <memory>

namespace LbWebLook {

// Fills (and optionally outlines) a rounded rectangle.  GDI's own
// DrawRoundedRectangle has jagged corners, so this goes through
// wxGraphicsContext and only falls back to the DC if none is available.
inline void DrawRound(wxDC& dc, const wxRect& r, double radius,
                      const wxColour& fill, const wxColour& border = wxNullColour)
{
    if (r.width <= 0 || r.height <= 0) return;
    std::unique_ptr<wxGraphicsContext> gc(
        wxGraphicsContext::CreateFromUnknownDC(dc));
    if (!gc) {
        dc.SetBrush(fill.IsOk() ? wxBrush(fill) : *wxTRANSPARENT_BRUSH);
        dc.SetPen(border.IsOk() ? wxPen(border) : *wxTRANSPARENT_PEN);
        dc.DrawRoundedRectangle(r, radius);
        return;
    }
    radius = std::min(radius, std::min(r.width, r.height) / 2.0);
    // Border first as a full shape, then the fill inset by one pixel: crisp
    // on every renderer, with no half-pixel pen offsets to get wrong.
    gc->SetPen(*wxTRANSPARENT_PEN);
    double inset = 0.0;
    if (border.IsOk()) {
        gc->SetBrush(wxBrush(border));
        gc->DrawRoundedRectangle(r.x, r.y, r.width, r.height, radius);
        inset = 1.0;
    }
    if (fill.IsOk()) {
        gc->SetBrush(wxBrush(fill));
        gc->DrawRoundedRectangle(r.x + inset, r.y + inset,
                                 r.width - 2 * inset, r.height - 2 * inset,
                                 std::max(0.0, radius - inset));
    }
}

// Minimum width of the centred reading column (SideMargin lets it grow with
// the window).  Code boxes in replies are 72 cells
// wide, so the column always holds at least 76 characters of the chat font;
// larger font sizes widen it instead of wrapping the box borders.
inline int ColumnWidth(const wxWindow* window, const wxFont& chatFont)
{
    if (!window) return 832;
    int charW = 0, charH = 0;
    window->GetTextExtent("0000000000", &charW, &charH, nullptr, nullptr, &chatFont);
    return std::max(window->FromDIP(832), charW * 76 / 10);
}

// Side margin that centres the column in `total` px.  The column takes 84% of
// the space and never less than `column` px.
inline int SideMargin(int total, int column, int minimum)
{
    column = std::max(column, total * 84 / 100);
    return std::max(minimum, (total - column) / 2);
}

// A panel that can draw itself as a rounded, outlined surface.  Its
// background colour stays the fill colour, so labels and buttons placed on
// it blend in.  Until SetRounded() is called it is a plain flat panel.
class RoundPanel : public wxPanel
{
public:
    explicit RoundPanel(wxWindow* parent)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                  wxTAB_TRAVERSAL | wxBORDER_NONE | wxCLIP_CHILDREN |
                      wxFULL_REPAINT_ON_RESIZE)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) { Paint(); });
    }

    // radiusDip <= 0 returns the panel to a flat rectangle.
    void SetRounded(int radiusDip, const wxColour& border)
    {
        m_radiusDip = radiusDip;
        m_border = border;
        Refresh();
    }

private:
    void Paint()
    {
        wxAutoBufferedPaintDC dc(this);
        const bool round = m_radiusDip > 0;
        dc.SetBackground(wxBrush(round && GetParent()
            ? GetParent()->GetBackgroundColour() : GetBackgroundColour()));
        dc.Clear();
        if (round)
            DrawRound(dc, GetClientRect(), FromDIP(m_radiusDip),
                      GetBackgroundColour(), m_border);
    }

    int      m_radiusDip = 0;
    wxColour m_border;
};

// Send / Stop as one rounded tile with a symbol.  Emits wxEVT_BUTTON.
class ActionButton : public wxControl
{
public:
    explicit ActionButton(wxWindow* parent)
        : wxControl(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                    wxBORDER_NONE)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetInitialSize(FromDIP(wxSize(40, 40)));
        SetCursor(wxCURSOR_HAND);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) { Paint(); });
        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent&) { m_hover = true;  Refresh(); });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) { m_hover = false; Refresh(); });
        Bind(wxEVT_SET_FOCUS,  [this](wxFocusEvent& e) { Refresh(); e.Skip(); });
        Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& e) { Refresh(); e.Skip(); });
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&) { m_pressed = true; Refresh(); });
        Bind(wxEVT_LEFT_DCLICK, [this](wxMouseEvent&) { m_pressed = true; Refresh(); });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent&) {
            const bool click = m_pressed && m_hover;
            m_pressed = false;
            Refresh();
            if (click) Click();
        });
        Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent& e) {
            const int k = e.GetKeyCode();
            if (k == WXK_RETURN || k == WXK_NUMPAD_ENTER || k == WXK_SPACE) Click();
            else e.Skip();
        });
    }

    void SetPalette(const wxColour& send, const wxColour& sendInk,
                    const wxColour& stop, const wxColour& stopInk)
    {
        m_send = send; m_sendInk = sendInk; m_stop = stop; m_stopInk = stopInk;
        Refresh();
    }
    void SetStop(bool stop)
    {
        // A press that began on Send must never land on Stop, or the reverse.
        if (m_isStop != stop) m_pressed = false;
        m_isStop = stop;
        Refresh();
    }
    bool IsStop() const { return m_isStop; }

private:
    void Click()
    {
        if (!IsEnabled()) return;
        wxCommandEvent e(wxEVT_BUTTON, GetId());
        e.SetEventObject(this);
        ProcessWindowEvent(e);
    }
    void Paint()
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour surface = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(surface));
        dc.Clear();
        wxColour tile = m_isStop ? m_stop : m_send;
        wxColour ink  = m_isStop ? m_stopInk : m_sendInk;
        if (!IsEnabled()) {
            tile = wxColour((tile.Red()   + 2 * surface.Red())   / 3,
                            (tile.Green() + 2 * surface.Green()) / 3,
                            (tile.Blue()  + 2 * surface.Blue())  / 3);
        }
        else if (m_pressed) tile = tile.ChangeLightness(88);
        else if (m_hover)   tile = tile.ChangeLightness(112);
        const wxRect r = GetClientRect();
        DrawRound(dc, r, FromDIP(10), tile,
                  HasFocus() ? tile.ChangeLightness(150) : wxNullColour);

        std::unique_ptr<wxGraphicsContext> gc(
            wxGraphicsContext::CreateFromUnknownDC(dc));
        if (!gc) return;
        const double u = r.width / 40.0, cx = r.width / 2.0, cy = r.height / 2.0;
        if (m_isStop) {
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(ink));
            gc->DrawRoundedRectangle(cx - 5.5 * u, cy - 5.5 * u, 11 * u, 11 * u, 2 * u);
            return;
        }
        gc->SetPen(wxPen(ink, std::max(2, static_cast<int>(2 * u))));
        wxGraphicsPath p = gc->CreatePath();
        p.MoveToPoint(cx, cy + 7 * u);
        p.AddLineToPoint(cx, cy - 6 * u);
        p.MoveToPoint(cx - 5.5 * u, cy - 0.5 * u);
        p.AddLineToPoint(cx, cy - 6 * u);
        p.AddLineToPoint(cx + 5.5 * u, cy - 0.5 * u);
        gc->StrokePath(p);
    }

    wxColour m_send, m_sendInk, m_stop, m_stopInk;
    bool m_isStop = false, m_hover = false, m_pressed = false;
};

} // namespace LbWebLook
