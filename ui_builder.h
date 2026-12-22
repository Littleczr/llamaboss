// ui_builder.h
// Pure UI construction helpers extracted from MyFrame.
// These functions create and lay out widgets, returning
// structs of pointers that the caller stores in its members.
#pragma once

#include <wx/wx.h>

class StatusDot;
class ChatInputCtrl;
class LbFollowClip;   // lb_scroll_rail.h
struct ThemeData;
class BongoLlama;     // lb_bongo_llama.h
namespace LbWebLook { class RoundPanel; class ActionButton; }   // lb_web_look.h

namespace UIBuilder {

// ─── Top bar result ──────────────────────────────────────────────
struct TopBarWidgets {
    wxPanel*       toolbarPanel;
    wxStaticText*  titleLabel;
    LbWebLook::RoundPanel* modelPill;
    wxSizerItem*   modelPillInner;         // padding inside the pill (web look)
    wxStaticText*  modelPillLeftBracket;   // "[" — recolored on hover
    wxStaticText*  modelLabel;
    wxStaticText*  modelPillRightBracket;  // "]" — recolored on hover
    StatusDot*     statusDot;
    wxStaticText*  protocolChip;  // "native" / "xml" / hidden
    wxStaticText*  thinkingChip;  // ". Auto" segment inside the model pill; per-conversation /think override
    wxStaticText*  ctxMeter;      // context occupancy readout ("ctx 18.2k/32k")
    wxButton*      sidebarToggle;
    wxButton*      newChatButton;
    wxButton*      settingsButton;
    wxButton*      aboutButton;
    wxPanel*       topSeparator;
};

// Creates the toolbar panel with sidebar toggle, title, model pill,
// new-chat / settings / about buttons, and a bottom separator.
// Appends everything to |mainSizer|.
TopBarWidgets BuildTopBar(wxWindow* parent, wxBoxSizer* mainSizer,
                          const ThemeData& theme);

// Shape of the top bar for the theme's look: the bracketed model readout, or
// a rounded model button.  Colours are the caller's job; call it after a
// theme change and once after building.
void ApplyTopBarLook(const TopBarWidgets& w, const ThemeData& theme);

// ─── Input area result ───────────────────────────────────────────
struct InputAreaWidgets {
    wxPanel*       inputContainer;
    wxPanel*       inputSeparator;
    ChatInputCtrl* userInputCtrl;
    wxButton*      sendButton;
    wxButton*      stopButton;
    wxButton*      attachButton;
    wxBoxSizer*    inputSizer;
    // Composer scroll rail support (lb_scroll_rail.h): the text control sits
    // in inputClip; MyFrame adds its LbScrollRail to inputFieldRow.
    LbFollowClip*  inputClip;
    wxBoxSizer*    inputFieldRow;
    // The input "card": one bgInputField surface holding the pending-
    // attachment tray (top, hidden until something is queued) and the
    // text field row (bottom) -- thumbnails sit INSIDE the input box,
    // like Claude's composer.  inputFieldRow's windows (clip + MyFrame's
    // scroll rail) must be children of inputCard.
    LbWebLook::RoundPanel* inputCard;
    wxBoxSizer*    outerSizer;
    wxBoxSizer*    cardSizer;
    wxBoxSizer*    actionCol;      // Send / Stop
    wxPanel*       attachTray;
    wxSizer*       attachTraySizer;
};

// Creates the input row: [📎] [TextInput] [Send/Stop].
// Appends everything to |parentSizer| (the right-panel sizer).
InputAreaWidgets BuildInputArea(wxWindow* parent, wxBoxSizer* parentSizer,
                                const ThemeData& theme);

// ─── Composer look ───────────────────────────────────────────────
// Classic: [attach][agent][ input card ][Send], with the Project / Skills
// strip under the top bar.  Web look: everything sits inside one rounded
// card, controls in a row under the text, centred with the transcript.
// The same widgets are moved between the two, so bindings and state stay.
struct Composer {
    InputAreaWidgets ia{};
    wxButton*   agentButton = nullptr;
    wxBoxSizer* agentCol    = nullptr;
    wxWindow*   strip       = nullptr;   // ProjectStatusStrip panel
    wxWindow*   stripHome   = nullptr;   // its classic parent and slot
    wxSizer*    stripHomeSizer = nullptr;
    size_t      stripHomeIndex = 0;
    wxBoxSizer* controlRow  = nullptr;   // exists only in the web look
    LbWebLook::ActionButton* action = nullptr;  // web look's Send / Stop
    BongoLlama* mascot      = nullptr;   // typing llama, on the composer's top edge
    bool        sendQueued  = false;
    bool        showStop    = false;
};
void ApplyComposerLook(Composer& c, const ThemeData& theme);

// Send <-> Stop, and Send <-> "Queued" (message waiting for a model load).
// Both keep the classic buttons and the web look's single button in step.
void SetComposerStop(Composer& c, bool stop);
void SetSendQueued(Composer& c, bool queued);

// Keeps the web-look card centred.  columnPx is LbWebLook::ColumnWidth().
// Returns the side margin used; no-op returning -1 in the classic layout.
int CentreComposer(Composer& c, int columnPx);

} // namespace UIBuilder
