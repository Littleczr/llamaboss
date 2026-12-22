// lb_tool_card.h
// One-line header of a tool card in the web look:
//
//   >_ PowerShell  $body=@{model='...                exit 0   4.29s   >
//
// It is a single rich-text object that draws itself, so the command can be
// cut to the available width and the status tags stay right-aligned at any
// window size.  In the document it occupies one character position, which
// means opening or closing a card never shifts text through label changes.
// The card's surface and border are painted by ChatDisplayCtrl, which knows
// how many paragraphs belong to the card.
#pragma once

#include <wx/wx.h>
#include <wx/richtext/richtextbuffer.h>
#include <algorithm>
#include <vector>
#include "lb_web_look.h"

class LbToolCardHeader : public wxRichTextObject
{
public:
    // wxWidgets 3.3 measures through a read-only DC; 3.2 uses wxDC.
#if wxCHECK_VERSION(3, 3, 0)
    using MeasureDC = wxReadOnlyDC;
#else
    using MeasureDC = wxDC;
#endif

    enum class Tone { Neutral, Good, Bad };
    struct Tag { wxString text; Tone tone = Tone::Neutral; };

    struct Data {
        wxString icon, name, command;
        std::vector<Tag> tags;
        bool expandable = false;
        bool expanded   = false;
        wxFont font;                 // chat font; name is drawn bold
        wxFont tagFont;              // smaller, for the tags
        wxColour surface, text, muted, good, bad;
        int unit = 1;                // FromDIP(1) scale helper: px per 4 DIP
        int height = 46;             // px
    };

    explicit LbToolCardHeader(wxRichTextObject* parent = nullptr)
        : wxRichTextObject(parent) {}
    explicit LbToolCardHeader(const Data& d) : wxRichTextObject(nullptr), m_d(d) {}

    void SetWidth(int px) { m_width = std::max(1, px); }
    void SetExpanded(bool on) { m_d.expanded = on; }

    // ── wxRichTextObject ────────────────────────────────────────
    bool Layout(MeasureDC&, wxRichTextDrawingContext&, const wxRect& rect,
                const wxRect&, int) override
    {
        const wxSize size(m_width, m_d.height);
        SetCachedSize(size);
        SetMaxSize(size);
        SetMinSize(size);
        SetPosition(rect.GetPosition());
        SetDescent(0);
        return true;
    }

    bool GetRangeSize(const wxRichTextRange& range, wxSize& size, int& descent,
                      MeasureDC&, wxRichTextDrawingContext&, int,
                      const wxPoint& = wxPoint(0, 0),
                      const wxSize& = wxDefaultSize,
                      wxArrayInt* partialExtents = nullptr) const override
    {
        if (!range.IsWithin(GetRange())) return false;
        size = wxSize(m_width, m_d.height);
        descent = 0;
        // Same bookkeeping as wxRichTextImage: one cumulative extent for
        // the single position this object occupies.
        if (partialExtents) {
            const int last = partialExtents->GetCount() > 0
                ? partialExtents->Last() : 0;
            partialExtents->Add(last + m_width);
        }
        return true;
    }

