// tool_protocol.cpp

#include "tool_protocol.h"

#include <wx/fileconf.h>
#include <wx/filename.h>
#include <wx/string.h>
#include <wx/thread.h>

#include <Poco/Exception.h>
#include <Poco/SHA1Engine.h>
#include <Poco/DigestStream.h>

#include <map>
#include <mutex>
#include <ostream>
#include <vector>
#include "ui_event_post.h"

wxDEFINE_EVENT(wxEVT_TOOL_PROTOCOL_DETECTED, wxThreadEvent);

namespace {

// Cache schema version.  Bump when changing how cache values are
// formatted or what protocols are stored.  Older entries with a
// different version prefix are treated as cache misses.
// v3: the smoke test now disables thinking and allows 512 tokens.  v2
// verdicts for reasoning models (Qwen3.8: thinks first by default) were
// mostly "xml" because 64 tokens ran out inside the thinking block before
// any tool call -- so every cached v2 result is re-probed once.
// v4: a missing heuristic marker no longer concludes "xml" (the smoke test
// always runs), and a probe that never got an answer from the server
// (server stopped/reloaded mid-probe: connection refused or reset) is no
// longer cached.  v3 xml verdicts could come from either, and were saved
// even when the UI dropped the result as stale without logging it -- so
// every cached v3 result is re-probed once.
// v5: the key now covers the model, mmproj and llama-server FILES (size
// and modified time as well as path), so a model replaced in place or a
// llama.cpp update re-probes; a smoke-test timeout is no longer cached
// (it measured speed or a busy slot, not tool support).  v4 keys hashed
// paths only and are pruned on the next write.
constexpr const char* kCacheSchema = "v5";

// Cache entries older than this (in seconds) are treated as misses
// and re-probed.  Long enough that a typical user never re-probes
// a stable model; short enough that template bugs fixed in a new
// llama-server release get re-evaluated within a month.
constexpr long long kCacheMaxAgeSeconds = 30LL * 24 * 60 * 60;  // 30 days

constexpr const char* kCacheConfigSection = "ToolCapabilities";

// Path normalized so mixed separators / case name the same file
// (same rule as the KV slot cache key in server_manager.cpp).
std::string NormalizeForKey(const std::string& path)
{
    std::string out = path;
    for (char& c : out) {
        if (c == '\\') c = '/';
#ifdef __WXMSW__
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
    }
    return out;
}

// "<normalized path>|sz=<bytes>|mt=<ticks>" -- the file's identity, not
// just its name.  A .gguf replaced in place keeps its path but not its
// size/time.  Empty path stays empty (no mmproj).  If a stat fails the
// field is simply left out: a spurious miss re-probes (slow but
// correct), never a wrong hit.
std::string FileIdentity(const std::string& path)
{
    if (path.empty()) return std::string();
    std::string id = NormalizeForKey(path);
    wxFileName fn(wxString::FromUTF8(path));
    const wxULongLong sz = fn.GetSize();
    if (sz != wxInvalidSize) {
        id += "|sz=";
        id += sz.ToString().ToUTF8().data();
    }
    wxDateTime mtime;
    if (fn.GetTimes(nullptr, &mtime, nullptr) && mtime.IsValid()) {
        id += "|mt=";
        id += std::to_string(static_cast<long long>(mtime.GetTicks()));
    }
    return id;
}

// SHA-1 hex over the schema tag and the three file identities.
// Computed on the UI thread at kickoff (one stat per file), so the
// worker and the later UI-thread save use exactly the key the lookup
// used, even if a file changes while the probe runs.
std::string CacheKey(const std::string& modelPath,
                     const std::string& mmprojPath,
                     const std::string& serverBinaryPath)
{
    const char kSep = '\x1f';
    Poco::SHA1Engine sha;
    Poco::DigestOutputStream dos(sha);
    dos << "toolproto-" << kCacheSchema << kSep
        << FileIdentity(modelPath) << kSep
        << FileIdentity(mmprojPath) << kSep
        << FileIdentity(serverBinaryPath);
    dos.flush();
    return Poco::DigestEngine::digestToHex(sha.digest());
}

// Stringify "v1|native|<unix_seconds>".  Inverse of ParseCacheValue.
std::string FormatCacheValue(ToolProtocol p)
{
    long long now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::ostringstream os;
    os << kCacheSchema << "|"
       << ((p == ToolProtocol::Native) ? "native" : "xml") << "|"
       << now;
    return os.str();
}

// Parse a cache value back to (protocol, age_seconds).  Returns
// false on schema mismatch, malformed value, or unrecognized
// protocol token.  ageSeconds is set to 0 on parse failure.
bool ParseCacheValue(const std::string& value,
                     ToolProtocol&      protoOut,
                     long long&         ageSecondsOut)
{
    ageSecondsOut = 0;
    protoOut      = ToolProtocol::Unknown;

    // "v1|native|1761598123" — three pipe-separated fields.
    size_t p1 = value.find('|');
    if (p1 == std::string::npos) return false;
    size_t p2 = value.find('|', p1 + 1);
    if (p2 == std::string::npos) return false;

    std::string schema = value.substr(0, p1);
    std::string proto  = value.substr(p1 + 1, p2 - p1 - 1);
    std::string when   = value.substr(p2 + 1);

    if (schema != kCacheSchema) return false;

    if      (proto == "native") protoOut = ToolProtocol::Native;
    else if (proto == "xml")    protoOut = ToolProtocol::Xml;
    else return false;

    long long whenSec = 0;
    try { whenSec = std::stoll(when); }
    catch (...) { return false; }

    long long now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    ageSecondsOut = now - whenSec;
    return true;
}

// Heuristic scan over a chat_template string.  Returns true if any
// of the known tool-call markers appear anywhere.  Case-sensitive
// — these markers are literal substrings emitted by the templates
// we care about (Hermes 2 Pro, Qwen 2.5, Llama 3.x).
bool TemplateHasToolMarkers(const std::string& tmpl)
{
    if (tmpl.empty()) return false;

    static const char* kMarkers[] = {
        "tool_calls",
        "tool_call_id",
        "<tool_call>",
        "<|tool_call|>",
        "<|python_tag|>",
        "tool_use",
        // "tools" alone is too generic — many templates mention
        // "tools" in unrelated contexts.  We rely on the more
        // specific markers above.
    };

    for (const char* needle : kMarkers) {
        if (tmpl.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// Step 1: GET /props.  Returns the JSON object on success, nullptr
// on any failure.  Times out at 5 seconds — /props is a synchronous
// in-memory query inside llama-server, so anything slower than that
// indicates the server is hung or unreachable.
Poco::JSON::Object::Ptr FetchProps(const std::string& baseUrl)
{
    try {
        Poco::URI uri(baseUrl + "/props");
        Poco::Net::HTTPClientSession sess(uri.getHost(), uri.getPort());
        sess.setTimeout(Poco::Timespan(5, 0));

        Poco::Net::HTTPRequest req(Poco::Net::HTTPRequest::HTTP_GET,
                                   uri.getPathAndQuery());
        sess.sendRequest(req);

        Poco::Net::HTTPResponse resp;
        std::istream& in = sess.receiveResponse(resp);
        std::string body;
        Poco::StreamCopier::copyToString(in, body);

        if (resp.getStatus() != Poco::Net::HTTPResponse::HTTP_OK) {
            return nullptr;
        }

        Poco::JSON::Parser parser;
        auto var = parser.parse(body);
        return var.extract<Poco::JSON::Object::Ptr>();
    }
    catch (...) {
        return nullptr;
    }
}

// Step 2: heuristic.  Any tool marker in either the default or the
// tool-use chat template counts as "could possibly emit tool_calls."
// Informational only since cache schema v4: new model families invent
// their own template tokens (Inkling 2 declares tools with
// "tool_declare" / "<|content_xml|>"), so a missing marker is reported
// in the log but never decides the protocol.  The smoke test in step 3
// is the actual confirmation.
bool RunHeuristic(const Poco::JSON::Object::Ptr& props,
                  std::string&                   reasonOut)
{
    if (!props) {
        reasonOut = "no /props payload";
        return false;
    }

    auto extractString = [&](const std::string& key) -> std::string {
        if (!props->has(key)) return {};
        try {
            return props->getValue<std::string>(key);
        }
        catch (...) {
            return {};
        }
    };

    std::string tmpl     = extractString("chat_template");
    std::string toolTmpl = extractString("chat_template_tool_use");

    if (TemplateHasToolMarkers(tmpl) || TemplateHasToolMarkers(toolTmpl)) {
        reasonOut = "chat_template carries tool markers";
        return true;
    }

    reasonOut = "no known tool markers in chat templates";
    return false;
}

// Outcome of the smoke test.  Only an answer from the server is a
// verdict about the model; a request that never completed says nothing
// about it and must not be cached.
enum class SmokeOutcome {
    Native,      // tool_calls[0] named pwd -- native confirmed
    NotNative,   // the server answered, but not with a pwd tool call
    NoAnswer,    // connection refused/reset -- server gone mid-probe
    TimedOut,    // no reply within 60 s -- slow model or busy slot
};

// Step 3: smoke test.  POST a minimal /v1/chat/completions request
// with one tool defined (`pwd`, no side effects), tool_choice set
// to "required", and a user message that should trigger it.  If
// the response contains a tool_calls array with a function whose
// name is "pwd", native is confirmed.  Anything else fails the
// test and we fall back to XML for this model.
SmokeOutcome RunSmokeTest(const std::string& baseUrl,
                          std::string&       reasonOut)
{
    // Build the request body.
    Poco::JSON::Object::Ptr body = new Poco::JSON::Object;
    body->set("model", "any");          // llama-server ignores this
    // Reasoning models think before answering, and a 64-token budget was
    // spent entirely inside <think>: no tool call, smoke test failed, model
    // cached as XML for 30 days.  The probe asks whether the server+template
    // can emit native tool_calls, not whether the model reasons, so thinking
    // is switched off (templates that do not read the flag ignore it) and
    // the budget leaves room for a model that thinks anyway.
    body->set("max_tokens", 512);
    body->set("temperature", 0.0);
    body->set("tool_choice", "required");
    {
        Poco::JSON::Object::Ptr kwargs = new Poco::JSON::Object;
        kwargs->set("enable_thinking", false);
        body->set("chat_template_kwargs", kwargs);
    }

    // messages: [{role:"user", content:"What working directory am I in?"}]
    Poco::JSON::Array::Ptr messages = new Poco::JSON::Array;
    {
        Poco::JSON::Object::Ptr m = new Poco::JSON::Object;
        m->set("role",    std::string("user"));
        m->set("content", std::string("What working directory am I in?"));
        messages->add(m);
    }
    body->set("messages", messages);

    // tools: [{type:"function", function:{name:"pwd", description, parameters}}]
    Poco::JSON::Array::Ptr tools = new Poco::JSON::Array;
    {
        Poco::JSON::Object::Ptr fn = new Poco::JSON::Object;
        fn->set("name",        std::string("pwd"));
        fn->set("description", std::string(
            "Return the current working directory."));

        Poco::JSON::Object::Ptr params = new Poco::JSON::Object;
        params->set("type", std::string("object"));
        Poco::JSON::Object::Ptr props = new Poco::JSON::Object;
        params->set("properties", props);
        fn->set("parameters", params);

        Poco::JSON::Object::Ptr tool = new Poco::JSON::Object;
        tool->set("type",     std::string("function"));
        tool->set("function", fn);
        tools->add(tool);
    }
    body->set("tools", tools);

    std::string requestJson;
    {
        std::ostringstream os;
        body->stringify(os);
        requestJson = os.str();
    }

    // POST.
    std::string responseText;
    try {
        Poco::URI uri(baseUrl + "/v1/chat/completions");
        Poco::Net::HTTPClientSession sess(uri.getHost(), uri.getPort());
        // 60 seconds: the request is ~300 bytes and a tool_call object is
        // ~30 tokens, but a model that ignores enable_thinking may spend up
        // to the 512-token budget first.
        sess.setTimeout(Poco::Timespan(60, 0));

        Poco::Net::HTTPRequest req(Poco::Net::HTTPRequest::HTTP_POST,
                                   uri.getPathAndQuery(),
                                   Poco::Net::HTTPMessage::HTTP_1_1);
        req.setContentType("application/json");
        req.setContentLength(static_cast<std::streamsize>(requestJson.size()));

        std::ostream& body_os = sess.sendRequest(req);
        body_os << requestJson;

        Poco::Net::HTTPResponse resp;
        std::istream& in = sess.receiveResponse(resp);
        Poco::StreamCopier::copyToString(in, responseText);

        if (resp.getStatus() != Poco::Net::HTTPResponse::HTTP_OK) {
            reasonOut = "smoke test HTTP " +
                        std::to_string(static_cast<int>(resp.getStatus()));
            return SmokeOutcome::NotNative;   // the server answered: a verdict
        }
    }
    catch (const Poco::TimeoutException& ex) {
        // No reply within 60 s.  That measures the model's speed (a
        // partly-offloaded model that thinks through all 512 tokens) or a
        // slot busy with another request -- not whether the template can
        // emit tool_calls.  XML for this session; never cached, so the
        // next load asks again instead of locking XML in for 30 days.
        reasonOut = std::string("smoke test timed out: ") + ex.displayText();
        return SmokeOutcome::TimedOut;
    }
    catch (const std::exception& ex) {
        reasonOut = std::string("smoke test got no answer: ") + ex.what();
        return SmokeOutcome::NoAnswer;
    }
    catch (...) {
        reasonOut = "smoke test got no answer: unknown exception";
        return SmokeOutcome::NoAnswer;
    }

    // Parse the response and look for choices[0].message.tool_calls[0]
    // with function.name == "pwd".
    try {
        Poco::JSON::Parser parser;
        auto var  = parser.parse(responseText);
        auto root = var.extract<Poco::JSON::Object::Ptr>();
        if (!root) {
            reasonOut = "smoke test: response not a JSON object";
            return SmokeOutcome::NotNative;
        }

        auto choices = root->getArray("choices");
        if (!choices || choices->size() == 0) {
            reasonOut = "smoke test: no choices in response";
            return SmokeOutcome::NotNative;
        }

        auto choice0 = choices->getObject(0);
        if (!choice0) {
            reasonOut = "smoke test: choices[0] not an object";
            return SmokeOutcome::NotNative;
        }

        auto message = choice0->getObject("message");
        if (!message) {
            reasonOut = "smoke test: choices[0].message missing";
            return SmokeOutcome::NotNative;
        }

        if (!message->has("tool_calls")) {
            reasonOut = "smoke test: message.tool_calls absent";
            return SmokeOutcome::NotNative;
        }

        auto toolCalls = message->getArray("tool_calls");
        if (!toolCalls || toolCalls->size() == 0) {
            reasonOut = "smoke test: tool_calls absent or empty";
            return SmokeOutcome::NotNative;
        }

        auto call0 = toolCalls->getObject(0);
        if (!call0) {
            reasonOut = "smoke test: tool_calls[0] not an object";
            return SmokeOutcome::NotNative;
        }

        auto fn = call0->getObject("function");
        if (!fn) {
            reasonOut = "smoke test: tool_calls[0].function missing";
            return SmokeOutcome::NotNative;
        }

        std::string name;
        try { name = fn->getValue<std::string>("name"); }
        catch (...) { name.clear(); }

        if (name != "pwd") {
            reasonOut = "smoke test: tool name was '" + name +
                        "', expected 'pwd'";
            return SmokeOutcome::NotNative;
        }

        reasonOut = "smoke test: native tool_calls confirmed";
        return SmokeOutcome::Native;
    }
    catch (const std::exception& ex) {
        reasonOut = std::string("smoke test parse exception: ") + ex.what();
        return SmokeOutcome::NotNative;
    }
    catch (...) {
        reasonOut = "smoke test: unknown parse exception";
        return SmokeOutcome::NotNative;
    }
}


bool SafeQueueProtocolDetectionResult(
    wxEvtHandler*                    handler,
    std::weak_ptr<std::atomic<bool>> aliveToken,
    const ProtocolDetectionResult&   result)
{
    if (!handler) return false;

    auto* ev = new wxThreadEvent(wxEVT_TOOL_PROTOCOL_DETECTED);
    ev->SetPayload<ProtocolDetectionResult>(result);
    return LbQueueEventIfAlive(handler, aliveToken, ev);
}

// ─── Shared probe bookkeeping ───────────────────────────────────
// One probe per (server launch, model, mmproj).  Windows that ask while
// it runs join the waiter list and all receive the result.  Heap
// allocated and never freed: a detached worker can still be finishing
// during static destruction at exit.

struct ProbeWaiter {
    wxEvtHandler*                    handler;
    std::weak_ptr<std::atomic<bool>> alive;
};

std::mutex& ProbeMutex()
{
    static std::mutex* m = new std::mutex;
    return *m;
}

std::map<std::string, std::vector<ProbeWaiter>>& InFlightProbes()
{
    static auto* m = new std::map<std::string, std::vector<ProbeWaiter>>;
    return *m;
}

std::string InFlightKey(std::uint32_t generation,
                        const std::string& baseUrl,
                        const std::string& modelPath,
                        const std::string& mmprojPath)
{
    const char kSep = '\x1f';
    return std::to_string(generation) + kSep + baseUrl + kSep +
           NormalizeForKey(modelPath) + kSep + NormalizeForKey(mmprojPath);
}

// Posts one copy of `result` to every window waiting on `waitKey`, and
// retires the key so a later launch starts its own probe.
void DeliverToWaiters(const std::string& waitKey,
                      const ProtocolDetectionResult& result)
{
    std::vector<ProbeWaiter> waiters;
    {
        std::lock_guard<std::mutex> lock(ProbeMutex());
        auto it = InFlightProbes().find(waitKey);
        if (it != InFlightProbes().end()) {
            waiters.swap(it->second);
            InFlightProbes().erase(it);
        }
    }
    for (const ProbeWaiter& w : waiters) {
        auto* ev = new wxThreadEvent(wxEVT_TOOL_PROTOCOL_DETECTED);
        ev->SetPayload<ProtocolDetectionResult>(result);
        LbQueueEventIfAlive(w.handler, w.alive, ev);   // owns ev either way
    }
}

// ─── Worker ─────────────────────────────────────────────────────
// Runs /props + heuristic + smoke test, delivers to every waiter, and
// self-deletes (wxTHREAD_DETACHED).  Never touches wxFileConfig: the
// cache write rides on the result and is made by the UI thread.
class ProtocolProbeWorker : public wxThread
{
public:
    ProtocolProbeWorker(std::string waitKey,
                        std::string baseUrl,
                        std::string modelPath,
                        std::string cacheKey)
        : wxThread(wxTHREAD_DETACHED)
        , m_waitKey(std::move(waitKey))
        , m_baseUrl(std::move(baseUrl))
        , m_modelPath(std::move(modelPath))
        , m_cacheKey(std::move(cacheKey))
    {
    }

protected:
    ExitCode Entry() override
    {
        ProtocolDetectionResult result;
        result.modelPath = m_modelPath;
        result.cacheHit  = false;

        // Step 1: /props
        auto props = FetchProps(m_baseUrl);

        // /props is an in-memory query; no answer means the server is
        // gone or hung (stopped, ejected or reloaded while this probe
        // ran).  That says nothing about the model, so use XML for this
        // session and do NOT cache it -- the next load probes again.
        if (!props) {
            result.protocol = ToolProtocol::Xml;
            result.reason   = "no /props payload - xml for this session, not cached";
            DeliverToWaiters(m_waitKey, result);
            return (ExitCode)0;
        }

        // Step 2: heuristic -- logged, but no longer decides anything.
        std::string reason;
        RunHeuristic(props, reason);

        // Step 3: smoke test, always.
        std::string smokeReason;
        const SmokeOutcome smoke = RunSmokeTest(m_baseUrl, smokeReason);
        result.protocol = (smoke == SmokeOutcome::Native) ? ToolProtocol::Native
                                                          : ToolProtocol::Xml;
        result.reason   = reason + "; " + smokeReason;
        if (smoke == SmokeOutcome::NoAnswer || smoke == SmokeOutcome::TimedOut) {
            result.reason += " - xml for this session, not cached";
        } else {
            result.cacheKey       = m_cacheKey;
            result.cacheValue     = FormatCacheValue(result.protocol);
            result.cacheCommitted = std::make_shared<std::atomic<bool>>(false);
        }

        DeliverToWaiters(m_waitKey, result);
        return (ExitCode)0;
    }

private:
    std::string m_waitKey;
    std::string m_baseUrl;
    std::string m_modelPath;
    std::string m_cacheKey;
};

// ─── Cache I/O (UI thread) ──────────────────────────────────────

bool LoadCachedProtocol(const std::string& cacheKey, ToolProtocol& out)
{
    out = ToolProtocol::Unknown;

    wxFileConfig cfg("LlamaBoss");
    cfg.SetPath(wxString::FromUTF8(std::string("/") + kCacheConfigSection));

    wxString value;
    const bool found = cfg.Read(wxString::FromUTF8(cacheKey), &value);
    if (!found || value.IsEmpty()) return false;

    ToolProtocol proto = ToolProtocol::Unknown;
    long long age = 0;
    if (!ParseCacheValue(std::string(value.ToUTF8().data()), proto, age))
        return false;

    if (age < 0 || age > kCacheMaxAgeSeconds) return false;

    out = proto;
    return true;
}

} // anonymous namespace

const char* ToolProtocolName(ToolProtocol p)
{
    switch (p) {
        case ToolProtocol::Native:  return "native";
        case ToolProtocol::Xml:     return "xml";
        case ToolProtocol::Unknown: return "unknown";
    }
    return "unknown";
}

void CommitProtocolCacheEntry(const ProtocolDetectionResult& result)
{
    if (result.cacheKey.empty() || result.cacheValue.empty()) return;
    if (result.cacheCommitted &&
        result.cacheCommitted->exchange(true, std::memory_order_acq_rel))
        return;   // another window already saved this probe's verdict

    wxFileConfig cfg("LlamaBoss");
    cfg.SetPath(wxString::FromUTF8(std::string("/") + kCacheConfigSection));

    // Prune while we're here: entries from older schemas (v4 keys were
    // path-only and can never be looked up again) and expired ones.
    // Collect first -- deleting while enumerating is not safe.
    std::vector<wxString> stale;
    {
        wxString name;
        long cookie = 0;
        bool more = cfg.GetFirstEntry(name, cookie);
        while (more) {
            wxString v;
            ToolProtocol p = ToolProtocol::Unknown;
            long long age = 0;
            if (!cfg.Read(name, &v) ||
                !ParseCacheValue(std::string(v.ToUTF8().data()), p, age) ||
                age < 0 || age > kCacheMaxAgeSeconds)
                stale.push_back(name);
            more = cfg.GetNextEntry(name, cookie);
        }
    }
    for (const wxString& name : stale)
        cfg.DeleteEntry(name, /*bDeleteGroupIfEmpty=*/false);

    cfg.Write(wxString::FromUTF8(result.cacheKey),
              wxString::FromUTF8(result.cacheValue));
    cfg.Flush();
}

// ─── Public kickoff ─────────────────────────────────────────────

bool KickOffToolProtocolDetection(
    wxEvtHandler*                    handler,
    std::weak_ptr<std::atomic<bool>> aliveToken,
    const std::string&               baseUrl,
    const std::string&               modelPath,
    const std::string&               mmprojPath,
    bool                             serverJinjaEnabled,
    std::uint32_t                    serverLaunchGeneration,
    const std::string&               serverBinaryPath)
{
    if (!handler || modelPath.empty()) return false;

    // Native tool calling is impossible if this particular server
    // process was not launched with --jinja. Return XML immediately
    // and deliberately do NOT cache that result. A later launch of
    // the same model with --jinja should still get a fresh probe.
    if (!serverJinjaEnabled) {
        ProtocolDetectionResult r;
        r.protocol  = ToolProtocol::Xml;
        r.cacheHit  = false;
        r.modelPath = modelPath;
        r.reason    = "server is running without --jinja; native tool calling unavailable";

        return SafeQueueProtocolDetectionResult(handler, aliveToken, r);
    }

    // Cache hit fast-path: post the cached result on this thread,
    // no worker needed.  Use wxQueueEvent so the handler still
    // sees it on its event-processing thread and not synchronously
    // mid-OnServerReady.
    const std::string cacheKey = CacheKey(modelPath, mmprojPath, serverBinaryPath);
    ToolProtocol cached = ToolProtocol::Unknown;
    if (LoadCachedProtocol(cacheKey, cached)) {
        ProtocolDetectionResult r;
        r.protocol  = cached;
        r.cacheHit  = true;
        r.modelPath = modelPath;
        r.reason    = "cache hit";

        return SafeQueueProtocolDetectionResult(handler, aliveToken, r);
    }

    // Cache miss.  Join the probe already running for this launch, if
    // any -- llama-server has one slot, so a second smoke test would
    // only queue behind the first and risk the 60 s timeout.
    const std::string waitKey =
        InFlightKey(serverLaunchGeneration, baseUrl, modelPath, mmprojPath);
    {
        std::lock_guard<std::mutex> lock(ProbeMutex());
        auto& inFlight = InFlightProbes();
        auto it = inFlight.find(waitKey);
        if (it != inFlight.end()) {
            it->second.push_back({ handler, aliveToken });
            return true;
        }
        inFlight[waitKey].push_back({ handler, aliveToken });
    }

    // First asker: start the worker.  Detached; it delivers to every
    // waiter and self-deletes.
    auto* worker = new ProtocolProbeWorker(waitKey, baseUrl, modelPath, cacheKey);
    if (worker->Run() != wxTHREAD_NO_ERROR) {
        delete worker;
        // Nobody else can have joined: kickoff runs on the UI thread
        // and this is the same call.  Retire the key so the next load
        // tries again.
        std::lock_guard<std::mutex> lock(ProbeMutex());
        InFlightProbes().erase(waitKey);
        return false;
    }
    return true;
}
