// app_state.cpp
#include "app_state.h"
#include "lb_ui_font.h"   // LbUiPt: macOS point-size parity
#include "secrets_store.h"
#include "endpoint_store.h"
#include "server_manager.h"   // for ServerConfig (MakeServerConfig)

// wxWidgets headers
#include <wx/fileconf.h>
#include <wx/icon.h>
#include <wx/display.h>

// Poco headers
#include <Poco/FileChannel.h>
#include <Poco/PatternFormatter.h>
#include <Poco/FormattingChannel.h>
#include <Poco/AutoPtr.h>
#include <Poco/Channel.h>
#include <Poco/Message.h>

// Configuration constants
const char* AppState::CONFIG_APP_NAME = "LlamaBoss";
const char* AppState::CONFIG_MODEL_KEY = "Model";
const char* AppState::CONFIG_API_URL_KEY = "ApiBaseUrl";
const char* AppState::CONFIG_THEME_KEY = "Theme";
const char* AppState::CONFIG_CTX_SIZE_KEY = "ContextLength";
const char* AppState::CONFIG_FONT_SIZE_KEY = "ChatFontSize";
const char* AppState::CONFIG_AGENT_DEFAULT_ON_KEY = "AgentDefaultOn";
const char* AppState::CONFIG_CONTEXT_METER_KEY = "ContextMeterOn";
const char* AppState::CONFIG_CONTEXT_HUD_OPEN_KEY = "ContextHudOpen";
const char* AppState::CONFIG_TYPING_LLAMA_KEY = "TypingLlama";
const char* AppState::CONFIG_KV_CACHE_Q8_KEY = "KvCacheQ8";
const char* AppState::CONFIG_MTP_ENABLED_KEY = "MtpEnabled";
const char* AppState::CONFIG_AGENT_MAX_TOOL_STEPS_KEY = "AgentMaxToolSteps";
const char* AppState::CONFIG_FIRST_RUN_KEY = "FirstRunCompleted";
const char* AppState::CONFIG_LAST_SELECTION_KEY = "LastSelection";

AppState::AppState()
    : m_currentModel("")
    , m_currentApiUrl("")
    , m_defaultModel("")                           // No default — set from GGUF scan
    , m_defaultApiUrl("http://127.0.0.1:8384")     // llama-server default port
    , m_logger(nullptr)
{
    SetDefaults();
}

AppState::~AppState()
{
    // Never let logging throw out of a destructor: if this dtor runs
    // during stack unwinding (e.g. MyFrame's ctor aborting because
    // Initialize() failed) a second in-flight exception means
    // std::terminate and an anonymous CRT abort() dialog.  The
    // swallowing channel below makes Poco log calls non-throwing
    // anyway; this is the belt-and-suspenders layer for the one place
    // a throw is fatal by language rule rather than merely rude.
    try {
        LogShutdownMessage();
    }
    catch (...) {
        // Nothing sane to do — the logger is the broken part.
    }
    // No more Ollama model unloading — ServerManager handles process cleanup
}

// ── Secrets / Connections ───────────────────────────────────────
// Lazy-constructed so AppState's own ctor stays trivial and so a
// missing/malformed secrets.json doesn't abort startup.  The first
// call constructs the store and runs Load(); a missing file is
// treated as "empty store" (see SecretsStore::Load).
SecretsStore* AppState::GetSecretsStore()
{
    if (!m_secretsStore) {
        m_secretsStore = std::make_unique<SecretsStore>();
        if (!m_secretsStore->Load() && m_secretsStore->LoadFailed() && m_logger)
            m_logger->warning("secrets.json failed to load (" +
                m_secretsStore->LoadError() + "); saving API keys is blocked "
                "until it is fixed or reset from Connections.");
    }
    return m_secretsStore.get();
}

// Mirror of GetSecretsStore(): lazy construct + Load() on first access.
// A missing endpoints.json seeds a default OpenRouter endpoint inside
// Load(), so the picker always has at least one remote option.
EndpointStore* AppState::GetEndpointStore()
{
    if (!m_endpointStore) {
        m_endpointStore = std::make_unique<EndpointStore>();
        if (!m_endpointStore->Load() && m_endpointStore->LoadFailed() && m_logger)
            m_logger->warning("endpoints.json failed to load (" +
                m_endpointStore->LoadError() + "); saving connections is "
                "blocked until it is fixed or reset from Connections.");
    }
    return m_endpointStore.get();
}


