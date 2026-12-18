// endpoint_store.h
//
// Persisted configuration for remote, OpenAI-compatible inference
// endpoints (OpenRouter, OpenAI, etc.). Sibling to SecretsStore:
// EndpointStore holds the NON-secret connection config — base URL,
// chat path, headers, protocol, and the list of selectable models —
// plus which SecretsStore provider/key holds the API key. The key
// itself never lives here; it stays in SecretsStore.
//
// One JSON file at:
//     %LOCALAPPDATA%\LlamaBoss\endpoints.json
//
//   {
//     "version": 1,
//     "endpoints": [
//       {
//         "id": "openrouter",
//         "display_name": "OpenRouter",
//         "base_url": "https://openrouter.ai/api",
//         "chat_path": "/v1/chat/completions",
//         "auth_scheme": "bearer",
//         "secret_provider": "openrouter",
//         "secret_key": "api_key",
//         "protocol": "native",
//         "extra_headers": { "HTTP-Referer": "https://llamaboss.com",
//                            "X-Title": "LlamaBoss" },
//         "models": [
//           { "id": "anthropic/claude-sonnet-4.6",
//             "display_name": "Claude Sonnet 4.6" },
//           { "id": "google/gemini-2.5-flash-image",
//             "display_name": "Nano Banana",
//             "image_output": true },
//           { "id": "gpt-5.6-luna",
//             "display_name": "GPT-5.6 Luna",
//             "no_tools": true }
//         ]
//       }
//     ]
//   }
//
// Lifetime:
//   * Owned by AppState (one per process), lazily constructed.
//   * UI-thread mutation. ResolveTarget() reads SecretsStore (which is
//     UI-thread-only), so build targets on the UI thread before handing
//     them to the worker.
//
#pragma once

#include <string>
#include <vector>
#include <utility>

#include "tool_protocol.h"      // ToolProtocol
#include "inference_target.h"   // InferenceTarget (ResolveTarget output)

class SecretsStore;

class EndpointStore
{
public:
    // One selectable model offered by an endpoint.
    struct Model {
        std::string id;            // wire model id, e.g. "anthropic/claude-sonnet-4.6"
        std::string displayName;   // human label for the picker

        // True for image-generation models served over chat
        // completions (OpenRouter's google/gemini-*-image family,
        // FLUX, etc.).  Selecting such a model makes the request
        // builder omit the tool catalog (providers for these models
        // reject tool-bearing requests) and add
        // "modalities": ["image", "text"] so the provider actually
        // returns image data.  Persisted as "image_output": true.
        bool imageOutput = false;

        // True for chat/reasoning-only models that reject any request
        // carrying function tools.  The selected model bypasses Agent
        // mode for the turn: no native tools array, no XML tool prompt,
        // and no AgentController loop.  Reasoning fields are otherwise
        // unchanged.  Persisted as "no_tools": true.
        bool noTools = false;

        // Picker membership is independent of behavior. Hidden records
        // remain available to existing chats and to the provider editor.
        // Absent in older endpoints.json files means visible.
        bool showInPicker = true;

        // Context window LlamaBoss budgets for this model, in tokens.
        // 0 = the lane default (kRemoteContextTokens for remote models).
        // Set it for servers whose window is smaller than that default
        // (a local Strata at 128K) so the meter and elision budget match
        // what the server accepts.  Persisted as "context_limit" only
        // when set.
        int contextLimit = 0;

        // Remembered thinking level: the level new chats on this model
        // start with ("off", "on", "low", "medium", "high" or "xhigh";
        // empty = Auto).  Set by the provider dialog's THINKING and
        // updated whenever a level is picked on the thinking chip for
        // this model.  It only seeds new chats -- a chat on Auto still
        // sends nothing.  Persisted as "default_thinking" only when set;
        // an older build ignores the field.
        std::string defaultThinking;
    };

    // How the API key is presented on the wire.
    enum class AuthScheme {
        Bearer,     // Authorization: Bearer <key>   (OpenAI, OpenRouter)
        XApiKey,    // x-api-key: <key>              (Anthropic-native, future)
        None,       // no auth header at all — local or SSH-tunneled
                    // servers with no credential check (FreeToken,
                    // llama-server, vLLM without --api-key).
                    // ResolveTarget skips the SecretsStore lookup
                    // entirely, so no key needs to exist.
                    // Persisted as "auth_scheme": "none".
        ChatGpt     // "Sign in with ChatGPT": requests run on the user's
                    // ChatGPT Plus/Pro plan.  No API key; the credential
                    // is an OAuth token held by lb_chatgpt::Auth for the
                    // account in Endpoint::chatgptAccount.  Transport is
                    // fixed: https://api.openai.com + /v1/responses.
                    // Persisted as "auth_scheme": "chatgpt".
    };

