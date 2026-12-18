// model_switcher.cpp
#include "model_switcher.h"
#include "lb_string_utils.h"
#include "lb_ascii.h"

#include "model_service.h"
#include "app_state.h"
#include "server_manager.h"
#include "chat_display.h"
#include "chat_history.h"
#include "attachment_manager.h"
#include "widgets.h"
#include "model_manager.h"
#include "model_downloader.h"   // first-run onboarding
#include "theme.h"
#include "path_safety.h"
#include "secrets_store.h"     // resolve remote API key
#include "inference_target.h"  // InferenceTarget
#include "tool_protocol.h"     // ToolProtocol
#include "endpoint_store.h"    // 2d: configured remote endpoints

namespace {

// ── Remote selection key ─────────────────────────────────────────
// A remote selection is encoded as the model "key":
//   remote:<endpointId>/<wireModelId>
// e.g. remote:openrouter/anthropic/claude-sonnet-4.6
// The user never sees this string — it's just what a picker row hands
// to SwitchToModel so it can tell a remote selection from a local
// .gguf path. The endpoint and model come from EndpointStore.
constexpr char kRemotePrefix[] = "remote:";

bool IsRemoteModelKey(const std::string& key)
{
    const std::string prefix(kRemotePrefix);
    return key.size() >= prefix.size() &&
           key.compare(0, prefix.size(), prefix) == 0;
}

bool SameSelectionKey(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty()) return false;
    if (IsRemoteModelKey(a) || IsRemoteModelKey(b)) return a == b;
    return path_safety::SameModelPath(a, b);
}

// Build the picker key for a configured (endpoint, model) pair.
std::string RemoteModelKey(const std::string& endpointId,
                           const std::string& wireModelId)
{
    return std::string(kRemotePrefix) + endpointId + "/" + wireModelId;
}

bool ParseRemoteModelKey(const std::string& key,
                         std::string& endpointId,
                         std::string& wireModelId)
{
    endpointId.clear();
    wireModelId.clear();
    if (!IsRemoteModelKey(key)) return false;

    const std::string rest = key.substr(std::string(kRemotePrefix).size());
    const size_t slash = rest.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= rest.size())
        return false;

    endpointId  = rest.substr(0, slash);
    wireModelId = rest.substr(slash + 1);
    return true;
}

// Heuristic: does this token look like a GGUF or torch quantization
// label (so we can render it as a " · <q>" suffix in the pill)?
// Catches f16/fp16/bf16/f32/fp32 plus the qN... and iqN... families.
// False negatives are fine -- worst case we just hyphenate the token
// in with the rest of the model identity, which is still readable.
bool LooksLikeQuantization(const std::string& token)
{
    if (token.empty() || token.size() > 16) return false;

    std::string lower;
    lower.reserve(token.size());
    for (char c : token) {
        lower.push_back(
            static_cast<char>(lb_ascii::ToLower(static_cast<unsigned char>(c))));
    }

    if (lower == "f16"  || lower == "fp16" || lower == "bf16" ||
        lower == "f32"  || lower == "fp32") {
        return true;
    }

    auto isDigitCh = [](char c) {
        return lb_ascii::IsDigit(static_cast<unsigned char>(c)) != 0;
    };

    // "qN..."  -- q4, q4_0, q4_K_M, q5_K_S, q8_0, etc.
    if (lower[0] == 'q' && lower.size() >= 2 && isDigitCh(lower[1])) {
        return true;
    }
    // "iqN..." -- iq4_NL, iq3_XXS, etc.
    if (lower.size() >= 3 && lower[0] == 'i' && lower[1] == 'q' &&
        isDigitCh(lower[2])) {
        return true;
    }

    return false;
}