bool AppState::Initialize()
{
    // Logger setup gets its own guard and is deliberately NON-fatal:
    // the classic trigger is a second LlamaBoss.exe (or an AV scan)
    // holding llamaboss.log open — Poco opens the file without
    // shared write access, so the open throws.  A locked log file
    // must not take the whole app down; every m_logger use in the
    // codebase is already null-guarded, so running without file
    // logging is safe.
    try {
        InitializeLogger();
    }
    catch (...) {
        m_logger = nullptr;
#ifdef __WXMSW__
        ::OutputDebugStringA("LlamaBoss: file logger unavailable "
                             "(log file locked or logs dir not writable); "
                             "continuing without file logging.\n");
#endif
    }

    try {
        LoadSettings();
        LogStartupMessage();

        // ── First-run migration ──────────────────────────────────
        // Pre-existing installs have models on disk but no
        // FirstRunCompleted key (the feature didn't exist when they
        // installed). Without this block they'd hit the first-run
        // downloader if they ever emptied their models folder, which
        // would feel wrong for someone who's been using the app for
        // months. Mark them as past-first-run silently on their first
        // launch of this build. Static ScanModelPaths doesn't need a
        // ServerManager instance; wxApp::SetAppName has already been
        // called by the time we get here, so path resolution works.
        if (IsFirstRun() && !ServerManager::ScanModelPaths().empty()) {
            MarkFirstRunComplete();
        }

        return true;
    }
    catch (const std::exception& ex) {
        // Guarded: when the logger's file channel is the broken
        // component, logging the failure re-attempts the file open and
        // throws a second time, which would cascade into terminate() via
        // ~AppState during unwinding.  Initialize() must keep its
        // contract of returning false instead of exploding.
        try {
            if (m_logger) {
                m_logger->error("Failed to initialize application state: "
                                + std::string(ex.what()));
            }
        }
        catch (...) { /* logger is the broken part; nothing to do */ }
        return false;
    }
}

void AppState::SetModel(const std::string& model)
{
    if (m_currentModel != model) {
        std::string previousModel = m_currentModel;
        m_currentModel = model;

        // Keep the active target's wire model in sync. For the local
        // lane the body carries the model separately, so this is
        // belt-and-suspenders; for a remote endpoint it matters.
        m_activeTarget.modelId = model;

        if (m_logger) {
            m_logger->information("Model changed from '" + previousModel + "' to '" + model + "'");
        }
    }
}

void AppState::SetApiUrl(const std::string& apiUrl)
{
    if (m_currentApiUrl != apiUrl) {
        std::string previousUrl = m_currentApiUrl;
        m_currentApiUrl = apiUrl;

        // SetApiUrl semantically means "point at this local lane":
        // rebuild the active target as a plain-http, no-auth,
        // OpenAI-compatible local target. A remote endpoint is
        // installed via SetActiveTarget() instead, never here.
        m_activeTarget = InferenceTarget::Local(m_currentApiUrl, m_currentModel);

        if (m_logger) {
            m_logger->information("API URL changed from '" + previousUrl + "' to '" + apiUrl + "'");
        }
    }
}

void AppState::SetActiveTarget(const InferenceTarget& target)
{
    m_activeTarget = target;

    // Mirror the endpoint URL into the canonical field so GetApiUrl(),
    // logging, and persistence reflect where turns actually go. Auth
    // material lives only on the target and is never persisted here.
    if (m_currentApiUrl != target.baseUrl) {
        std::string previousUrl = m_currentApiUrl;
        m_currentApiUrl = target.baseUrl;
        if (m_logger) {
            m_logger->information("Active endpoint changed from '" + previousUrl +
                "' to '" + target.baseUrl + "' (" +
                (target.managed ? "local" : "remote") + ")");
        }
    }
}