    struct Endpoint {
        std::string  id;                  // stable internal id, e.g. "openrouter"
        std::string  displayName;         // "OpenRouter"
        std::string  baseUrl;             // "https://openrouter.ai/api"
        std::string  chatPath = "/v1/chat/completions";
        AuthScheme   authScheme = AuthScheme::Bearer;
        std::string  secretProvider;      // SecretsStore provider, e.g. "openrouter"
        std::string  secretKey = "api_key";
        ToolProtocol protocol = ToolProtocol::Native;
        std::vector<std::pair<std::string, std::string>> extraHeaders;
        std::vector<Model> models;

        // Optional reasoning-dialect override for /think, persisted as
        // "reasoning_dialect" only when non-empty:
        //   ""            -> auto: ResolveTarget sniffs the base URL
        //                    (api.openai.com hosts get the OpenAI
        //                    reasoning_effort string; everything else
        //                    keeps the historical OpenRouter-style
        //                    reasoning object)
        //   "openai"      -> force reasoning_effort string field
        //   "openrouter"  -> force reasoning object
        //   "template"    -> force chat_template_kwargs.enable_thinking
        //                    (remote servers that apply the model's own
        //                    chat template: FreeToken, vLLM, SGLang)
        // Editable in the endpoint dialog's Advanced pane ("Reasoning
        // dialect"); values hand-edited into endpoints.json round-trip
        // through the editor unchanged.
        std::string reasoningDialect;

        // AuthScheme::ChatGpt only: the issued Sign in with ChatGPT
        // client id ("oaiapp_...") that identifies the signed-in ChatGPT
        // account.  Persisted as "chatgpt_account" only when non-empty.
        // Empty on a ChatGPT endpoint means "not signed in yet".
        std::string chatgptAccount;
    };

    EndpointStore() = default;
    ~EndpointStore() = default;

    // Model::defaultThinking vocabulary: lowercase "off", "on", "low",
    // "medium", "high" or "xhigh".  Anything else (including "auto" and
    // empty) means no default and returns "".
    static std::string NormalizeThinkingToken(std::string token)
    {
        for (char& c : token)
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        static const char* const known[] = { "off", "on", "low", "medium", "high", "xhigh" };
        for (const char* k : known)
            if (token == k) return token;
        return std::string();
    }

    // Absolute path to endpoints.json (creates the parent dir on first
    // call; never creates the file itself).
    static std::string GetEndpointsFilePath();

    // Load from disk. A MISSING file seeds a single default OpenRouter
    // endpoint so the picker has something usable before the user opens
    // the editor. A present-but-empty file is respected as-is (so a user
    // who deletes every endpoint doesn't get one re-seeded). Malformed
    // JSON (or an unreadable file) seeds the default in memory, keeps a
    // copy of the file, and marks the store load-failed: Save() refuses
    // to write until Load() succeeds or ResetAfterFailedLoad() is called.
    bool Load();

    // Atomically rewrite endpoints.json from the in-memory list.  Returns
    // false without writing while LoadFailed().
    bool Save();

    // Load-failure state (see Load).  ResetAfterFailedLoad is the
    // explicit "start fresh" choice: it re-enables Save().
    bool LoadFailed() const { return m_loadFailed; }
    const std::string& LoadError() const { return m_loadError; }
    const std::string& LoadBackupPath() const { return m_loadBackupPath; }
    void ResetAfterFailedLoad();

    const std::vector<Endpoint>& Endpoints() const { return m_endpoints; }

    // Find by id; nullptr if absent.
    const Endpoint* FindEndpoint(const std::string& id) const;

    // Add a new endpoint or replace an existing one with the same id.
    void UpsertEndpoint(const Endpoint& ep);

    // Remove an endpoint by id (no-op if absent).
    void RemoveEndpoint(const std::string& id);

    // Resolve an (endpoint id, wire model id) pair into a ready-to-send
    // InferenceTarget, pulling the API key from SecretsStore. Returns
    // false with a human-readable reason when the endpoint is unknown or
    // no key is configured. useTls is derived from the base URL scheme.
    bool ResolveTarget(const std::string&  endpointId,
                       const std::string&  wireModelId,
                       const SecretsStore& secrets,
                       InferenceTarget&    out,
                       std::string&        outReason) const;

private:
    void SeedDefaults();   // single default OpenRouter endpoint

    std::vector<Endpoint> m_endpoints;
    bool m_loaded = false;
    bool m_loadFailed = false;
    std::string m_loadError;
    std::string m_loadBackupPath;
};