// Reformats a friendly display name ("gemma 4 e4b it f16") into the
// pill form ("gemma-4-e4b-it · f16").  Identity tokens are joined with
// hyphens; the final token, if it looks like a quantization label, is
// peeled off and rendered as a "· <q>" suffix.  No quantization match
// at the tail means everything hyphenates, which is still a readable
// fallback.  Returns the input unchanged if it doesn't tokenize.
std::string FormatModelNameForPill(const std::string& displayName)
{
    std::vector<std::string> tokens;
    std::string cur;
    for (char c : displayName) {
        if (c == ' ') {
            if (!cur.empty()) { tokens.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) tokens.push_back(cur);

    if (tokens.empty())     return displayName;
    if (tokens.size() == 1) return tokens.front();

    std::string quant;
    if (LooksLikeQuantization(tokens.back())) {
        quant = tokens.back();
        tokens.pop_back();
    }

    std::string out = tokens.front();
    for (size_t i = 1; i < tokens.size(); ++i) {
        out += '-';
        out += tokens[i];
    }

    if (!quant.empty()) {
        out += " \xC2\xB7 ";  // " · "
        out += quant;
    }

    return out;
}

bool EndsWithGguf(const std::string& s)
{
    if (s.size() < 5) return false;
    return LbLowerAscii(s.substr(s.size() - 5)) == ".gguf";
}

bool ModelFileExists(const std::string& path)
{
    return !path.empty() && wxFileExists(wxString::FromUTF8(path.c_str()));
}

std::string PickExistingModelFallback(const std::string& preferred)
{
    if (ModelFileExists(preferred)) return preferred;

    auto models = ServerManager::ScanModelPaths();
    if (!models.empty()) return models.front();

    return {};
}

} // namespace

ModelSwitcher::ModelSwitcher(ModelService& service,
                             AppState& appState,
                             ServerManager& serverManager,
                             ChatDisplay* chatDisplay,
                             std::unique_ptr<ChatHistory>& chatHistory,
                             AttachmentManager& attachments,
                             StatusDot* statusDot,
                             wxStaticText* modelLabel,
                             wxWindow* parentFrame)
    : m_service(service)
    , m_appState(appState)
    , m_serverManager(serverManager)
    , m_chatDisplay(chatDisplay)
    , m_chatHistory(chatHistory)
    , m_attachments(attachments)
    , m_statusDot(statusDot)
    , m_modelLabel(modelLabel)
    , m_parentFrame(parentFrame)
{
    wxASSERT_MSG(m_chatDisplay, "ModelSwitcher requires a non-null ChatDisplay");
    wxASSERT_MSG(m_chatHistory, "ModelSwitcher requires a non-null ChatHistory");
    wxASSERT_MSG(m_statusDot, "ModelSwitcher requires a non-null StatusDot");
    wxASSERT_MSG(m_modelLabel, "ModelSwitcher requires a non-null model label");
}

bool ModelSwitcher::IsConversationTargetActive() const
{
    if (m_conversationNeedsExplicitSelection) return false;
    if (m_conversationSelectionKey.empty()) return true;
    return SameSelectionKey(m_conversationSelectionKey,
                            m_service.GetActiveSelectionKey());
}

bool ModelSwitcher::IsServerReady() const
{
    return m_service.IsServerReady() && IsConversationTargetActive();
}

bool ModelSwitcher::SessionUsesLocalServer() const
{
    const std::string& key = m_conversationSelectionKey.empty()
        ? m_service.GetActiveSelectionKey()
        : m_conversationSelectionKey;
    return !IsRemoteModelKey(key);
}

int ModelSwitcher::ConversationContextTokens() const
{
    const bool remote = !SessionUsesLocalServer();
    if (remote) {
        // A per-model limit set in the provider dialog (a local Strata at
        // 128K, say) replaces the remote lane's fixed budget.
        const std::string& key = m_conversationSelectionKey.empty()
            ? m_service.GetActiveSelectionKey()
            : m_conversationSelectionKey;
        std::string endpointId, wireModel;
        if (ParseRemoteModelKey(key, endpointId, wireModel)) {
            if (EndpointStore* endpoints = m_appState.GetEndpointStore()) {
                if (const auto* ep = endpoints->FindEndpoint(endpointId)) {
                    for (const auto& model : ep->models)
                        if (model.id == wireModel && model.contextLimit > 0)
                            return model.contextLimit;
                }
            }
        }
    }
    return ContextTokensForLane(remote, m_appState.GetCtxSize());
}

namespace {
// AppState key for a model without an endpoints.json record: a local
// GGUF path lowercased with backslashes (Windows paths compare that way),
// or the remote selection key unchanged.
std::string ThinkingMemoryKey(const std::string& selectionKey)
{
    if (IsRemoteModelKey(selectionKey)) return selectionKey;
    std::string k = selectionKey;
    for (char& c : k) {
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        else if (c == '/') c = '\\';
    }
    return k;
}
} // namespace

std::string ModelSwitcher::ConversationRememberedThinking() const
{
    if (m_conversationNeedsExplicitSelection) return std::string();
    const std::string& key = m_conversationSelectionKey.empty()
        ? m_service.GetActiveSelectionKey()
        : m_conversationSelectionKey;
    if (key.empty()) return std::string();
    std::string endpointId, wireModel;
    if (ParseRemoteModelKey(key, endpointId, wireModel)) {
        if (EndpointStore* endpoints = m_appState.GetEndpointStore()) {
            if (const auto* ep = endpoints->FindEndpoint(endpointId)) {
                for (const auto& model : ep->models)
                    if (model.id == wireModel)
                        return EndpointStore::NormalizeThinkingToken(model.defaultThinking);
            }
        }
    }
    return EndpointStore::NormalizeThinkingToken(
        m_appState.GetModelThinking(ThinkingMemoryKey(key)));
}

void ModelSwitcher::RememberConversationThinking(const std::string& token)
{
    if (m_conversationNeedsExplicitSelection) return;
    const std::string& key = m_conversationSelectionKey.empty()
        ? m_service.GetActiveSelectionKey()
        : m_conversationSelectionKey;
    if (key.empty()) return;
    const std::string value = EndpointStore::NormalizeThinkingToken(token);
    std::string endpointId, wireModel;
    if (ParseRemoteModelKey(key, endpointId, wireModel)) {
        if (EndpointStore* endpoints = m_appState.GetEndpointStore()) {
            if (const auto* found = endpoints->FindEndpoint(endpointId)) {
                EndpointStore::Endpoint ep = *found;
                for (auto& model : ep.models) {
                    if (model.id != wireModel) continue;
                    if (EndpointStore::NormalizeThinkingToken(model.defaultThinking) != value) {
                        model.defaultThinking = value;
                        endpoints->UpsertEndpoint(ep);
                        endpoints->Save();
                    }
                    return;
                }
            }
        }
    }
    m_appState.SetModelThinking(ThinkingMemoryKey(key), value);
}

std::string ModelSwitcher::ExplicitSelectionMessage() const
{
    return "This conversation was saved with \"" + m_conversationModelForSave +
           "\", which can't be matched to a single AI connection. Choose a "
           "model from the model menu before sending. No request was sent.";
}

InferenceTarget ModelSwitcher::ResolveTargetForConversation()
{
    if (m_conversationNeedsExplicitSelection) {
        InferenceTarget unavailable;
        unavailable.managed = false;
        unavailable.modelId = m_conversationModelForSave;
        unavailable.resolutionError = ExplicitSelectionMessage();
        return unavailable;
    }

    // Local conversations (and frames with no preference yet) ride
    // the app-global target exactly as before.
    if (!IsRemoteModelKey(m_conversationSelectionKey))
        return m_service.ResolveTarget();

    // Remote conversations resolve their own endpoint per send,
    // without installing it as the app-global target.  SecretsStore
    // is UI-thread-only; every caller (main send, agent sendRequest,
    // skill draft) dispatches from the main thread, and
    // the resolved target is copied into the worker as usual.
    std::string endpointId;
    std::string wireModel;
    std::string reason = "Invalid remote model selection.";
    if (ParseRemoteModelKey(m_conversationSelectionKey,
                            endpointId, wireModel)) {
        EndpointStore* endpoints = m_appState.GetEndpointStore();
        SecretsStore*  secrets   = m_appState.GetSecretsStore();
        InferenceTarget target;
        reason = "Connection storage is unavailable.";
        if (endpoints && secrets &&
            endpoints->ResolveTarget(endpointId, wireModel, *secrets,
                                     target, reason)) {
            return target;
        }
    }
    // Never substitute another window's provider for an unavailable endpoint.
    // Keep the failure on the value so UI-only inspection remains non-modal
    // and every send path (including skills) fails at the transport.
    InferenceTarget unavailable;
    unavailable.managed = false;
    unavailable.modelId = wireModel;
    unavailable.resolutionError = "Selected AI connection is unavailable. " + reason +
        " Restore that connection or explicitly select another provider/model. No request was sent.";
    if (auto* logger = m_appState.GetLogger())
        logger->warning("ResolveTargetForConversation: " + unavailable.resolutionError);
    return unavailable;
}

void ModelSwitcher::MarkServerNotReady()
{
    // Shared readiness is service-owned.  This helper affects only the
    // current frame's projection of that state.
    if (m_statusDot) m_statusDot->SetConnected(false);
}

std::string ModelSwitcher::GetConversationModelForSave() const
{
    return m_conversationModelForSave.empty()
        ? m_appState.GetModel()
        : m_conversationModelForSave;
}

std::string ModelSwitcher::GetConversationSelectionKeyForSave() const
{
    if (m_conversationNeedsExplicitSelection) return std::string();
    const std::string key = m_conversationSelectionKey.empty()
        ? m_service.GetActiveSelectionKey()
        : m_conversationSelectionKey;
    // Only persist a key that agrees with the model id being saved, so a
    // stale key can never point a conversation at the wrong connection.
    std::string endpointId, wireModel;
    if (!ParseRemoteModelKey(key, endpointId, wireModel)) return std::string();
    return wireModel == GetConversationModelForSave() ? key : std::string();
}

void ModelSwitcher::SetConversationPreferredLocalModel(
    const std::string& modelPath)
{
    m_conversationNeedsExplicitSelection = false;
    m_conversationSelectionKey = modelPath;
    m_conversationModelForSave = modelPath;

    if (SameSelectionKey(modelPath, m_service.GetActiveSelectionKey()) &&
        m_service.IsServerReady()) {
        m_pendingDeferredModel.clear();
    }
    else {
        m_pendingDeferredModel = modelPath;
    }
}

void ModelSwitcher::SetConversationPreferredRemoteModel(
    const std::string& selectionKey,
    const std::string& wireModel)
{
    m_conversationNeedsExplicitSelection = false;
    m_conversationSelectionKey = selectionKey;
    m_conversationModelForSave = wireModel;
    m_pendingDeferredModel.clear();
}


bool ModelSwitcher::SetConversationPreferredSavedModel(
    const std::string& savedModel,
    const std::string& savedSelection)
{
    if (savedModel.empty()) return false;

    if (ModelFileExists(savedModel)) {
        SetConversationPreferredLocalModel(savedModel);
        return true;
    }

    // Exact selection saved with the conversation: honour it as-is.  If that
    // connection has since been removed, ResolveTargetForConversation and
    // ActivateRemoteModel report it as unavailable on send -- the chat is
    // never re-routed to another provider that happens to offer the same id.
    {
        std::string endpointId, wireModel;
        if (ParseRemoteModelKey(savedSelection, endpointId, wireModel) &&
            wireModel == savedModel) {
            SetConversationPreferredRemoteModel(savedSelection, savedModel);
            return true;
        }
    }

    // Files from older builds carry only the wire model id.  The active
    // target or the last selection are NOT evidence of which connection the
    // chat used (switching to another connection's same-named model and
    // reopening the chat would silently adopt it), so accept only a unique
    // endpoint/model match.
    EndpointStore* endpoints = m_appState.GetEndpointStore();
    if (!endpoints) return false;

    // Guessing when two endpoints expose the same wire id could silently
    // send private chat data to the wrong provider.
    std::string matchedKey;
    size_t matches = 0;
    for (const auto& ep : endpoints->Endpoints()) {
        for (const auto& model : ep.models) {
            if (model.id != savedModel) continue;
            matchedKey = RemoteModelKey(ep.id, model.id);
            ++matches;
        }
    }

    if (matches == 1) {
        SetConversationPreferredRemoteModel(matchedKey, savedModel);
        return true;
    }

    return false;
}

bool ModelSwitcher::HandleUnresolvedSavedModel(const std::string& savedModel)
{
    const InferenceTarget active = m_service.ResolveTarget();
    if (active.managed) {
        // Local target: nothing leaves the machine; keep the old behaviour.
        AdoptActiveTargetForConversation();
        return false;
    }
    m_conversationSelectionKey.clear();
    m_conversationModelForSave = savedModel;   // saving keeps the original id
    m_pendingDeferredModel.clear();
    m_conversationNeedsExplicitSelection = true;
    return true;
}

void ModelSwitcher::AdoptActiveTargetForConversation()
{
    m_conversationNeedsExplicitSelection = false;
    m_conversationSelectionKey = m_service.GetActiveSelectionKey();
    m_conversationModelForSave = m_service.ResolveTarget().modelId;
    if (m_conversationModelForSave.empty())
        m_conversationModelForSave = m_appState.GetModel();
    m_pendingDeferredModel.clear();
}

void ModelSwitcher::ClearConversationPreference()
{
    m_conversationNeedsExplicitSelection = false;
    m_conversationSelectionKey.clear();
    m_conversationModelForSave.clear();
    m_pendingDeferredModel.clear();
}

bool ModelSwitcher::NeedsRemoteActivationForConversation() const
{
    // An unresolved saved model routes the send path here so it can stop
    // with an explanation instead of falling into the local lazy-load path.
    if (m_conversationNeedsExplicitSelection) return true;
    return IsRemoteModelKey(m_conversationSelectionKey) &&
           !IsConversationTargetActive();
}

bool ModelSwitcher::ActivateConversationPreferredRemoteTarget()
{
    if (m_conversationNeedsExplicitSelection) {
        m_chatDisplay->DisplaySystemMessage(ExplicitSelectionMessage());
        return false;
    }
    if (!NeedsRemoteActivationForConversation())
        return IsServerReady();

    // Going remote retires the local server, so only windows whose
    // session depends on that server are at risk; remote-busy
    // windows are pinned to their own endpoint and unaffected.
    if (m_service.AnyOtherWindowBusyOnLocalServer(m_parentFrame)) {
        const int r = wxMessageBox(
            "Another window is generating on the local model. Activating "
            "this conversation's remote model will interrupt it.\n\n"
            "Switch anyway?",
            "Model Switch", wxYES_NO | wxICON_WARNING, m_parentFrame);
        if (r != wxYES) return false;
    }

    return ActivateRemoteModel(m_conversationSelectionKey);
}

void ModelSwitcher::OnServiceStateChanged()
{
    if (m_conversationSelectionKey.empty())
        AdoptActiveTargetForConversation();

    const bool targetMatches = IsConversationTargetActive();
    if (targetMatches) {
        if (m_service.IsServerReady())
            m_pendingDeferredModel.clear();
        if (m_statusDot)
            m_statusDot->SetConnected(m_service.IsServerReady());
    }
    else {
        if (!IsRemoteModelKey(m_conversationSelectionKey) &&
            !m_conversationSelectionKey.empty() &&
            wxFileExists(wxString::FromUTF8(m_conversationSelectionKey))) {
            m_pendingDeferredModel = m_conversationSelectionKey;
        }
        else {
            m_pendingDeferredModel.clear();
        }
        if (m_statusDot) m_statusDot->SetConnected(false);
    }

    UpdateModelLabel();
    if (m_cb.updateWindowTitle) m_cb.updateWindowTitle();
}

// ═════════════════════════════════════════════════════════════════
//  SERVER BOOTSTRAP
// ═════════════════════════════════════════════════════════════════

// ── KV slot ownership forwarding ─────────────────────────────────
// Invalidation is a thin pass-through (always safe).

void ModelSwitcher::InvalidateKvSlotOwner()
{
    m_serverManager.InvalidateSlotOwner();
}

void ModelSwitcher::StartInitialServer()
{
    // 2d-iv: restore the last selection if it was a remote endpoint —
    // before any local-model scan or first-run flow. A remote-only user
    // (no local GGUFs) should land back on their remote model rather than
    // the first-run downloader. If the endpoint or its key is gone,
    // ActivateRemoteModel fails and we fall through to the local boot path,
    // which overwrites the stale remote selection once a local model loads.
    {
        const std::string lastSel = m_appState.GetLastSelection();
        if (IsRemoteModelKey(lastSel) && ActivateRemoteModel(lastSel)) {
            return;
        }
    }

    auto models = ServerManager::ScanModelPaths();

    if (models.empty()) {
        // ── First-run onboarding path ─────────────────────────────
        // A fresh install with no models AND the first-run flag still
        // set means this is someone's very first encounter with the
        // app. Open the downloader in first-run mode — it pre-highlights
        // the starter model and auto-closes on successful download so
        // the caller (here) can pick up and load it immediately.
        //
        // Existing users landing here (e.g., they deleted all their
        // models) have been migrated past first-run in AppState::
        // Initialize(), so they take the else branch below and see
        // the normal empty-state message instead.
        if (m_appState.IsFirstRun() && m_parentFrame) {
            std::string downloaded = LaunchFirstRunDownloader();
            if (!downloaded.empty()) {
                // Success — persist the choice and fall through to the
                // load-model block below. Rescanning picks up the new
                // bundle folder we just populated.
                bool mc, ac;
                m_appState.UpdateSettings(downloaded, m_appState.GetApiUrl(),
                                          mc, ac);
                m_completingFirstRun = true;
                models = ServerManager::ScanModelPaths();
                if (models.empty()) {
                    m_completingFirstRun = false;
                    m_statusDot->SetConnected(false);
                    m_chatDisplay->DisplaySystemMessage(
                        "Download finished, but LlamaBoss could not find "
                        "the model when rescanning the models folder.\n\n"
                        "Open Settings → Download Models, or drop a .gguf "
                        "file into: " + ServerManager::GetModelsDir());
                    ServerManager::EnsureDataDirs();
                    return;
                }
                // Fall through — models is now non-empty.
            } else {
                // Dismissed without downloading. Leave the first-run
                // flag set so they get the onboarding again next launch.
                ShowFirstRunDismissedMessage();
                ServerManager::EnsureDataDirs();
                return;
            }
        } else {
            // Existing user with an empty folder, or first-run user on
            // a build without a parent frame wired up. Show the original
            // empty-state message unchanged.
            m_statusDot->SetConnected(false);
            m_chatDisplay->DisplaySystemMessage(
                "No models found.\n\n"
                "To get started:\n"
                "1. Download a model through Settings \xe2\x86\x92 Download Models\n"
                "2. Or drop a .gguf file into: " + ServerManager::GetModelsDir() + "\n"
                "3. Open Settings to select it\n\n"
                "The models folder has been created for you.");

            ServerManager::EnsureDataDirs();
            return;
        }
    }

    // Use saved model if it still exists, otherwise first available
    std::string savedModel = m_appState.GetModel();
    std::string modelToLoad;

    if (!savedModel.empty() && wxFileExists(wxString::FromUTF8(savedModel.c_str()))) {
        modelToLoad = savedModel;
    }
    else {
        modelToLoad = models.front();
        bool mc, ac;
        m_appState.UpdateSettings(modelToLoad, m_appState.GetApiUrl(), mc, ac);
    }

    SetConversationPreferredLocalModel(modelToLoad);
    UpdateModelLabel();
    m_chatDisplay->DisplaySystemMessage(
        "Loading " + ServerManager::ModelDisplayName(modelToLoad) + "...");
    m_statusDot->SetConnected(false);

    m_service.RequestLocalModel(modelToLoad, m_appState.MakeServerConfig());
}

// ═════════════════════════════════════════════════════════════════
//  SERVER EVENT HANDLERS
// ═════════════════════════════════════════════════════════════════

void ModelSwitcher::OnServerReady()
{
    if (!IsConversationTargetActive()) {
        if (m_statusDot) m_statusDot->SetConnected(false);
        return;
    }

    m_statusDot->SetConnected(true);

    // A ready event only satisfies a parked deferred-load intent when the
    // model that became ready is the deferred model.  This matters during
    // startup: the initial model may finish loading after the user has already
    // browsed to a saved conversation that wants a different model.  In that
    // case, keep the marker so the first send still loads the conversation's
    // intended model instead of silently using the startup model.
    if (!m_pendingDeferredModel.empty() &&
        path_safety::SameModelPath(m_serverManager.GetLoadedModel(),
                      m_pendingDeferredModel)) {
        m_pendingDeferredModel.clear();
    }


    std::string displayName = ServerManager::ModelDisplayName(
        m_serverManager.GetLoadedModel());

    m_chatDisplay->DisplaySystemMessage(displayName + " ready.");
    UpdateModelLabel();

    if (auto* logger = m_appState.GetLogger())
        logger->information("Server ready: " + displayName);

    // ── First-run onboarding completion ──────────────────────────
    // The flag is only true after LaunchFirstRunDownloader returned
    // a path on the first-run path. Every other "server ready" event
    // (model switch, initial load for a returning user, restart after
    // error) leaves the flag false and this block is a no-op.
    if (m_completingFirstRun) {
        m_completingFirstRun = false;
        m_appState.MarkFirstRunComplete();
    }
}

void ModelSwitcher::OnServerError(const std::string& error)
{
    if (!IsConversationTargetActive()) {
        if (m_statusDot) m_statusDot->SetConnected(false);
        return;
    }

    m_statusDot->SetConnected(false);
    m_chatDisplay->DisplaySystemMessage("Server error: " + error);

    // First-run completion is tied to the specific starter-model load that
    // followed a successful downloader run.  If that load fails, do not let
    // some later unrelated ready event mark onboarding complete.
    m_completingFirstRun = false;

    if (auto* logger = m_appState.GetLogger())
        logger->error("Server error: " + error);
}

// ═════════════════════════════════════════════════════════════════
//  MODEL PILL CLICKS
// ═════════════════════════════════════════════════════════════════

void ModelSwitcher::OnModelPillClick(wxWindow* popupParent)
{
    if (m_cb.isBusy && m_cb.isBusy()) {
        m_chatDisplay->DisplaySystemNotice(
            "Can't switch models while a response is streaming. Stop the response first.");
        return;
    }

    auto models = ServerManager::ScanModelPaths();
    if (models.empty()) {
        m_chatDisplay->DisplaySystemMessage(
            "No models found in " + ServerManager::GetModelsDir() +
            "\nDownload one through Settings, or drop a .gguf file there.");
        return;
    }

    ShowModelPickerMenu(popupParent, models);
}

bool ModelSwitcher::TryEjectLocalModel(std::string& why)
{
    if (m_cb.isBusy && m_cb.isBusy()) {
        why = "Can't eject while a response is streaming. Stop the response first.";
        return false;
    }
    if (m_service.AnyOtherWindowBusyOnLocalServer(m_parentFrame)) {
        why = "Can't eject while another window is responding. Stop that response first.";
        return false;
    }
    if (!m_service.IsServerReady() &&
        m_service.GetLastChange() == ModelServiceChange::LoadingLocal) {
        why = "Can't eject while the model is loading. Try again when it's ready.";
        return false;
    }
    if (m_serverManager.GetLoadedModel().empty()) {
        why = "No local model is loaded.";
        return false;
    }
    m_service.StopLocalServer();
    return true;
}

void ModelSwitcher::OnModelPillRightClick(wxWindow* parent)
{
    if (m_cb.isBusy && m_cb.isBusy()) {
        m_chatDisplay->DisplaySystemNotice(
            "Can't open model settings while a response is streaming. Stop the response first.");
        return;
    }
    const std::string configuredModel = !m_pendingDeferredModel.empty()
        ? m_pendingDeferredModel
        : GetConversationModelForSave();

    // Eject: stop llama-server to free VRAM (e.g. before ComfyUI).  The
    // dialog is modal, so this window can't start a reply while it is
    // open; the checks cover another window's stream and a load in
    // flight.  Each attached frame parks its conversation model as
    // deferred on the Stopped broadcast (OnServiceStateChanged), and the
    // send path reloads it on the next message.
    bool ejected = false;
    auto onEject = [this, &ejected](std::string& why) -> bool {
        ejected = TryEjectLocalModel(why);
        return ejected;
    };

    ModelManagerDialog dlg(parent, &m_appState.GetTheme(),
                           m_serverManager.GetLoadedModel(),
                           configuredModel,
                           onEject);
    dlg.ShowModal();

    if (ejected) {
        m_chatDisplay->DisplaySystemNotice(
            "Model unloaded. It reloads when you send your next message.");
    }

    // The manager dialog can delete the model that was parked as a deferred
    // load for the current conversation.  Clear that intent immediately so the
    // next Send does not try to lazy-load a file that no longer exists.
    bool changedSelection = false;
    bool deletedDeferred = false;
    if (!m_pendingDeferredModel.empty() &&
        !ModelFileExists(m_pendingDeferredModel)) {
        m_pendingDeferredModel.clear();
        changedSelection = true;
        deletedDeferred = true;
    }

    // If this conversation's preferred local model was deleted, repair only
    // this frame's preference.  Browsing or managing a conversation must not
    // rewrite the app-global active service target used by other windows.
    const std::string configuredAfter = GetConversationModelForSave();
    if (!configuredAfter.empty() && !IsRemoteModelKey(m_conversationSelectionKey) &&
        !ModelFileExists(configuredAfter)) {
        const std::string loaded = m_serverManager.GetLoadedModel();
        const std::string replacement = PickExistingModelFallback(loaded);

        if (!replacement.empty()) {
            SetConversationPreferredLocalModel(replacement);
            OnServiceStateChanged();
        } else {
            ClearConversationPreference();
            m_statusDot->SetConnected(false);
        }

        changedSelection = true;
        if (replacement.empty()) {
            m_chatDisplay->DisplaySystemMessage(
                "The selected model was deleted. Add or download a model before sending.");
        } else {
            m_chatDisplay->DisplaySystemMessage(
                "The selected model was deleted. Switched the model pill to " +
                ServerManager::ModelDisplayName(replacement) + ".");
        }
    } else if (deletedDeferred) {
        m_chatDisplay->DisplaySystemMessage(
            "The deferred model for this chat was deleted. Pick another model from the model pill before sending.");
    }

    if (changedSelection) {
        UpdateModelLabel();
        if (m_cb.updateWindowTitle) m_cb.updateWindowTitle();
    }
}

// ═════════════════════════════════════════════════════════════════
//  PICKER MENU
// ═════════════════════════════════════════════════════════════════

void ModelSwitcher::ShowModelPickerMenu(wxWindow* anchor,
                                        const std::vector<std::string>& ggufPaths)
{
    if (ggufPaths.empty()) return;

    std::vector<std::string> pickerModels = ggufPaths;
    std::unordered_map<int, size_t> menuIdMap;

    wxMenu menu;
    const std::string currentModel = !m_pendingDeferredModel.empty()
        ? m_pendingDeferredModel
        : GetConversationModelForSave();

    for (size_t i = 0; i < pickerModels.size(); ++i) {
        const std::string display = ServerManager::ModelDisplayName(pickerModels[i]);
        wxMenuItem* item = menu.AppendCheckItem(
            wxID_ANY, wxString::FromUTF8(display.c_str()));
        menuIdMap[item->GetId()] = i;
        if (path_safety::SameModelPath(pickerModels[i], currentModel)) {
            item->Check(true);
        }
    }

    // ── Remote endpoint rows (from EndpointStore) ────────────────
    // One row per configured (endpoint, model) pair, below a separator
    // that only appears if at least one remote model exists. Selecting a
    // row routes through SwitchToModel with a remote key, which branches
    // to the no-spawn remote path. Checked when its wire model is active.
    std::unordered_map<int, std::string> remoteIdMap;  // menu id -> remote key
    if (EndpointStore* endpoints = m_appState.GetEndpointStore()) {
        bool addedSeparator = false;
        for (const auto& ep : endpoints->Endpoints()) {
            for (const auto& model : ep.models) {
                if (!model.showInPicker) continue;
                if (!addedSeparator) {
                    menu.AppendSeparator();
                    addedSeparator = true;
                }
                const std::string label = ep.displayName + " - " + model.displayName;
                wxMenuItem* item = menu.AppendCheckItem(
                    wxID_ANY, wxString::FromUTF8(label.c_str()));
                remoteIdMap[item->GetId()] = RemoteModelKey(ep.id, model.id);
                if (currentModel == model.id) item->Check(true);
            }
        }
    }

    // ── Thinking submenu ────────────────────────────────────────
    // Same six modes as the pill's ". Auto" chip; MyFrame builds it so
    // the two entry points share one handler.  Its items are handled by
    // the submenu itself and never reach the model handler below.
    if (m_cb.appendThinkingSubmenu) {
        menu.AppendSeparator();
        m_cb.appendThinkingSubmenu(menu);
    }

    menu.Bind(wxEVT_MENU,
        [this, pickerModels, menuIdMap, remoteIdMap](wxCommandEvent& e) {
            auto rit = remoteIdMap.find(e.GetId());
            if (rit != remoteIdMap.end()) {
                SwitchToModel(rit->second);
                return;
            }
            auto it = menuIdMap.find(e.GetId());
            if (it != menuIdMap.end() && it->second < pickerModels.size()) {
                SwitchToModel(pickerModels[it->second]);
            }
        });

    // Show popup below the model pill.  No concrete panel type is required;
    // the position and size methods live on wxWindow.
    wxWindow* pill = m_modelLabel ? m_modelLabel->GetParent() : nullptr;
    if (!pill || !anchor) return;

    wxPoint pos = pill->GetScreenPosition();
    pos = anchor->ScreenToClient(pos);
    pos.y += pill->GetSize().y;
    anchor->PopupMenu(&menu, pos);
}

// ═════════════════════════════════════════════════════════════════
//  CORE SWITCH
// ═════════════════════════════════════════════════════════════════

void ModelSwitcher::SwitchToModel(const std::string& newModel)
{
    // ── Remote selection short-circuit ───────────────────────────
    // A "remote:" key is never a live llama-server process or a GGUF
    // path, so it must branch before any of the local lane logic
    // below (targetIsLive / IsProcessRunning / StartServer).
    if (IsRemoteModelKey(newModel)) {
        if (m_cb.isBusy && m_cb.isBusy()) {
            m_chatDisplay->DisplaySystemNotice(
                "Can't switch models while a response is streaming. "
                "Stop the response first.");
            return;
        }

        // ── Multi-window courtesy check ──────────────────────────
        // Going remote retires the local server, which kills any
        // LOCAL stream another window has in flight.  Remote-busy
        // windows are pinned to their own endpoint
        // (ResolveTargetForConversation) and unaffected — no confirm.
        if (m_service.AnyOtherWindowBusyOnLocalServer(m_parentFrame)) {
            const int r = wxMessageBox(
                "Another window is generating on the local model. Switching "
                "models will interrupt it.\n\nSwitch anyway?",
                "Model Switch", wxYES_NO | wxICON_WARNING, m_parentFrame);
            if (r != wxYES) return;
        }

        ActivateRemoteModel(newModel);
        return;
    }

    const std::string loadedModel = m_serverManager.GetLoadedModel();
    const bool targetIsLive =
        !newModel.empty() &&
        !loadedModel.empty() &&
        m_serverManager.IsProcessRunning() &&
        path_safety::SameModelPath(newModel, loadedModel);

    // If the requested model is already the live llama-server process, adopt
    // it without a VRAM unload/reload.  This is especially important after a
    // lazy conversation load: AppState may point at a deferred model while the
    // old server is still healthy.  Picking the old live model should simply
    // cancel the deferral and restore the ready UI state.
    if (targetIsLive) {
        const bool changed =
            !SameSelectionKey(newModel, m_conversationSelectionKey) ||
            !IsServerReady();

        SetConversationPreferredLocalModel(newModel);
        OnServiceStateChanged();

        if (changed) {
            m_chatDisplay->DisplaySystemMessage(
                ServerManager::ModelDisplayName(newModel) +
                " is already loaded.");
        }
        return;
    }

    // Same configured-model clicks are normally no-ops, but after a server
    // error the natural retry is to pick the same model again.  Because the
    // live-server fast path above already handled healthy loaded models, a
    // not-ready/dead same-model selection falls through and restarts.
    if (m_service.IsServerReady() &&
        SameSelectionKey(newModel, m_service.GetActiveSelectionKey())) {
        SetConversationPreferredLocalModel(newModel);
        OnServiceStateChanged();
        return;
    }

    if (m_cb.isBusy && m_cb.isBusy()) {
        m_chatDisplay->DisplaySystemNotice(
            "Can't switch models while a response is streaming. Stop the response first.");
        return;
    }

    // ── Multi-window courtesy check ──────────────────────────────
    // Restarting the local server kills any LOCAL stream another
    // window has in flight.  Remote-busy windows are pinned to their
    // own endpoint (ResolveTargetForConversation) and unaffected —
    // loading a local model under a remote stream just proceeds.
    if (m_service.AnyOtherWindowBusyOnLocalServer(m_parentFrame)) {
        const int r = wxMessageBox(
            "Another window is generating on the local model. Switching "
            "models will interrupt it.\n\nSwitch anyway?",
            "Model Switch", wxYES_NO | wxICON_WARNING, m_parentFrame);
        if (r != wxYES) return;
    }

    // An explicit switch supersedes any deferred-load intent from browsing.
    m_pendingDeferredModel.clear();

    // Switching models CONTINUES the current conversation with the new
    // model rather than starting a blank chat.  Each assistant turn is
    // already stamped with the model that produced it, so a single chat can
    // span models — and, importantly, a chat stays usable even after its
    // original model is deleted: just switch to one you still have and keep
    // going.  Persist current state first, then leave history, display, and
    // pending attachments intact across the swap.
    const bool continuing = !m_chatHistory->IsEmpty();
    if (continuing && m_cb.autoSave) {
        m_cb.autoSave();
    }

    SetConversationPreferredLocalModel(newModel);
    UpdateModelLabel();
    if (m_cb.updateWindowTitle) m_cb.updateWindowTitle();

    m_statusDot->SetConnected(false);
    m_chatDisplay->DisplaySystemMessage(
        "Loading " + ServerManager::ModelDisplayName(newModel) +
        (continuing ? "... new messages in this chat will use it."
                    : "..."));
    m_service.RequestLocalModel(newModel, m_appState.MakeServerConfig());

    if (auto* logger = m_appState.GetLogger())
        logger->information(
            std::string("Switched to model (") +
            (continuing ? "continuing chat" : "empty chat") + "): " + newModel);
}

// ═════════════════════════════════════════════════════════════════
//  REMOTE ACTIVATION (no server spawn)
// ═════════════════════════════════════════════════════════════════

bool ModelSwitcher::ActivateRemoteModel(const std::string& remoteKey)
{
    // Parse "remote:<endpointId>/<wireModelId>".
    std::string endpointId;
    std::string wireModel;
    if (!ParseRemoteModelKey(remoteKey, endpointId, wireModel)) {
        m_chatDisplay->DisplaySystemMessage("Invalid remote model selection.");
        return false;
    }

    EndpointStore* endpoints = m_appState.GetEndpointStore();
    SecretsStore*  secrets   = m_appState.GetSecretsStore();
    if (!endpoints || !secrets) {
        m_chatDisplay->DisplaySystemMessage("Remote endpoints are unavailable.");
        return false;
    }

    // Resolve into a ready-to-send target (pulls the API key from
    // SecretsStore on the UI thread). On failure the reason explains
    // whether the endpoint is unknown or the key is missing.
    InferenceTarget target;
    std::string reason;
    if (!endpoints->ResolveTarget(endpointId, wireModel, *secrets, target, reason)) {
        m_chatDisplay->DisplaySystemMessage(reason);
        return false;
    }

    // Continue the current conversation across the switch, like a local
    // model switch — each assistant turn is stamped with its own model.
    const bool continuing = !m_chatHistory->IsEmpty();
    if (continuing && m_cb.autoSave) m_cb.autoSave();

    // This conversation adopts the chosen remote target.  ModelService
    // retires the local process, installs the app-global target once, and
    // publishes synthesized-ready state to every frame.
    SetConversationPreferredRemoteModel(remoteKey, wireModel);
    m_service.ActivateRemoteTarget(target, remoteKey);
    m_statusDot->SetConnected(true);

    UpdateModelLabel();
    if (m_cb.updateWindowTitle) m_cb.updateWindowTitle();

    // Friendly "<model> ready (remote: <endpoint>)", using configured
    // display names where available.  An endpoint on this PC (Strata,
    // LM Studio, a hand-started llama-server) says "local server" instead:
    // "remote" read as if the model ran somewhere else.
    const EndpointStore::Endpoint* ep = endpoints->FindEndpoint(endpointId);
    auto isLoopbackUrl = [](std::string url) {
        const size_t scheme = url.find("://");
        if (scheme != std::string::npos) url.erase(0, scheme + 3);
        const size_t cut = url.find_first_of("/?#");
        if (cut != std::string::npos) url.erase(cut);
        const size_t at = url.rfind('@');
        if (at != std::string::npos) url.erase(0, at + 1);
        if (!url.empty() && url.front() == '[') {               // [::1]:8080
            const size_t close = url.find(']');
            url = close == std::string::npos ? url.substr(1) : url.substr(1, close - 1);
        } else {
            const size_t port = url.rfind(':');
            if (port != std::string::npos) url.erase(port);
        }
        for (char& c : url) c = (char)lb_ascii::ToLower((unsigned char)c);
        if (url == "localhost" || url == "::1") return true;
        // 127.x.y.z only: a host name like "127.example.com" is not loopback.
        if (url.rfind("127.", 0) != 0) return false;
        for (char c : url) if (c != '.' && (c < '0' || c > '9')) return false;
        return true;
    };
    const char* where = (ep && isLoopbackUrl(ep->baseUrl)) ? "local server" : "remote";
    std::string endpointDisplay = ep ? ep->displayName : endpointId;
    std::string modelDisplay    = wireModel;
    if (ep) {
        for (const auto& m : ep->models) {
            if (m.id == wireModel) { modelDisplay = m.displayName; break; }
        }
    }
    m_chatDisplay->DisplaySystemMessage(
        modelDisplay + " ready (" + where + ": " + endpointDisplay + ")" +
        (continuing ? ". New messages in this chat will use it."
                    : "."));

    if (m_cb.onRemoteActivated) m_cb.onRemoteActivated(target.protocol);

    if (auto* logger = m_appState.GetLogger())
        logger->information("Activated remote model: " + wireModel +
                            " via " + endpointId);

    return true;
}

// ═════════════════════════════════════════════════════════════════
//  SHARED HELPER
// ═════════════════════════════════════════════════════════════════

void ModelSwitcher::UpdateModelLabel()
{
    std::string model = GetConversationModelForSave();
    const bool preferredRemote =
        IsRemoteModelKey(m_conversationSelectionKey);

    // If the stored model looks like a filesystem path (contains a
    // separator) or a .gguf filename, run it through ModelDisplayName
    // for a human-friendly short name. Otherwise it's already a bare
    // model id (e.g. an Ollama tag from the legacy path) — leave it.
    auto shortenModel = [](const std::string& m) -> std::string {
        const bool hasSeparator =
            m.find('\\') != std::string::npos ||
            m.find('/')  != std::string::npos;
        const bool endsWithGguf = EndsWithGguf(m);

        if (hasSeparator || endsWithGguf) {
            return ServerManager::ModelDisplayName(m);
        }
        return m;
    };

    std::string display;
    bool chatgptPlan = false;
    if (preferredRemote) {
        // Remote endpoint: show the endpoint's configured model display
        // name verbatim. The wire id (e.g. "anthropic/claude-sonnet-4.6")
        // contains a '/', so the GGUF-oriented prettifier above would
        // mangle it ("claude-sonnet-4"); skip it entirely here.
        if (EndpointStore* endpoints = m_appState.GetEndpointStore()) {
            std::string endpointId;
            std::string wireModel;
            if (ParseRemoteModelKey(m_conversationSelectionKey,
                                    endpointId, wireModel)) {
                if (const EndpointStore::Endpoint* ep =
                        endpoints->FindEndpoint(endpointId)) {
                    for (const auto& configuredModel : ep->models) {
                        if (configuredModel.id == wireModel) {
                            display = configuredModel.displayName;
                            break;
                        }
                    }
                    // Sign in with ChatGPT UI guideline: say when requests
                    // use the ChatGPT plan, next to the model selector.
                    if (ep->authScheme == EndpointStore::AuthScheme::ChatGpt)
                        chatgptPlan = true;
                }
            }
        }
        if (display.empty()) display = model;   // ad hoc / unknown id
        if (chatgptPlan) display += " \xC2\xB7 Using ChatGPT plan";
    } else {
        // Take the friendly display ("gemma 4 e4b it f16") and reformat it
        // for the pill: "gemma-4-e4b-it · f16".  Hyphens replace the spaces
        // in the identity tokens, and any trailing quantization-like token
        // (f16, bf16, q4_K_M, iq4_NL, ...) gets peeled off as a " · <q>"
        // suffix.  No ▾ caret: the brackets that wrap the pill (added in
        // ui_builder.cpp) carry the affordance.
        display = FormatModelNameForPill(shortenModel(model));
    }
    const wxString displayWx = wxString::FromUTF8(display.c_str());

    if (m_modelLabel->GetLabel() == displayWx) {
        return;
    }

    m_modelLabel->SetLabel(displayWx);

    // Keep the pill compact for short names while still protecting the
    // toolbar from very long GGUF filenames. The static text is created
    // with wxST_NO_AUTORESIZE in ui_builder.cpp, so we manually size it
    // to the measured text width, capped at the old 360px limit where
    // wxST_ELLIPSIZE_MIDDLE can take over.
    int textW = 0;
    int textH = 0;
    m_modelLabel->GetTextExtent(displayWx, &textW, &textH);

    constexpr int kMinModelLabelWidth = 24;
    constexpr int kMaxModelLabelWidth = 360;
    const int labelWidth = std::max(
        kMinModelLabelWidth,
        std::min(textW + 2, kMaxModelLabelWidth));
    const int labelHeight = std::max(textH + 2,
                                     m_modelLabel->GetBestSize().GetHeight());

    m_modelLabel->SetMinSize(wxSize(labelWidth, labelHeight));
    m_modelLabel->SetSize(wxSize(labelWidth, labelHeight));
    m_modelLabel->InvalidateBestSize();

    // Full name stays available on hover even if the toolbar ellipsizes it.
    m_modelLabel->SetToolTip(displayWx);
    if (auto* parent = m_modelLabel->GetParent()) {
        parent->SetToolTip(displayWx);
        parent->Layout();

        if (auto* grandparent = parent->GetParent()) {
            grandparent->Layout();
        }
    }
}

// ═════════════════════════════════════════════════════════════════
//  FIRST-RUN ONBOARDING
// ═════════════════════════════════════════════════════════════════
//
// Two helpers used only from StartInitialServer's first-run branch.
// Kept here (rather than inline) so the branch reads as a sequence of
// high-level steps: "launch downloader → act on result."

std::string ModelSwitcher::LaunchFirstRunDownloader()
{
    if (!m_parentFrame) return "";

    // The dialog reorders Llama 3.2 3B to the top, renders a "Start here"
    // badge next to it, and auto-closes ~1s after a successful download.
    // ShowModal blocks until that happens (or the user dismisses).
    ModelDownloaderDialog dlg(m_parentFrame, &m_appState.GetTheme(),
                              /*firstRunMode=*/true);
    int result = dlg.ShowModal();

    // EndModal(wxID_OK) from the auto-close timer signals success.
    // Any other path (user clicked Close, pressed Escape, X-button)
    // returns wxID_CANCEL and we treat it as a dismissal. The explicit
    // path-nonempty check is belt-and-braces: if something upstream
    // ever returns wxID_OK without a completed download, we'd still
    // refuse to pretend onboarding succeeded.
    if (result == wxID_OK && !dlg.GetDownloadedModelPath().empty()) {
        if (auto* logger = m_appState.GetLogger())
            logger->information("First-run download succeeded: " +
                                dlg.GetDownloadedModelPath());
        return dlg.GetDownloadedModelPath();
    }

    if (auto* logger = m_appState.GetLogger())
        logger->information("First-run downloader dismissed without download");
    return "";
}

void ModelSwitcher::ShowFirstRunDismissedMessage()
{
    // Option B copy — the existing "No models found" body with one
    // added sentence pointing at the model pill. That pill is where
    // a dismissed user would otherwise have no idea to click, so
    // naming it explicitly gives them a direct way back to the
    // downloader without opening Settings.
    m_statusDot->SetConnected(false);
    m_chatDisplay->DisplaySystemMessage(
        "No model installed yet.\n\n"
        "LlamaBoss needs a local AI model before you can start chatting.\n"
        "You can return to the model downloader any time by clicking\n"
        "the model name at the top of the window, or by opening\n"
        "Settings \xe2\x86\x92 Download Models.\n\n"
        "Models are saved to:\n" + ServerManager::GetModelsDir());
}