void AppState::SetCtxSize(int n)
{
    // Clamp to the slider's supported range so an out-of-band value from
    // a hand-edited config file can't propagate to llama-server.
    if (n < 4096)   n = 4096;
    if (n > 262144) n = 262144;

    if (m_ctxSize != n) {
        int previous = m_ctxSize;
        m_ctxSize = n;
        SaveSettings();
        if (m_logger)
            m_logger->information("Context length changed from " +
                std::to_string(previous) + " to " + std::to_string(n));
    }
}

void AppState::SetFontSize(int pt)
{
    // Clamp to the range we expose in Settings — defense against stale
    // values in a hand-edited config.
    if (pt < 10) pt = 10;
    if (pt > 24) pt = 24;

    if (m_fontSize != pt) {
        int previous = m_fontSize;
        m_fontSize = pt;
        SaveSettings();
        if (m_logger)
            m_logger->information("Chat font size changed from " +
                std::to_string(previous) + " to " + std::to_string(pt) + "pt");
    }
}

void AppState::SetAgentDefaultOn(bool on)
{
    if (m_agentDefaultOn != on) {
        m_agentDefaultOn = on;
        SaveSettings();
        if (m_logger)
            m_logger->information(std::string("Agent default changed to ") +
                (on ? "ON" : "OFF"));
    }
}

void AppState::SetContextMeterOn(bool on)
{
    if (m_contextMeterOn != on) {
        m_contextMeterOn = on;
        SaveSettings();
        if (m_logger)
            m_logger->information(std::string("Context meter changed to ") +
                (on ? "ON" : "OFF"));
    }
}

void AppState::SetTypingLlamaOn(bool on)
{
    if (m_typingLlamaOn == on) return;
    m_typingLlamaOn = on;
    SaveSettings();
}

void AppState::SetContextHudOpen(bool open)
{
    if (m_contextHudOpen != open) {
        m_contextHudOpen = open;
        SaveSettings();
    }
}

void AppState::SetKvCacheQ8(bool on)
{
    if (m_kvCacheQ8 != on) {
        m_kvCacheQ8 = on;
        SaveSettings();
        if (m_logger)
            m_logger->information(std::string("8-bit KV cache changed to ") +
                (on ? "ON" : "OFF"));
    }
}

void AppState::SetMtpEnabled(bool on)
{
    if (m_mtpEnabled != on) {
        m_mtpEnabled = on;
        SaveSettings();
        if (m_logger)
            m_logger->information(std::string("Multi-token prediction changed to ") +
                (on ? "ON" : "OFF"));
    }
}

void AppState::SetAgentMaxToolSteps(int steps)
{
    // Mirror AgentController::SetMaxToolSteps clamping so a hand-edited
    // config value cannot persist out of range.
    if (steps < 4)  steps = 4;
    if (steps > 60) steps = 60;

    if (m_agentMaxToolSteps != steps) {
        int previous = m_agentMaxToolSteps;
        m_agentMaxToolSteps = steps;
        SaveSettings();
        if (m_logger)
            m_logger->information("Agent max tool steps changed from " +
                std::to_string(previous) + " to " + std::to_string(steps));
    }
}

ServerConfig AppState::MakeServerConfig() const
{
    ServerConfig cfg;       // defaults for port / gpuLayers / threads / flashAttn
    cfg.ctxSize    = m_ctxSize;
    cfg.kvCacheQ8  = m_kvCacheQ8;
    cfg.mtpEnabled = m_mtpEnabled;
    return cfg;
}

void AppState::SetTheme(const std::string& themeName)
{
    std::string previous = m_themeManager.GetActiveThemeName();
    // "custom" always reloads: the imported file may have changed.
    if (previous != themeName || themeName == "custom") {
        m_themeManager.SetActiveTheme(themeName);
        SaveSettings();

        if (m_logger) {
            m_logger->information("Theme changed from '" + previous + "' to '" + themeName + "'");
        }
    }
}

