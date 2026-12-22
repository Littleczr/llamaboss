// ui_builder.cpp
#include "ui_builder.h"
#include "lb_ui_font.h"   // LbUiPt: macOS point-size parity
#include "widgets.h"
#include "chat_input_ctrl.h"
#include "theme.h"
#include "lb_icons.h"
#include "lb_scroll_rail.h"
#include "lb_web_look.h"
#include "lb_bongo_llama.h"

#include <wx/wrapsizer.h>
#include <algorithm>

namespace UIBuilder {

TopBarWidgets BuildTopBar(wxWindow* parent, wxBoxSizer* mainSizer,
                          const ThemeData& theme)
{
    TopBarWidgets w{};

    w.toolbarPanel = new wxPanel(parent, wxID_ANY);
    w.toolbarPanel->SetBackgroundColour(theme.bgToolbar);
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    // Equal expanding side columns center the model/thinking pair on the
    // window, independently of the different widths of the side controls.
    // At narrow widths the sizer respects each side's minimum to avoid overlap.
    auto* leftSizer = new wxBoxSizer(wxHORIZONTAL);
    auto* centerSizer = new wxBoxSizer(wxHORIZONTAL);
    auto* rightSizer = new wxBoxSizer(wxHORIZONTAL);
    rightSizer->AddStretchSpacer(1);

    // ── Left: Sidebar toggle + App title ──
    wxString hamburger = wxString::FromUTF8("\xE2\x98\xB0"); // ☰
    w.sidebarToggle = new wxButton(w.toolbarPanel, wxID_ANY, hamburger,
        wxDefaultPosition, wxSize(52, 44), wxBORDER_NONE);
    w.sidebarToggle->SetBackgroundColour(theme.bgToolbar);
    w.sidebarToggle->SetForegroundColour(theme.textMuted);
    w.sidebarToggle->SetToolTip("Toggle sidebar");
    wxFont hamburgerFont = w.sidebarToggle->GetFont();
    hamburgerFont.SetPointSize(LbUiPt(18));
    w.sidebarToggle->SetFont(hamburgerFont);
    w.sidebarToggle->SetCursor(wxCURSOR_HAND);
    leftSizer->Add(w.sidebarToggle, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);

    w.titleLabel = new wxStaticText(w.toolbarPanel, wxID_ANY, "LlamaBoss");
    w.titleLabel->SetForegroundColour(theme.textPrimary);
    wxFont titleFont = w.titleLabel->GetFont();
    titleFont.SetPointSize(LbUiPt(15));
    titleFont.SetWeight(wxFONTWEIGHT_BOLD);
    w.titleLabel->SetFont(titleFont);
    leftSizer->Add(w.titleLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 4);


    // ── Center: Model pill [ ● model-name · quant ] (clickable) ──
    // Bracket, status dot, model label, optional protocol chip, and
    // closing bracket are grouped into one centered clickable model
    // affordance. The brackets match the [ ... ] command language used
    // throughout the chrome.
    w.modelPill = new LbWebLook::RoundPanel(w.toolbarPanel);
    w.modelPill->SetBackgroundColour(theme.bgToolbar);
    w.modelPill->SetCursor(wxCURSOR_HAND);
    auto* pillSizer = new wxBoxSizer(wxHORIZONTAL);

    // Monospace font for the model label so the top bar keeps the
    // same terminal-like visual language as the status strip below.
    wxFont pillMonoFont(LbUiPt(12), wxFONTFAMILY_TELETYPE, wxFONTSTYLE_NORMAL,
                        wxFONTWEIGHT_NORMAL, false, LbMonoFaceName());

    // Opening bracket of the [ ... ] affordance, matching the bracket
    // language used elsewhere in the chrome ([ + attach ]).
    // Muted at rest; LlamaBoss.cpp recolors it to the interactive accent
    // on hover and binds it to the same click handler as the dot/label.
    w.modelPillLeftBracket = new wxStaticText(w.modelPill, wxID_ANY, "[");
    w.modelPillLeftBracket->SetForegroundColour(theme.textMuted);
    w.modelPillLeftBracket->SetCursor(wxCURSOR_HAND);
    w.modelPillLeftBracket->SetFont(pillMonoFont);
    pillSizer->Add(w.modelPillLeftBracket, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

    w.statusDot = new StatusDot(w.modelPill, 10);
    w.statusDot->SetCursor(wxCURSOR_HAND);
    pillSizer->Add(w.statusDot, 0, wxALIGN_CENTER_VERTICAL);

    w.modelLabel = new wxStaticText(
        w.modelPill,
        wxID_ANY,
        "loading...",
        wxDefaultPosition,
        wxSize(96, -1),
        wxST_ELLIPSIZE_MIDDLE | wxST_NO_AUTORESIZE
    );
    w.modelLabel->SetForegroundColour(theme.textPrimary);
    w.modelLabel->SetCursor(wxCURSOR_HAND);
    w.modelLabel->SetFont(pillMonoFont);
    pillSizer->Add(w.modelLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);

    // ── Protocol chip ──
    // Sits to the right of the model name showing "native" or "xml"
    // once tool-protocol detection has completed for the active
    // model.  Hidden until then, and hidden again across model
    // switches.  Updated by MyFrame::OnToolProtocolDetected.
    // Create the chip with a real initial string and a stable minimum
    // width. On wxWidgets/MSW, a wxStaticText created with an empty label
    // can keep a near-zero best size after SetLabel("native"), rendering as
    // a tiny blue vertical artifact in the top bar. The label is cleared
    // and hidden immediately below; UpdateProtocolChip() restores the text
    // once protocol detection completes.
    w.protocolChip = new wxStaticText(
        w.modelPill,
        wxID_ANY,
        "native",
        wxDefaultPosition,
        wxSize(64, -1),
        wxST_NO_AUTORESIZE
    );
    w.protocolChip->SetForegroundColour(theme.textMuted);
    wxFont chipFont = w.protocolChip->GetFont();
    chipFont.SetPointSize(LbUiPt(10));
    chipFont.SetWeight(wxFONTWEIGHT_NORMAL);
    w.protocolChip->SetFont(chipFont);
    w.protocolChip->SetMinSize(wxSize(64, -1));
    w.protocolChip->SetLabel("");
    w.protocolChip->Hide();
    pillSizer->Add(w.protocolChip, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);

    // ── Thinking chip ──
    // Per-conversation thinking override, rendered as a muted segment of
    // the model pill: "[ * model-name  . Auto ]".  Clicking it opens the
    // thinking popup menu (MyFrame binds it); clicking the rest of the
    // pill still opens the model picker.  The same six modes are also
    // reachable from the model picker's "Thinking" submenu.
    // "\xC2\xB7" == U+00B7 middle dot.  Created with a real label so
    // MSW gives it a sane best size (same quirk as the protocol chip).
    w.thinkingChip = new wxStaticText(w.modelPill, wxID_ANY,
        wxString::FromUTF8("\xC2\xB7 Auto"));
    w.thinkingChip->SetForegroundColour(theme.textMuted);
    w.thinkingChip->SetCursor(wxCURSOR_HAND);
    w.thinkingChip->SetFont(pillMonoFont);
    w.thinkingChip->SetName("Thinking mode for this conversation");
    w.thinkingChip->SetToolTip(
        "Thinking for this conversation; applies to the next message.\n"
        "Auto uses the model's default. Off requests no thinking.\n"
        "On enables thinking; Low, Medium and High request an effort level.\n"
        "Support depends on the model and provider. Local models treat effort levels as On.\n"
        "Click to change. Unavailable while a turn is running.");
    pillSizer->Add(w.thinkingChip, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);

    // Closing bracket. Sits after the (often hidden) protocol chip so the
    // readout reads "[ * model-name . Auto ]" normally and
    // "[ * model-name . quant  native ]" once protocol detection lands.
    w.modelPillRightBracket = new wxStaticText(w.modelPill, wxID_ANY, "]");
    w.modelPillRightBracket->SetForegroundColour(theme.textMuted);
    w.modelPillRightBracket->SetCursor(wxCURSOR_HAND);
    w.modelPillRightBracket->SetFont(pillMonoFont);
    pillSizer->Add(w.modelPillRightBracket, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);

    // Outer sizer only carries the web look's padding (0 in the classic bar).
    auto* pillOuter = new wxBoxSizer(wxVERTICAL);
    w.modelPillInner = pillOuter->Add(pillSizer, 1, wxEXPAND | wxALL, 0);
    w.modelPill->SetSizer(pillOuter);
    centerSizer->Add(w.modelPill, 0, wxALIGN_CENTER_VERTICAL);

    // ── Context meter (right side) ──
    // "ctx 18.2k/32k" occupancy readout for the model's context window.
    // Same terminal-style monospace and muted color as the model pill;
    // MyFrame::RefreshContextMeter() owns the label, color states
    // (amber past the elision threshold, red near the window cap), and
    // visibility (Settings → "Show context meter in the top bar").
    // Same MSW quirk as the protocol chip above: create with a
    // representative label so the control gets a real best size, then
    // clear and hide until the frame's first refresh.
    w.ctxMeter = new wxStaticText(
        w.toolbarPanel,
        wxID_ANY,
        "ctx 888.8k/888.8k \xc2\xb7" "elided",
        wxDefaultPosition,
        wxSize(190, -1),
        wxALIGN_RIGHT | wxST_NO_AUTORESIZE
    );
    w.ctxMeter->SetForegroundColour(theme.textMuted);
    w.ctxMeter->SetBackgroundColour(theme.bgToolbar);
    {
        wxFont meterFont(LbUiPt(10), wxFONTFAMILY_TELETYPE, wxFONTSTYLE_NORMAL,
                         wxFONTWEIGHT_NORMAL, false, LbMonoFaceName());
        w.ctxMeter->SetFont(meterFont);
    }
    w.ctxMeter->SetMinSize(wxSize(190, -1));
    w.ctxMeter->SetLabel("");
    w.ctxMeter->Hide();
    rightSizer->Add(w.ctxMeter, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);

    // ── Right: New Chat button ──
    w.newChatButton = new wxButton(w.toolbarPanel, wxID_ANY, "+",
        wxDefaultPosition, wxSize(48, 44), wxBORDER_NONE);
    w.newChatButton->SetBackgroundColour(theme.bgToolbar);
    w.newChatButton->SetForegroundColour(theme.textMuted);
    w.newChatButton->SetToolTip("New Chat (Ctrl+N)");
    wxFont newChatFont = w.newChatButton->GetFont();
    newChatFont.SetPointSize(LbUiPt(22));
    w.newChatButton->SetFont(newChatFont);
    w.newChatButton->SetCursor(wxCURSOR_HAND);
    rightSizer->Add(w.newChatButton, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

    // ── Right: Settings vector icon ──
    // Keep a text label for accessibility while displaying only the SVG.
    w.settingsButton = new wxButton(w.toolbarPanel, wxID_ANY, "Settings",
        wxDefaultPosition, w.toolbarPanel->FromDIP(wxSize(52, 44)),
        wxBORDER_NONE | wxBU_NOTEXT);
    w.settingsButton->SetName("Settings");
    w.settingsButton->SetToolTip("Settings");
    LbIcons::ApplyFlatButton(w.settingsButton, LbIcons::Id::Settings,
                             theme, theme.bgToolbar);
    w.settingsButton->SetCursor(wxCURSOR_HAND);
    rightSizer->Add(w.settingsButton, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 2);

    // ── Right: About info ──
    wxString infoChar = wxString::FromUTF8("\xE2\x93\x98"); // ⓘ
    w.aboutButton = new wxButton(w.toolbarPanel, wxID_ANY, infoChar,
        wxDefaultPosition, wxSize(48, 44), wxBORDER_NONE);
    w.aboutButton->SetBackgroundColour(theme.bgToolbar);
    w.aboutButton->SetForegroundColour(theme.textMuted);
    w.aboutButton->SetToolTip("About LlamaBoss");
    wxFont aboutFont = w.aboutButton->GetFont();
    aboutFont.SetPointSize(LbUiPt(18));
    w.aboutButton->SetFont(aboutFont);
    w.aboutButton->SetCursor(wxCURSOR_HAND);
    rightSizer->Add(w.aboutButton, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);

    sizer->Add(leftSizer, 1, wxEXPAND);
    sizer->Add(centerSizer, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(rightSizer, 1, wxEXPAND);
    w.toolbarPanel->SetSizer(sizer);
    mainSizer->Add(w.toolbarPanel, 0, wxEXPAND);

    // Separator line
    w.topSeparator = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    w.topSeparator->SetBackgroundColour(theme.borderSubtle);
    mainSizer->Add(w.topSeparator, 0, wxEXPAND);

    ApplyTopBarLook(w, theme);
    return w;
}

void ApplyTopBarLook(const TopBarWidgets& w, const ThemeData& theme)
{
    const bool web = theme.webLook;
    const int unit = w.modelPill->FromDIP(1);

    w.modelPill->SetBackgroundColour(web ? theme.bgInputField : theme.bgToolbar);
    w.modelPill->SetRounded(web ? 21 : 0, theme.borderSubtle);
    w.modelPillInner->SetFlag(wxEXPAND | wxALL);
    w.modelPillInner->SetBorder(web ? 11 * unit : 0);

    // The closing bracket doubles as the dropdown arrow: same click target,
    // same hover colour.
    w.modelPillLeftBracket->Show(!web);
    w.modelPillRightBracket->SetLabel(web ? wxString::FromUTF8("\xE2\x96\xBE")
                                          : wxString("]"));

    // Classic: the platform UI face, as built.  Web: the app's own mono.
    wxFont title = web
        ? wxFont(LbUiPt(13), wxFONTFAMILY_TELETYPE, wxFONTSTYLE_NORMAL,
                 wxFONTWEIGHT_BOLD, false, LbFace("Cascadia Mono"))
        : wxSystemSettings::GetFont(wxSYS_DEFAULT_GUI_FONT);
    if (!web) {
        title.SetPointSize(LbUiPt(15));
        title.SetWeight(wxFONTWEIGHT_BOLD);
    }
    w.titleLabel->SetFont(title);
    w.titleLabel->InvalidateBestSize();

    // Room above and below the rounded button.
    if (wxSizerItem* item = w.toolbarPanel->GetSizer()->GetItem(size_t(1))) {
        item->SetFlag(wxALIGN_CENTER_VERTICAL | wxTOP | wxBOTTOM);
        item->SetBorder(web ? 8 * unit : 0);
    }
    w.modelPill->Layout();
    w.toolbarPanel->Layout();
}

InputAreaWidgets BuildInputArea(wxWindow* parent, wxBoxSizer* parentSizer,
                                const ThemeData& theme)
{
    InputAreaWidgets w{};

    w.inputContainer = new wxPanel(parent, wxID_ANY);
    w.inputContainer->SetBackgroundColour(theme.bgInputArea);
    auto* outerSizer = new wxBoxSizer(wxVERTICAL);

    // Contextual separator above the input — doubles as a vertical drag
    // handle.  It starts hidden so the normal one-line composer stays clean;
    // MyFrame reveals it when the draft wraps or contains multiple lines.
    // 5px tall matches ConversationSidebar::BORDER_WIDTH, rotated 90°.
    w.inputSeparator = new wxPanel(w.inputContainer, wxID_ANY,
        wxDefaultPosition, wxSize(-1, 5));
    w.inputSeparator->SetBackgroundColour(theme.borderSubtle);
    w.inputSeparator->SetCursor(wxCursor(wxCURSOR_SIZENS));
    w.inputSeparator->SetToolTip("Drag to resize input area (double-click to reset)");
    w.inputSeparator->Hide();
    outerSizer->Add(w.inputSeparator, 0, wxEXPAND);

    // Input row: [📎] [TextInput] [Send/Stop]
    w.inputSizer = new wxBoxSizer(wxHORIZONTAL);

    // Attach button: a theme-aware vector paperclip, rendered at 24 DIPs.
    // Keep the text label for accessibility while displaying only the icon.
    w.attachButton = new wxButton(w.inputContainer, wxID_ANY, "Attach files",
        wxDefaultPosition, w.inputContainer->FromDIP(wxSize(58, 46)),
        wxBORDER_NONE | wxBU_NOTEXT);
    w.attachButton->SetName("Attach files");
    w.attachButton->SetToolTip("Attach files");
    LbIcons::ApplyFlatButton(w.attachButton, LbIcons::Id::Attach,
                             theme, theme.bgInputArea);
    w.attachButton->SetCursor(wxCURSOR_HAND);
    // Bottom-aligned (not centred): when thumbnails make the input card
    // taller, the buttons stay level with the text line, like Claude's
    // composer.  For a one-line composer this is identical to centring.
    w.inputSizer->Add(w.attachButton, 0, wxALIGN_BOTTOM | wxLEFT, 6);

    // Input card: the visible "box".  Attachment thumbnails go in a tray
    // at its top; the text field fills the rest.  Without attachments the
    // tray is hidden and the card looks exactly like the old bare field.
    w.inputCard = new LbWebLook::RoundPanel(w.inputContainer);
    w.inputCard->SetBackgroundColour(theme.bgInputField);
    auto* cardSizer = new wxBoxSizer(wxVERTICAL);

    w.attachTray = new wxPanel(w.inputCard, wxID_ANY);
    w.attachTray->SetBackgroundColour(theme.bgInputField);
    // NOT the default flags: wxWRAPSIZER_DEFAULT_FLAGS includes
    // wxEXTEND_LAST_ON_EACH_LINE, which stretches the last card on each row
    // across the full width of the (now full-width) tray.
    w.attachTraySizer = new wxWrapSizer(wxHORIZONTAL, wxREMOVE_LEADING_SPACES);
    w.attachTray->SetSizer(w.attachTraySizer);
    w.attachTray->Hide();
    cardSizer->Add(w.attachTray, 0, wxEXPAND | wxLEFT | wxTOP | wxRIGHT,
                   w.inputCard->FromDIP(8));

    // Text input field (ChatInputCtrl intercepts WM_PASTE for image clipboard).
    // It lives in a clip panel so MyFrame's LbScrollRail can push the native
    // vertical scrollbar out of view and draw the themed rail beside it,
    // like the transcript and sidebar.  The clip follows the control's min
    // height, so SetMinSize() auto-grow / drag-resize keep working.
    w.inputClip = new LbFollowClip(w.inputCard);
    w.inputClip->SetBackgroundColour(theme.bgInputField);
    w.userInputCtrl = new ChatInputCtrl(w.inputClip, wxID_ANY, wxEmptyString,
        wxDefaultPosition, wxDefaultSize,
        wxTE_PROCESS_ENTER | wxTE_MULTILINE | wxBORDER_NONE);
    w.userInputCtrl->SetBackgroundColour(theme.bgInputField);
    w.userInputCtrl->SetForegroundColour(theme.textPrimary);
    w.userInputCtrl->SetHint("Message...");
    w.inputClip->SetFollowed(w.userInputCtrl);
    w.inputFieldRow = new wxBoxSizer(wxHORIZONTAL);
    w.inputFieldRow->Add(w.inputClip, 1, wxEXPAND);
    cardSizer->Add(w.inputFieldRow, 1, wxEXPAND);
    w.inputCard->SetSizer(cardSizer);
    w.inputSizer->Add(w.inputCard, 1, wxEXPAND | wxTOP | wxBOTTOM, 6);

    // Send button — the primary action
    w.sendButton = new wxButton(w.inputContainer, wxID_ANY, "Send",
        wxDefaultPosition, wxSize(76, 36), wxBORDER_NONE);
    w.sendButton->SetBackgroundColour(theme.accentButton);
    w.sendButton->SetForegroundColour(theme.accentButtonText);
    wxFont btnFont = w.sendButton->GetFont();
    btnFont.SetPointSize(LbUiPt(11));
    btnFont.SetWeight(wxFONTWEIGHT_MEDIUM);
    w.sendButton->SetFont(btnFont);
    // Send/Stop share one bottom-aligned column.  The bottom border centres
    // the 36 px button against the attach button's height, so a one-line
    // composer looks exactly as it did with wxALIGN_CENTER_VERTICAL (at any
    // DPI), while a taller card keeps the button beside the text line.
    const int actionPad = std::max(0,
        (w.attachButton->GetSize().y - w.sendButton->GetSize().y) / 2);
    auto* actionCol = new wxBoxSizer(wxVERTICAL);
    actionCol->Add(w.sendButton, 0, wxBOTTOM, actionPad);

    // Stop button — red, hidden by default, replaces Send
    w.stopButton = new wxButton(w.inputContainer, wxID_ANY, "Stop",
        wxDefaultPosition, wxSize(76, 36), wxBORDER_NONE);
    w.stopButton->SetBackgroundColour(theme.stopButton);
    w.stopButton->SetForegroundColour(theme.stopButtonText);
    w.stopButton->SetFont(btnFont);
    w.stopButton->Hide();
    actionCol->Add(w.stopButton, 0, wxBOTTOM, actionPad);
    w.inputSizer->Add(actionCol, 0, wxALIGN_BOTTOM | wxLEFT | wxRIGHT, 6);

    outerSizer->Add(w.inputSizer, 0, wxEXPAND | wxALL, 4);
    w.outerSizer = outerSizer;
    w.cardSizer  = cardSizer;
    w.actionCol  = actionCol;
    w.inputContainer->SetSizer(outerSizer);
    parentSizer->Add(w.inputContainer, 0, wxEXPAND);

    return w;
}

static void SyncActionButtons(Composer& c)
{
    const bool web = c.controlRow != nullptr;
    c.ia.sendButton->Show(!web && !c.showStop);
    c.ia.stopButton->Show(!web && c.showStop);
    c.ia.sendButton->SetLabel(c.sendQueued ? "Queued" : "Send");
    c.ia.sendButton->Enable(!c.sendQueued);
    if (!c.action) return;
    c.action->Show(web);
    c.action->SetStop(c.showStop);
    c.action->Enable(c.showStop || !c.sendQueued);
    const wxString text = c.showStop ? "Stop"
        : c.sendQueued ? "Queued: sends when the model is ready" : "Send (Enter)";
    c.action->SetName(c.showStop ? "Stop" : "Send");
    if (c.action->GetToolTipText() != text) c.action->SetToolTip(text);
}

void SetComposerStop(Composer& c, bool stop)
{
    c.showStop = stop;
    SyncActionButtons(c);
}

void SetSendQueued(Composer& c, bool queued)
{
    c.sendQueued = queued;
    SyncActionButtons(c);
}

void ApplyComposerLook(Composer& c, const ThemeData& theme)
{
    InputAreaWidgets& w = c.ia;
    if (!w.inputCard || !c.agentButton || !c.strip) return;
    const bool web = theme.webLook;
    wxWindow* const movable[] = { w.attachButton, c.agentButton };
    const auto dip = [&](int v) { return w.inputCard->FromDIP(v); };

    if (!c.action) {
        c.action = new LbWebLook::ActionButton(w.inputCard);
        c.action->Hide();
        c.action->Bind(wxEVT_BUTTON, [stop = w.stopButton, send = w.sendButton,
                                      action = c.action](wxCommandEvent&) {
            // Hand the click to the classic button, so there is one handler.
            wxButton* target = action->IsStop() ? stop : send;
            wxCommandEvent click(wxEVT_BUTTON, target->GetId());
            click.SetEventObject(target);
            target->GetEventHandler()->ProcessEvent(click);
        });
    }

    if (web && !c.controlRow) {
        w.inputSizer->Detach(w.attachButton);
        w.inputSizer->Detach(c.agentCol);
        w.actionCol->ShowItems(false);
        c.stripHomeSizer->Detach(c.strip);
        for (wxWindow* win : movable) win->Reparent(w.inputCard);
        c.strip->Reparent(w.inputCard);

        c.controlRow = new wxBoxSizer(wxHORIZONTAL);
        c.controlRow->Add(w.attachButton, 0, wxALIGN_CENTER_VERTICAL);
        c.controlRow->Add(c.agentCol, 0, wxALIGN_CENTER_VERTICAL);
        c.controlRow->Add(c.strip, 1, wxALIGN_CENTER_VERTICAL);
        c.controlRow->Add(c.action, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, dip(6));
        w.cardSizer->Add(c.controlRow, 0,
                         wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, dip(8));
        w.outerSizer->AddSpacer(dip(16));        // space below the card
    }
    else if (!web && c.controlRow) {
        c.controlRow->Detach(w.attachButton);
        c.controlRow->Detach(c.agentCol);
        c.controlRow->Detach(c.strip);
        c.controlRow->Detach(c.action);
        w.cardSizer->Detach(c.controlRow);
        w.outerSizer->Remove(static_cast<int>(w.outerSizer->GetItemCount()) - 1);
        delete c.controlRow;
        c.controlRow = nullptr;

        for (wxWindow* win : movable) win->Reparent(w.inputContainer);
        c.strip->Reparent(c.stripHome);
        w.inputSizer->Insert(0, w.attachButton, 0, wxALIGN_BOTTOM | wxLEFT, 6);
        w.inputSizer->Insert(1, c.agentCol, 0, wxALIGN_BOTTOM | wxLEFT, 4);
        c.stripHomeSizer->Insert(c.stripHomeIndex, c.strip, 0, wxEXPAND);
    }

    // ── Send / Stop ──
    w.sendButton->SetBackgroundColour(theme.accentButton);
    w.sendButton->SetForegroundColour(theme.accentButtonText);
    w.stopButton->SetBackgroundColour(theme.stopButton);
    w.stopButton->SetForegroundColour(theme.stopButtonText);
    c.action->SetPalette(theme.accentButton, theme.accentButtonText,
                         theme.stopButton, theme.stopButtonText);
    SyncActionButtons(c);

    // Classic pads this button to line up with the text line; in the
    // control row everything is simply centred.
    const int attachH = w.attachButton->GetSize().y;
    c.agentCol->GetItem(size_t(0))->SetBorder(
        web ? 0 : std::max(0, (attachH - c.agentButton->GetSize().y) / 2));

    // ── Card ──
    w.inputContainer->SetBackgroundColour(web ? theme.bgMain : theme.bgInputArea);
    w.inputCard->SetBackgroundColour(theme.bgInputField);
    w.inputCard->SetRounded(web ? 14 : 0, theme.borderSubtle);
    if (wxSizerItem* card = w.inputSizer->GetItem(w.inputCard))
        card->SetBorder(web ? 0 : 6);   // the web card meets the llama's keyboard
    if (wxSizerItem* field = w.cardSizer->GetItem(w.inputFieldRow)) {
        field->SetFlag(web ? (wxEXPAND | wxLEFT | wxRIGHT | wxTOP) : wxEXPAND);
        field->SetBorder(web ? dip(14) : 0);
    }
    if (!web) {
        if (wxSizerItem* row = w.outerSizer->GetItem(w.inputSizer)) {
            row->SetFlag(wxEXPAND | wxALL);
            row->SetBorder(4);
        }
        if (wxSizerItem* handle = w.outerSizer->GetItem(w.inputSeparator)) {
            handle->SetFlag(wxEXPAND);
            handle->SetBorder(0);
        }
    }
    // Left end of the composer; CentreComposer moves it with the web column.
    if (c.mascot && !web) c.mascot->SetInset(dip(24));
    w.inputContainer->Layout();
    w.inputCard->Layout();
}

int CentreComposer(Composer& c, int columnPx)
{
    if (!c.controlRow) return -1;
    InputAreaWidgets& w = c.ia;
    // Measure what the transcript measures: the panel without its left
    // border (8 px) and scroll rail (8 DIP), so both columns line up.
    const int rail = w.inputContainer->FromDIP(8);
    const int side = 8 + LbWebLook::SideMargin(
        w.inputContainer->GetClientSize().x - 8 - rail, columnPx,
        w.inputContainer->FromDIP(12));
    if (c.mascot) c.mascot->SetInset(side + w.inputContainer->FromDIP(24));
    wxSizerItem* row    = w.outerSizer->GetItem(w.inputSizer);
    wxSizerItem* handle = w.outerSizer->GetItem(w.inputSeparator);
    if (row && row->GetBorder() != side) {
        row->SetFlag(wxEXPAND | wxLEFT | wxRIGHT);
        row->SetBorder(side);
        if (handle) {
            handle->SetFlag(wxEXPAND | wxLEFT | wxRIGHT);
            handle->SetBorder(side);
        }
        w.inputContainer->Layout();
    }
    return side;
}

} // namespace UIBuilder