    bool Draw(wxDC& dc, wxRichTextDrawingContext&, const wxRichTextRange&,
              const wxRichTextSelection&, const wxRect& rect, int, int) override
    {
        const int u = m_d.unit;                    // 4 DIP
        const wxRect r(rect.x, rect.y, m_width, m_d.height);
        const auto textY = [&](int h) { return r.y + (r.height - h) / 2; };
        dc.SetBackgroundMode(wxBRUSHSTYLE_TRANSPARENT);

        // Right side first: chevron, then tags right to left.
        int right = r.GetRight() + 1 - 4 * u;
        if (m_d.expandable) {
            DrawChevron(dc, right - u, r.y + r.height / 2, u);
            right -= 6 * u;
        }

        dc.SetFont(m_d.tagFont);
        std::vector<Tag> tags = m_d.tags;
        const auto tagWidth = [&](const Tag& t) {
            return dc.GetTextExtent(t.text).x + 4 * u;
        };
        const auto total = [&]() {
            int w = 0;
            for (const Tag& t : tags) w += tagWidth(t) + 2 * u;
            return w;
        };
        // Leave at least half the card for the command: drop middle tags
        // first.  The full list is shown when the card is open.
        while (tags.size() > 2 && total() > r.width / 2)
            tags.erase(tags.end() - 2);
        for (auto it = tags.rbegin(); it != tags.rend(); ++it) {
            const wxSize ts = dc.GetTextExtent(it->text);
            const wxRect pill(right - ts.x - 4 * u, textY(ts.y + u),
                              ts.x + 4 * u, ts.y + u);
            const wxColour ink = it->tone == Tone::Good ? m_d.good
                               : it->tone == Tone::Bad  ? m_d.bad : m_d.muted;
            LbWebLook::DrawRound(dc, pill, 1.5 * u, Mix(m_d.surface, ink, 18));
            dc.SetTextForeground(ink);
            dc.DrawText(it->text, pill.x + 2 * u, textY(ts.y));
            right = pill.x - 2 * u;
        }

        // Left side: icon, tool name, then as much of the command as fits.
        int x = r.x + 4 * u;
        dc.SetFont(m_d.font);
        dc.SetTextForeground(m_d.muted);
        if (!m_d.icon.empty()) {
            const wxSize is = dc.GetTextExtent(m_d.icon);
            dc.DrawText(m_d.icon, x, textY(is.y));
            x += is.x + 2 * u;
        }
        dc.SetFont(m_d.font.Bold());
        dc.SetTextForeground(m_d.text);
        const wxString name = wxControl::Ellipsize(
            m_d.name, dc, wxELLIPSIZE_END, std::max(u, right - x - 2 * u),
            wxELLIPSIZE_FLAGS_NONE);
        const wxSize ns = dc.GetTextExtent(name);
        dc.DrawText(name, x, textY(ns.y));
        x += ns.x + 3 * u;

        const int room = right - x - 2 * u;
        if (!m_d.command.empty() && room > 8 * u) {
            dc.SetFont(m_d.font);
            dc.SetTextForeground(m_d.muted);
            const wxString cmd = wxControl::Ellipsize(
                m_d.command, dc, wxELLIPSIZE_END, room, wxELLIPSIZE_FLAGS_NONE);
            dc.DrawText(cmd, x, textY(dc.GetTextExtent(cmd).y));
        }
        return true;
    }

    // Copying a selection across a card yields readable text.
    wxString GetTextForRange(const wxRichTextRange&) const override
    {
        wxString s = m_d.name;
        for (const Tag& t : m_d.tags)
            s += wxString::FromUTF8("  \xC2\xB7  ") + t.text;
        if (!m_d.command.empty()) s += "\n> " + m_d.command;
        return s;
    }

    bool IsEmpty() const override { return false; }
    bool UsesParagraphAttributes() const override { return false; }
    wxString GetXMLNodeName() const override { return "lbtoolcard"; }

    wxRichTextObject* Clone() const override
    {
        auto* copy = new LbToolCardHeader(m_d);
        copy->Copy(*this);           // base: range, size, attributes
        copy->m_width = m_width;
        return copy;
    }

private:
    static wxColour Mix(const wxColour& a, const wxColour& b, int pct)
    {
        const auto ch = [pct](int x, int y) {
            return static_cast<unsigned char>((x * (100 - pct) + y * pct + 50) / 100);
        };
        return wxColour(ch(a.Red(), b.Red()), ch(a.Green(), b.Green()),
                        ch(a.Blue(), b.Blue()));
    }

    void DrawChevron(wxDC& dc, int tipX, int midY, int u) const
    {
        std::unique_ptr<wxGraphicsContext> gc(
            wxGraphicsContext::CreateFromUnknownDC(dc));
        if (!gc) return;
        gc->SetPen(wxPen(m_d.muted, std::max(1, u / 3)));
        wxGraphicsPath p = gc->CreatePath();
        if (m_d.expanded) {          // v
            p.MoveToPoint(tipX - 2.0 * u, midY - 0.5 * u);
            p.AddLineToPoint(tipX - 1.0 * u, midY + 0.5 * u);
            p.AddLineToPoint(tipX, midY - 0.5 * u);
        } else {                     // >
            p.MoveToPoint(tipX - 1.5 * u, midY - 1.0 * u);
            p.AddLineToPoint(tipX - 0.5 * u, midY);
            p.AddLineToPoint(tipX - 1.5 * u, midY + 1.0 * u);
        }
        gc->StrokePath(p);
    }

    Data m_d;
    int  m_width = 200;
};