void AppState::SaveSettings()
{
    try {
        wxFileConfig cfg(CONFIG_APP_NAME);
        cfg.Write(CONFIG_MODEL_KEY, wxString::FromUTF8(m_currentModel));
        cfg.Write(CONFIG_API_URL_KEY, wxString::FromUTF8(m_currentApiUrl));
        cfg.Write(CONFIG_THEME_KEY, wxString::FromUTF8(m_themeManager.GetActiveThemeName()));
        cfg.Write(CONFIG_CTX_SIZE_KEY, (long)m_ctxSize);
        cfg.Write(CONFIG_FONT_SIZE_KEY, (long)m_fontSize);
        cfg.Write(CONFIG_AGENT_DEFAULT_ON_KEY, m_agentDefaultOn);
        cfg.Write(CONFIG_CONTEXT_METER_KEY, m_contextMeterOn);
        cfg.Write(CONFIG_CONTEXT_HUD_OPEN_KEY, m_contextHudOpen);
        cfg.Write(CONFIG_TYPING_LLAMA_KEY, m_typingLlamaOn);
        cfg.Write(CONFIG_KV_CACHE_Q8_KEY, m_kvCacheQ8);
        cfg.Write(CONFIG_MTP_ENABLED_KEY, m_mtpEnabled);
        cfg.Write(CONFIG_AGENT_MAX_TOOL_STEPS_KEY, (long)m_agentMaxToolSteps);
        cfg.Flush();

        if (m_logger) {
            m_logger->information("Settings saved - Model: " + m_currentModel +
                ", API: " + m_currentApiUrl +
                ", Theme: " + m_themeManager.GetActiveThemeName() +
                ", CtxSize: " + std::to_string(m_ctxSize) +
                ", FontSize: " + std::to_string(m_fontSize));
        }
    }
    catch (const std::exception& ex) {
        if (m_logger) {
            m_logger->error("Failed to save settings: " + std::string(ex.what()));
        }
    }
}

wxFont AppState::CreateMonospaceFont(int size) const
{
    return wxFont(LbUiPt(size), wxFONTFAMILY_TELETYPE,
        wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL,
        false, LbFace("Cascadia Code"));
}

bool AppState::LoadApplicationIcon(wxFrame* frame, const std::string& /*iconPath*/)
{
    if (!frame) {
        return false;
    }

#ifdef __WXMSW__
    wxIcon icon("APP_ICON", wxBITMAP_TYPE_ICO_RESOURCE);
    if (icon.IsOk()) {
        frame->SetIcon(icon);
        if (m_logger) {
            m_logger->information("Application icon loaded from embedded resource");
        }
        return true;
    }
#endif

#ifdef __WXMAC__
    // macOS shows no per-window icons; the Dock/Finder icon comes from the
    // bundle (Info.plist CFBundleIconFile = app_icon.icns), not from code.
    // The relative .ico fallback below would resolve against "/" on a
    // Finder launch, so it is not attempted here.
    if (m_logger) {
        m_logger->information("Application icon: provided by the app bundle on macOS");
    }
    return true;
#else
    wxIcon fileIcon;
    bool fileLoaded = false;
    {
        // A missing icon is cosmetic: never let wx turn the failed load
        // into a modal error popup.  The warning below still records it.
        wxLogNull noLogPopup;
        fileLoaded = fileIcon.LoadFile("app_icon.ico", wxBITMAP_TYPE_ICO);
    }
    if (fileLoaded) {
        frame->SetIcon(fileIcon);
        if (m_logger) {
            m_logger->information("Application icon loaded from file");
        }
        return true;
    }

    if (m_logger) {
        m_logger->warning("Could not load application icon");
    }
    return false;
#endif
}

bool AppState::UpdateSettings(const std::string& newModel, const std::string& newApiUrl,
    bool& modelChanged, bool& apiUrlChanged)
{
    modelChanged = (m_currentModel != newModel);
    apiUrlChanged = (m_currentApiUrl != newApiUrl);

    bool anyChange = modelChanged || apiUrlChanged;

    if (anyChange) {
        SetModel(newModel);
        SetApiUrl(newApiUrl);
        SaveSettings();

        if (m_logger) {
            m_logger->information("Settings updated - Model changed: " +
                std::string(modelChanged ? "Yes" : "No") +
                ", API changed: " + std::string(apiUrlChanged ? "Yes" : "No"));
        }
    }

    return anyChange;
}

void AppState::LogStartupMessage() const
{
    if (m_logger) {
        m_logger->information("Application started - Model: " + m_currentModel +
            ", API: " + m_currentApiUrl + ", Theme: " + m_themeManager.GetActiveThemeName());
    }
}

void AppState::LogShutdownMessage() const
{
    if (m_logger) {
        m_logger->information("Application shutting down");
    }
}

void AppState::SaveWindowState(wxFrame* frame)
{
    if (!frame) return;

    try {
        wxFileConfig cfg(CONFIG_APP_NAME);

        bool maximized = frame->IsMaximized();
        cfg.Write("WindowMaximized", maximized);

        if (!maximized) {
            wxPoint pos = frame->GetPosition();
            wxSize size = frame->GetSize();
            cfg.Write("WindowX", pos.x);
            cfg.Write("WindowY", pos.y);
            cfg.Write("WindowW", size.x);
            cfg.Write("WindowH", size.y);
        }

        cfg.Flush();

        if (m_logger) {
            m_logger->debug("Window state saved");
        }
    }
    catch (const std::exception& ex) {
        if (m_logger) {
            m_logger->error("Failed to save window state: " + std::string(ex.what()));
        }
    }
}

void AppState::RestoreWindowState(wxFrame* frame)
{
    if (!frame) return;

    try {
        wxFileConfig cfg(CONFIG_APP_NAME);

        int x, y, w, h;
        bool hasPos = cfg.Read("WindowX", &x) && cfg.Read("WindowY", &y);
        bool hasSize = cfg.Read("WindowW", &w) && cfg.Read("WindowH", &h);

        if (hasSize && w > 200 && h > 150) {
            frame->SetSize(w, h);
        }

        if (hasPos) {
            wxRect windowRect(x, y, hasSize ? w : 1100, hasSize ? h : 700);
            bool onScreen = false;
            for (unsigned int i = 0; i < wxDisplay::GetCount(); ++i) {
                wxDisplay display(i);
                if (display.GetClientArea().Intersects(windowRect)) {
                    onScreen = true;
                    break;
                }
            }

            if (onScreen) {
                frame->SetPosition(wxPoint(x, y));
            }
            else {
                frame->Centre();
            }
        }

        bool maximized = false;
        if (cfg.Read("WindowMaximized", &maximized) && maximized) {
            frame->Maximize(true);
        }

        if (m_logger) {
            m_logger->debug("Window state restored");
        }
    }
    catch (const std::exception& ex) {
        if (m_logger) {
            m_logger->error("Failed to restore window state: " + std::string(ex.what()));
        }
    }
}

int AppState::GetSidebarWidth() const
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    int w = 360;
    cfg.Read("SidebarWidth", &w);
    return w;
}

void AppState::SetSidebarWidth(int w)
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    cfg.Write("SidebarWidth", w);
    cfg.Flush();
}

// ── Composer manual height (persisted, 0 = auto-grow) ──────────────
// Same lifecycle rationale as SidebarWidth above: a drag on the
// handle shouldn't rewrite every other setting, and the value must
// survive a later Settings-dialog cancel.
int AppState::GetInputAreaHeight() const
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    int h = 0;   // 0 = auto-grow, no manual override
    cfg.Read("InputAreaHeight", &h);
    return h;
}

void AppState::SetInputAreaHeight(int h)
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    cfg.Write("InputAreaHeight", h);
    cfg.Flush();
}

// ── Last model selection (persisted) ───────────────────────────────
// Own lifecycle via wxFileConfig, like the sidebar width above: a model
// switch shouldn't rewrite every other setting, and this needs to survive
// even if the user later cancels the Settings dialog.

std::string AppState::GetLastSelection() const
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    wxString sel;
    cfg.Read(CONFIG_LAST_SELECTION_KEY, &sel);
    return std::string(sel.ToUTF8().data());
}

void AppState::SetLastSelection(const std::string& selection)
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    cfg.Write(CONFIG_LAST_SELECTION_KEY, wxString::FromUTF8(selection.c_str()));
    cfg.Flush();

    if (m_logger)
        m_logger->information("Last selection saved: " + selection);
}

// ── Remembered thinking level per model ───────────────────────────
// One entry per model under [ModelThinking].  Config entry names must
// avoid path separators, so the key is reduced to a readable stem plus a
// 64-bit FNV-1a hash of the full normalized key.

namespace {
std::string ModelThinkingEntryName(const std::string& modelKey)
{
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : modelKey) { h ^= c; h *= 1099511628211ull; }
    std::string stem;
    const size_t slash = modelKey.find_last_of("\\/");
    for (char c : modelKey.substr(slash == std::string::npos ? 0 : slash + 1)) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            stem += c;
        else if (!stem.empty() && stem.back() != '_')
            stem += '_';
        if (stem.size() >= 40) break;
    }
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
    return "ModelThinking/" + stem + "_" + hex;
}
} // namespace

std::string AppState::GetModelThinking(const std::string& modelKey) const
{
    if (modelKey.empty()) return std::string();
    const std::string entry = ModelThinkingEntryName(modelKey);
    auto it = m_modelThinkingCache.find(entry);
    if (it != m_modelThinkingCache.end()) return it->second;
    wxFileConfig cfg(CONFIG_APP_NAME);
    wxString value;
    cfg.Read(wxString::FromUTF8(entry.c_str()), &value);
    const std::string token = std::string(value.ToUTF8().data());
    m_modelThinkingCache[entry] = token;
    return token;
}

void AppState::SetModelThinking(const std::string& modelKey, const std::string& token)
{
    if (modelKey.empty()) return;
    const std::string entry = ModelThinkingEntryName(modelKey);
    auto it = m_modelThinkingCache.find(entry);
    if (it != m_modelThinkingCache.end() && it->second == token) return;
    m_modelThinkingCache[entry] = token;
    wxFileConfig cfg(CONFIG_APP_NAME);
    const wxString name = wxString::FromUTF8(entry.c_str());
    if (token.empty()) cfg.DeleteEntry(name, /*bDeleteGroupIfEmpty*/ true);
    else               cfg.Write(name, wxString::FromUTF8(token.c_str()));
    cfg.Flush();
}

// ── Collapsed project sections in the sidebar ──────────────────────
//
// Stored as a single comma-separated string under "CollapsedProjects".
// Project IDs are sanitized (lowercase alphanumeric + hyphen) so commas
// can never appear inside an ID and the round-trip is unambiguous.

std::vector<std::string> AppState::GetCollapsedProjectIds() const
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    wxString joined;
    cfg.Read("CollapsedProjects", &joined);

    std::vector<std::string> out;
    if (joined.IsEmpty()) return out;

    std::string raw = joined.ToUTF8().data();
    size_t start = 0;
    while (start <= raw.size()) {
        size_t comma = raw.find(',', start);
        std::string token = (comma == std::string::npos)
            ? raw.substr(start)
            : raw.substr(start, comma - start);
        if (!token.empty())
            out.push_back(token);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

void AppState::SetCollapsedProjectIds(const std::vector<std::string>& ids)
{
    std::string joined;
    for (size_t i = 0; i < ids.size(); ++i) {
        if (i > 0) joined += ',';
        joined += ids[i];
    }
    wxFileConfig cfg(CONFIG_APP_NAME);
    cfg.Write("CollapsedProjects", wxString::FromUTF8(joined.c_str()));
    cfg.Flush();
}

// ── First-run tracking ───────────────────────────────────────────
//
// Uses wxFileConfig directly rather than going through LoadSettings/
// SaveSettings. This keeps the flag on an independent lifecycle: a
// theme change shouldn't touch it, and the mark-complete call shouldn't
// rewrite every other setting on disk.
//
// On a fresh install the key is absent; cfg.Read returns false and the
// default-initialized `completed` stays false, so IsFirstRun() returns
// true. That's the correct starting state.

bool AppState::IsFirstRun() const
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    bool completed = false;
    cfg.Read(CONFIG_FIRST_RUN_KEY, &completed);
    return !completed;
}

void AppState::MarkFirstRunComplete()
{
    wxFileConfig cfg(CONFIG_APP_NAME);
    cfg.Write(CONFIG_FIRST_RUN_KEY, true);
    cfg.Flush();

    if (m_logger)
        m_logger->information("First-run onboarding completed");
}

// Private methods

void AppState::LoadSettings()
{
    wxFileConfig cfg(CONFIG_APP_NAME);

    wxString savedModel, savedApiUrl;

    if (cfg.Read(CONFIG_MODEL_KEY, &savedModel)) {
        m_currentModel = savedModel.ToUTF8().data();
    }

    if (cfg.Read(CONFIG_API_URL_KEY, &savedApiUrl)) {
        m_currentApiUrl = savedApiUrl.ToUTF8().data();
    }

    wxString savedTheme;
    if (cfg.Read(CONFIG_THEME_KEY, &savedTheme)) {
        m_themeManager.SetActiveTheme(savedTheme.ToUTF8().data());
    }

    long savedCtx = 0;
    if (cfg.Read(CONFIG_CTX_SIZE_KEY, &savedCtx) && savedCtx > 0) {
        // SetCtxSize clamps to the valid range and logs, but here we're
        // loading from disk — skip the log spam and set directly.
        if (savedCtx < 4096)   savedCtx = 4096;
        if (savedCtx > 262144) savedCtx = 262144;
        m_ctxSize = (int)savedCtx;
    }

    long savedFont = 0;
    if (cfg.Read(CONFIG_FONT_SIZE_KEY, &savedFont) && savedFont > 0) {
        if (savedFont < 10) savedFont = 10;
        if (savedFont > 24) savedFont = 24;
        m_fontSize = (int)savedFont;
    }

    // Agent-mode default: bool, absent on fresh installs (falls through
    // to the m_agentDefaultOn = false initializer from the header).
    bool savedAgentDefault = false;
    if (cfg.Read(CONFIG_AGENT_DEFAULT_ON_KEY, &savedAgentDefault)) {
        m_agentDefaultOn = savedAgentDefault;
    }

    // Context meter: bool, absent on fresh installs (falls through to
    // the m_contextMeterOn = true initializer from the header — the
    // meter is on by default; the casual user it teaches the most is
    // the one least likely to find a buried enable checkbox).
    bool savedContextMeter = true;
    if (cfg.Read(CONFIG_CONTEXT_METER_KEY, &savedContextMeter)) {
        m_contextMeterOn = savedContextMeter;
    }

    cfg.Read(CONFIG_TYPING_LLAMA_KEY, &m_typingLlamaOn, false);

    bool savedContextHudOpen = false;
    if (cfg.Read(CONFIG_CONTEXT_HUD_OPEN_KEY, &savedContextHudOpen)) {
        m_contextHudOpen = savedContextHudOpen;
    }

    // 8-bit KV cache: bool, absent on fresh installs (falls through to
    // the m_kvCacheQ8 = true initializer from the header — on by
    // default; q8_0 K/V costs nothing measurable and doubles usable
    // context, so the checkbox exists as a kill switch, not an opt-in).
    bool savedKvCacheQ8 = true;
    if (cfg.Read(CONFIG_KV_CACHE_Q8_KEY, &savedKvCacheQ8)) {
        m_kvCacheQ8 = savedKvCacheQ8;
    }

    // Multi-token prediction: bool, absent on fresh installs (falls
    // through to the m_mtpEnabled = true initializer — on by default;
    // it is inert on models without MTP heads, so like the KV cache
    // toggle it exists as a kill switch, not an opt-in).
    bool savedMtpEnabled = true;
    if (cfg.Read(CONFIG_MTP_ENABLED_KEY, &savedMtpEnabled)) {
        m_mtpEnabled = savedMtpEnabled;
    }

    // Every beta install wrote the old default (12) on its first save
    // whether or not the user ever chose it, so a saved 12 is treated as
    // "never chosen" and moves to the new default.  Any other saved value
    // was set on purpose with /agent_steps and is kept.
    long savedMaxSteps = 0;
    if (cfg.Read(CONFIG_AGENT_MAX_TOOL_STEPS_KEY, &savedMaxSteps) &&
        savedMaxSteps > 0 && savedMaxSteps != 12) {
        if (savedMaxSteps < 4)  savedMaxSteps = 4;
        if (savedMaxSteps > 60) savedMaxSteps = 60;
        m_agentMaxToolSteps = (int)savedMaxSteps;
    }

    // Keep defaults if nothing was saved
    if (m_currentModel.empty()) {
        m_currentModel = m_defaultModel;
    }
    if (m_currentApiUrl.empty()) {
        m_currentApiUrl = m_defaultApiUrl;
    }

    // Seed the active target from the loaded local config so the
    // transport has a valid endpoint before the first model load.
    m_activeTarget = InferenceTarget::Local(m_currentApiUrl, m_currentModel);
}

// ── Exception-safe log channel ───────────────────────────────────
// Poco's FileChannel re-attempts the file open on EVERY log call and
// throws on failure.  Left bare, that means a log file that becomes
// unwritable at runtime (AV lock, disk full, second process) turns
// every innocent m_logger->information() — in SetTheme, SetModel,
// ServerManager, anywhere — into a throw site in code that never
// expects one.  This wrapper makes the entire Poco logging path
// non-throwing: failed writes are dropped silently, and because
// FileChannel retries the open per call, logging self-heals the
// moment the file becomes writable again.
namespace {
class LbSwallowingChannel : public Poco::Channel
{
public:
    explicit LbSwallowingChannel(Poco::AutoPtr<Poco::Channel> inner)
        : m_inner(std::move(inner)) {}

    void log(const Poco::Message& msg) override
    {
        try {
            if (m_inner) m_inner->log(msg);
        }
        catch (...) {
            // Swallow: a broken log sink must never break the app.
        }
    }

    void open() override
    {
        try { if (m_inner) m_inner->open(); }
        catch (...) {}
    }

    void close() override
    {
        try { if (m_inner) m_inner->close(); }
        catch (...) {}
    }

private:
    Poco::AutoPtr<Poco::Channel> m_inner;
};
} // namespace

void AppState::InitializeLogger()
{
    // ── Where we log ─────────────────────────────────────────────
    // LlamaBoss is a GUI app with no attached console, so the older
    // ConsoleChannel sink dropped every log line on the floor. We
    // log to a real file alongside server.log so jinja decisions,
    // retry warnings, model-switch traces, and anything else our
    // own code emits is actually visible after the fact.
    //
    // EnsureDataDirs() creates the logs/ folder — we re-call it
    // here so the very first launch has the directory before Poco
    // tries to open the channel.
    ServerManager::EnsureDataDirs();
    std::string logPath = ServerManager::GetLogsDir() +
                          std::string(1, wxFILE_SEP_PATH) +
                          "llamaboss.log";

    Poco::AutoPtr<Poco::FileChannel> pFile(new Poco::FileChannel);
    pFile->setProperty("path", logPath);
    // Keep a single rolling file capped at a sensible size so the
    // log doesn't grow unbounded on long-lived installs. 5 MB is
    // plenty for human-eyeball debugging; older content rolls into
    // .0/.1 archives next to the live file.
    pFile->setProperty("rotation",  "5 M");
    pFile->setProperty("archive",   "number");
    pFile->setProperty("purgeCount", "3");

    Poco::AutoPtr<Poco::PatternFormatter> pPF(new Poco::PatternFormatter);
    pPF->setProperty("pattern", "%Y-%m-%d %H:%M:%S.%F %s: %t");
    Poco::AutoPtr<Poco::FormattingChannel> pFC(
        new Poco::FormattingChannel(pPF, pFile)
    );

    // Wrap the whole formatting/file stack so no log call anywhere in
    // the app can throw — see LbSwallowingChannel above.
    Poco::AutoPtr<Poco::Channel> pSafe(
        new LbSwallowingChannel(Poco::AutoPtr<Poco::Channel>(pFC)));

    Poco::Logger::root().setChannel(pSafe);
    Poco::Logger::root().setLevel(Poco::Message::PRIO_INFORMATION);

    m_logger = &Poco::Logger::get("LlamaBoss");
    m_logger->information("LlamaBoss log opened: " + logPath);
}

void AppState::SetDefaults()
{
    m_currentModel = m_defaultModel;
    m_currentApiUrl = m_defaultApiUrl;

    // Seed the active target so GetActiveTarget() is valid from the
    // moment the ctor finishes, before LoadSettings() runs.
    m_activeTarget = InferenceTarget::Local(m_currentApiUrl, m_currentModel);
}
