// agent_controller.cpp
//
// The agent loop: request building, tool-call parsing (native and XML),
// approval gating, sequential batch dispatch, and loop guards.  All
// emissions go to the sink as typed AgentEvent objects.

#include "agent_controller.h"
#include "lb_string_utils.h"
#include "lb_ascii.h"
#include "transient_error.h"

#include "wait_executor.h"   // WaitExecutor, WaitResult
#include "python_runner.h"
#include "python_session.h"
#include "python_package_recovery.h"  // shared missing-package card + 403 hint
#include "artifact_presentation.h"    // shared "Create ..." card titles
#include "path_safety.h"
#include "var_store.h"

#include "app_state.h"
#include "chat_history.h"
#include "cmd_executor.h"     // CmdResult definition
#include "server_manager.h"    // ModelDisplayName
#include "tool_call_parser.h"
#include "tool_grep.h"         // GrepResult definition
#include "tool_web_fetch.h"    // WebFetchResult definition
#include "tool_router.h"       // BuildToolsArrayJson, GetGlobalRouter
#include "tool_approval.h"     // approval cards
#include "tool_call_elision.h"  // copied-elision-marker guard
#include "lb_sha256.h"          // standalone-write repeat key
#include "announced_step.h"     // announced-next-step-without-a-call detector
#include "completion_outcome.h" // reasoning-only replies count as empty

#include "lb_windows.h"


namespace {

// Single-call fallback for native function calling.  A native turn may
// contain several tool_calls; the whole batch executes sequentially and
// persists the full sidecar via KeepExecutableToolCallsJson — but only
// when every call carries a usable unique id.  When ids are missing or
// ambiguous, the controller uses this conservative helper instead:
// execute one tool, persist only the matching tool_call entry.  Storing
// entries we will not answer would make the next OpenAI-style request
// invalid: assistant.tool_calls contains A+B, but only role:"tool" for A
// exists.
std::string KeepOnlySelectedToolCallJson(const std::string& toolCallsJson,
                                         const std::string& selectedCallId)
{
    if (toolCallsJson.empty()) return std::string();

    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(toolCallsJson);
        Poco::JSON::Array::Ptr arr = var.extract<Poco::JSON::Array::Ptr>();
        if (!arr || arr->empty()) return std::string();

        Poco::JSON::Object::Ptr selected;

        // Prefer the exact id of the invocation we are about to dispatch.
        // This keeps the assistant.tool_calls id aligned with the later
        // role:"tool" message's tool_call_id.
        if (!selectedCallId.empty()) {
            for (size_t i = 0; i < arr->size(); ++i) {
                Poco::JSON::Object::Ptr obj;
                try { obj = arr->getObject(i); } catch (...) { continue; }
                if (!obj) continue;

                try {
                    if (obj->getValue<std::string>("id") == selectedCallId) {
                        selected = obj;
                        break;
                    }
                } catch (...) {
                    // Missing/non-string id. Keep scanning.
                }
            }
        }

        // Fallback: preserve the first object.  This should only matter for
        // malformed provider output where the id is missing, but it is safer
        // than re-attaching the full multi-call array.
        if (!selected) {
            try { selected = arr->getObject(0); } catch (...) { selected = nullptr; }
        }
        if (!selected) return std::string();

        Poco::JSON::Array one;
        one.add(selected);

        std::ostringstream oss;
        one.stringify(oss);
        return oss.str();
    } catch (...) {
        // Fail closed: returning empty avoids storing a full multi-call array
        // that would not match the single tool result we can currently append.
        return std::string();
    }
}

// Multi-call sidecar builder.  Returns a tool_calls array containing
// exactly the entries (in invocation order) whose ids match the
// invocations LlamaBoss is about to execute sequentially.  The
// controller guarantees one role:"tool" reply per executed invocation
// (real result, error result, denied, or skipped), so persisting all of
// them keeps the OpenAI transcript valid:
//   assistant.tool_calls = [A, B, C]
//   role:"tool" tool_call_id=A, then B, then C — consecutive, in order.
//
// Fails closed (returns empty) when any selected invocation has a
// missing or duplicate id, or when an id cannot be found in the source
// array.  The caller then falls back to the conservative single-call
// path, which tolerates id-less providers.
std::string KeepExecutableToolCallsJson(
    const std::string&                 toolCallsJson,
    const std::vector<ToolInvocation>& selected)
{
    if (toolCallsJson.empty() || selected.empty()) return std::string();

    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(toolCallsJson);
        Poco::JSON::Array::Ptr arr = var.extract<Poco::JSON::Array::Ptr>();
        if (!arr || arr->empty()) return std::string();

        // Index source entries by id.  Reject duplicate source ids —
        // pairing would be ambiguous.
        std::map<std::string, Poco::JSON::Object::Ptr> byId;
        for (size_t i = 0; i < arr->size(); ++i) {
            Poco::JSON::Object::Ptr obj;
            try { obj = arr->getObject(i); } catch (...) { continue; }
            if (!obj) continue;

            std::string id;
            try { id = obj->getValue<std::string>("id"); }
            catch (...) { continue; }
            if (id.empty()) continue;

            if (byId.count(id)) return std::string();   // duplicate id
            byId[id] = obj;
        }

        Poco::JSON::Array out;
        std::map<std::string, bool> used;
        for (const ToolInvocation& inv : selected) {
            if (inv.toolCallId.empty()) return std::string();
            if (used.count(inv.toolCallId)) return std::string();
            auto it = byId.find(inv.toolCallId);
            if (it == byId.end()) return std::string();
            used[inv.toolCallId] = true;
            out.add(it->second);
        }
        if (out.size() == 0) return std::string();

        std::ostringstream oss;
        out.stringify(oss);
        return oss.str();
    } catch (...) {
        return std::string();
    }
}




// List the top-level keys of a JSON object payload ("path, contents,
// mode").  Used to enrich native tool-call validation errors: when a
// model invents a parameter name ({"file": "x.txt"} instead of
// {"args": ...}), the generic "requires a path" error gives it nothing
// to correct against, and it burns the malformed budget re-guessing.
// Echoing the keys it actually sent lets it self-correct in one retry.
// Empty string when the payload is not a JSON object or has no keys.
std::string AgentListJsonObjectKeys(const std::string& json)
{
    if (json.empty()) return std::string();
    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(json);
        Poco::JSON::Object::Ptr obj = var.extract<Poco::JSON::Object::Ptr>();
        if (!obj) return std::string();

        std::vector<std::string> names;
        obj->getNames(names);

        std::string out;
        for (const std::string& n : names) {
            if (!out.empty()) out += ", ";
            out += n;
        }
        return out;
    } catch (...) {
        return std::string();
    }
}

// Name the concrete bad VALUES in a native call whose parameter names are
// all correct, so the error says "'start' is 0" instead of a generic
// "wrong type or shape".  Empty when nothing specific is found.
std::string AgentDescribeBadArgValues(const std::string& json)
{
    if (json.empty()) return std::string();
    try {
        Poco::JSON::Parser parser;
        Poco::JSON::Object::Ptr obj =
            parser.parse(json).extract<Poco::JSON::Object::Ptr>();
        if (!obj) return std::string();
        std::vector<std::string> names;
        obj->getNames(names);
        std::string out;
        for (const std::string& n : names) {
            const Poco::Dynamic::Var v = obj->get(n);
            if (v.isString() && v.extract<std::string>().empty()) {
                out += "'" + n + "' is empty. ";
            } else if (v.isNumeric() &&
                       (n == "start" || n == "end" || n == "line" ||
                        n == "lines" || n == "count")) {
                double d = 0;
                try { d = v.convert<double>(); } catch (...) { continue; }
                if (d < 1)
                    out += "'" + n + "' is " + v.convert<std::string>() +
                           "; it must be 1 or more (line numbers start at 1). ";
            }
        }
        while (!out.empty() && out.back() == ' ') out.pop_back();
        return out;
    } catch (...) {
        return std::string();
    }
}

// Compare the keys a native call sent with the tool's parameter schema,
// so the error can say precisely what is wrong: keys that ARE in the
// schema but carry the wrong value shape (read_range
// {path, ranges:[[60,115]]}) must not be reported as "none match".
// Fills three comma-separated lists; returns false when the schema is
// missing or unparsable (caller keeps the generic message).
bool AgentSplitKeysBySchema(const std::string& argsJson,
                            const std::string& schemaJson,
                            std::string&       known,
                            std::string&       unknown,
                            std::string&       missingRequired)
{
    known.clear(); unknown.clear(); missingRequired.clear();
    if (argsJson.empty() || schemaJson.empty()) return false;
    try {
        Poco::JSON::Parser sp;
        Poco::JSON::Object::Ptr schema =
            sp.parse(schemaJson).extract<Poco::JSON::Object::Ptr>();
        if (!schema) return false;
        Poco::JSON::Object::Ptr props = schema->getObject("properties");
        if (!props) return false;

        Poco::JSON::Parser ap;
        Poco::JSON::Object::Ptr args =
            ap.parse(argsJson).extract<Poco::JSON::Object::Ptr>();
        if (!args) return false;

        auto add = [](std::string& list, const std::string& n) {
            if (!list.empty()) list += ", ";
            list += n;
        };
        std::vector<std::string> names;
        args->getNames(names);
        for (const std::string& n : names)
            add(props->has(n) ? known : unknown, n);

        if (Poco::JSON::Array::Ptr req = schema->getArray("required")) {
            for (size_t i = 0; i < req->size(); ++i) {
                std::string r;
                try { r = req->getElement<std::string>(static_cast<unsigned int>(i)); }
                catch (...) { continue; }
                if (!r.empty() && !args->has(r)) add(missingRequired, r);
            }
        }
        return true;
    } catch (...) {
        known.clear(); unknown.clear(); missingRequired.clear();
        return false;
    }
}

// Native function-call arguments are themselves a JSON-encoded string.
// The outer tool_calls array can remain valid even when that inner string
// was truncated by a provider, for example:
//   {"args":"& nvidia-smi ... 2>
//
// Never project that broken wrapper as a legacy PowerShell command.  Doing
// so makes CommandPolicy diagnose the wrapper's opening JSON quote as an
// "unterminated double-quoted string", and persisting the malformed native
// sidecar causes strict providers to reject the next request with HTTP 400.
constexpr const char* kInvalidNativeArgsJsonPrefix =
    "Native tool arguments were incomplete or invalid JSON.";

bool AgentNativeArgsJsonIsValidObject(const std::string& argsJson)
{
    // Some providers emit an empty argument string for no-argument tools.
    // Preserve that compatibility by treating empty as the canonical {}.
    const std::string payload = argsJson.empty() ? std::string("{}") : argsJson;

    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(payload);
        Poco::JSON::Object::Ptr obj = var.extract<Poco::JSON::Object::Ptr>();
        return obj != nullptr;
    } catch (...) {
        return false;
    }
}

// {"arguments": X} where X is an object or a JSON string of an object,
// for a tool whose schema has no "arguments" parameter.  On success
// `out` is X as a JSON object string.  One level only.
bool AgentUnwrapArgumentsEnvelope(const std::string& toolName,
                                  const std::string& argsJson,
                                  std::string&       out)
{
    out.clear();
    if (argsJson.find("\"arguments\"") == std::string::npos) return false;
    try {
        Poco::JSON::Parser ap;
        Poco::JSON::Object::Ptr obj =
            ap.parse(argsJson).extract<Poco::JSON::Object::Ptr>();
        if (!obj || obj->size() != 1 || !obj->has("arguments")) return false;

        const ToolSpec* spec = GetGlobalRouter().Find(toolName);
        if (!spec || spec->parameters_json_schema.empty()) return false;
        Poco::JSON::Parser sp;
        Poco::JSON::Object::Ptr schema =
            sp.parse(spec->parameters_json_schema).extract<Poco::JSON::Object::Ptr>();
        Poco::JSON::Object::Ptr props = schema ? schema->getObject("properties") : nullptr;
        if (!props || props->has("arguments")) return false;

        const Poco::Dynamic::Var inner = obj->get("arguments");
        Poco::JSON::Object::Ptr innerObj;
        if (inner.type() == typeid(Poco::JSON::Object::Ptr)) {
            innerObj = inner.extract<Poco::JSON::Object::Ptr>();
        } else if (inner.isString()) {
            Poco::JSON::Parser ip;
            innerObj = ip.parse(inner.extract<std::string>())
                           .extract<Poco::JSON::Object::Ptr>();
        }
        if (!innerObj || innerObj->size() == 0) return false;

        // At least one inner key must be a real parameter of this tool,
        // otherwise unwrapping only trades one bad shape for another.
        std::vector<std::string> names;
        innerObj->getNames(names);
        bool anyKnown = false;
        for (const std::string& n : names)
            if (props->has(n)) { anyKnown = true; break; }
        if (!anyKnown) return false;

        std::ostringstream oss;
        Poco::JSON::Stringifier::stringify(innerObj, oss);
        out = oss.str();
        return !out.empty();
    } catch (...) {
        out.clear();
        return false;
    }
}

// Whether the Vars\ spool file named by a copied elision marker exists in
// the current conversation workspace.  Only plain Vars\elided_*.txt names
// are looked up; anything else is Unknown.
lb_toolcall_elision::SpoolState AgentSpoolStateForMarker(const std::string& argsJson,
                                                         const std::string& cwd)
{
    using lb_toolcall_elision::SpoolState;
    const std::string rel = lb_toolcall_elision::SpoolPathFromMarker(argsJson);
    if (rel.empty()) return SpoolState::Unknown;
    const std::string prefix = "Vars\\elided_";
    if (rel.compare(0, prefix.size(), prefix) != 0 ||
        rel.find("..") != std::string::npos ||
        rel.find('/') != std::string::npos ||
        rel.find('\\', prefix.size()) != std::string::npos ||
        rel.size() < 4 || rel.compare(rel.size() - 4, 4, ".txt") != 0)
        return SpoolState::Unknown;

    if (cwd.empty()) return SpoolState::Unknown;
    try {
        std::error_code ec;
        const std::filesystem::path abs =
            std::filesystem::path(path_safety::Utf8ToWide(cwd)) /
            path_safety::Utf8ToWide(rel);
        return std::filesystem::is_regular_file(abs, ec) && !ec
            ? SpoolState::Exists : SpoolState::Missing;
    } catch (...) {
        return SpoolState::Unknown;
    }
}

std::string AgentTrimAsciiWhitespace(const std::string& value)
{
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::string();
    const size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string AgentPowerShellTimeoutRangeText()
{
    return std::to_string(kMinPowerShellTimeoutSeconds) + "-" +
           std::to_string(kMaxPowerShellTimeoutSeconds) + " seconds";
}

bool AgentParsePowerShellTimeoutSeconds(const std::string& token,
                                        unsigned long&     timeoutMsOut)
{
    timeoutMsOut = 0;
    const std::string trimmed = AgentTrimAsciiWhitespace(token);
    if (trimmed.empty()) return false;

    try {
        size_t consumed = 0;
        const unsigned long seconds = std::stoul(trimmed, &consumed, 10);
        if (consumed != trimmed.size() ||
            seconds < kMinPowerShellTimeoutSeconds ||
            seconds > kMaxPowerShellTimeoutSeconds) {
            return false;
        }
        timeoutMsOut = seconds * 1000UL;
        return true;
    } catch (...) {
        return false;
    }
}

// Native tool calls carry timeout_seconds as a real JSON property.  Parse it
// separately from ProjectStructuredArgs so it never becomes part of the
// PowerShell command text that is policy-checked or executed.
bool AgentReadNativePowerShellTimeout(const std::string& argsJson,
                                      unsigned long&     timeoutMsOut,
                                      std::string&       errorOut)
{
    timeoutMsOut = 0;
    errorOut.clear();

    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(argsJson.empty() ? std::string("{}") : argsJson);
        Poco::JSON::Object::Ptr obj = var.extract<Poco::JSON::Object::Ptr>();
        if (!obj || !obj->has("timeout_seconds")) return true;

        Poco::Int64 seconds = 0;
        try {
            seconds = obj->getValue<Poco::Int64>("timeout_seconds");
        } catch (...) {
            errorOut = "PowerShell timeout_seconds must be an integer from " +
                       AgentPowerShellTimeoutRangeText() + ".";
            return false;
        }

        if (seconds < static_cast<Poco::Int64>(kMinPowerShellTimeoutSeconds) ||
            seconds > static_cast<Poco::Int64>(kMaxPowerShellTimeoutSeconds)) {
            errorOut = "PowerShell timeout_seconds must be an integer from " +
                       AgentPowerShellTimeoutRangeText() + ".";
            return false;
        }
        timeoutMsOut = static_cast<unsigned long>(seconds) * 1000UL;
        return true;
    } catch (...) {
        errorOut = "PowerShell timeout_seconds could not be parsed.";
        return false;
    }
}

// grep matches one line at a time, so a native pattern that carries a line
// break can never match as written.  Worse, the legacy projection is
// line-delimited ("@context=N\n<pattern>\n<path>"), so an embedded newline
// would silently split one pattern into pattern + path and search for the
// wrong thing.  Reject it before projection with a reason the model can act
// on.  The arguments are valid JSON, so the native sidecar stays safe to
// persist, exactly like the PowerShell timeout rejection above.
bool AgentNativeGrepHasLineBreak(const std::string& argsJson,
                                 std::string&       errorOut)
{
    errorOut.clear();
    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(argsJson.empty() ? std::string("{}") : argsJson);
        Poco::JSON::Object::Ptr obj = var.extract<Poco::JSON::Object::Ptr>();
        if (!obj) return false;
        for (const char* key : { "pattern", "path" }) {
            if (!obj->has(key)) continue;
            std::string value;
            try { value = obj->getValue<std::string>(key); }
            catch (...) { continue; }
            // Leading/trailing line breaks are harmless (the grep parser
            // trims them), so only an interior break is rejected.
            value = AgentTrimAsciiWhitespace(value);
            if (value.find_first_of("\r\n") == std::string::npos) continue;
            if (std::string(key) == "pattern") {
                errorOut = "grep pattern contains a line break; no tool was "
                           "executed. grep matches one line at a time, so a "
                           "multi-line pattern can never match. Search for one "
                           "distinctive line of the text, or run one grep per line.";
            } else {
                errorOut = "grep path contains a line break; no tool was "
                           "executed. Pass a single file or folder path.";
            }
            return true;
        }
    } catch (...) {
        // Unparseable JSON is already rejected earlier in the pipeline.
    }
    return false;
}

// XML/local models use a transport that has no named argument fields.  Allow
// an optional first-line directive while keeping the command itself unchanged:
//   @timeout=600
//   & .\Build.ps1
void AgentApplyXmlPowerShellTimeoutDirective(ToolInvocation& inv)
{
    if (inv.name != tool_names::kPowerShell || inv.args.empty()) return;

    const size_t newline = inv.args.find('\n');
    std::string firstLine = inv.args.substr(0, newline);
    if (!firstLine.empty() && firstLine.back() == '\r') firstLine.pop_back();
    firstLine = AgentTrimAsciiWhitespace(firstLine);

    const std::string shortPrefix = "@timeout=";
    const std::string longPrefix  = "@timeout_seconds=";
    size_t prefixSize = 0;
    if (firstLine.compare(0, shortPrefix.size(), shortPrefix) == 0) {
        prefixSize = shortPrefix.size();
    } else if (firstLine.compare(0, longPrefix.size(), longPrefix) == 0) {
        prefixSize = longPrefix.size();
    } else {
        return;
    }

    if (newline == std::string::npos ||
        !AgentParsePowerShellTimeoutSeconds(firstLine.substr(prefixSize),
                                            inv.timeoutMsOverride)) {
        inv.valid = false;
        inv.invalidReason =
            "PowerShell @timeout must be followed by a command and use an "
            "integer from " + AgentPowerShellTimeoutRangeText() + ".";
        return;
    }

    inv.args = AgentTrimAsciiWhitespace(inv.args.substr(newline + 1));
    if (inv.args.empty()) {
        inv.valid = false;
        inv.invalidReason =
            "PowerShell @timeout must be followed by a command.";
    }
}

bool AgentHasUnsafeNativeArgs(const ToolInvocation& inv)
{
    return !inv.valid &&
           inv.invalidReason.compare(
               0,
               std::char_traits<char>::length(kInvalidNativeArgsJsonPrefix),
               kInvalidNativeArgsJsonPrefix) == 0;
}

bool TryReadSmallTextFile(const std::string& path,
                          size_t             maxBytes,
                          std::string&       out,
                          size_t&            sizeOut)
{
    out.clear();
    sizeOut = 0;

#ifdef _WIN32
    std::ifstream file(std::filesystem::path(path_safety::Utf8ToWide(path)),
                       std::ios::binary | std::ios::ate);
#else
    std::ifstream file(path, std::ios::binary | std::ios::ate);
#endif
    if (!file) return false;

    std::streampos end = file.tellg();
    if (end == std::streampos(-1)) return false;

    sizeOut = static_cast<size_t>(end);
    if (sizeOut > maxBytes) return false;

    file.seekg(0, std::ios::beg);
    std::ostringstream buffer;
    buffer << file.rdbuf();
    out = buffer.str();
    return true;
}

void InlineSmallPdfExtractedMarkdown(ToolInvocationResult& r)
{
    if (r.toolTag != tool_names::kPdfExtractText &&
        r.toolTag != tool_names::kDocxExtractText) return;
    if (!r.errorBody.empty()) return;
    if (r.presentedFiles.empty()) return;

    constexpr size_t kMaxInlinePdfMarkdownBytes = 32 * 1024;

    const PresentedFile& f = r.presentedFiles.front();
    if (f.diskPath.empty()) return;

    std::string inlineMarkdown;
    size_t inlineBytes = 0;
    if (TryReadSmallTextFile(f.diskPath,
                             kMaxInlinePdfMarkdownBytes,
                             inlineMarkdown,
                             inlineBytes)) {
        r.body = inlineMarkdown;
        r.errorBody.clear();
        r.bodyLang = "markdown";
    }
}




std::string AgentJoinPath(const std::string& a, const std::string& b)
{
    if (a.empty()) return b;
    const char sep = static_cast<char>(wxFILE_SEP_PATH);
    if (a.back() == '/' || a.back() == '\\') return a + b;
    return a + std::string(1, sep) + b;
}

std::string AgentConversationScriptsDirForCwd(const std::string& cwd)
{
    // Shared lane resolver.  This guards the one-shot python_run_script
    // approval bypass against cross-lane shadowing, so it must resolve
    // through the same ServerManager helper python_runner uses; a
    // hand-mirrored copy could silently diverge and weaken exactly the
    // safety property it protects.
    return ServerManager::ConversationScriptsDirForCwd(cwd);
}

bool AgentRegularFileExists(const std::string& path)
{
#ifdef _WIN32
    std::wstring wide = path_safety::Utf8ToWide(path);
    if (wide.empty()) return false;

    DWORD attrs = ::GetFileAttributesW(wide.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    std::error_code ec;
    return !path.empty() && std::filesystem::is_regular_file(path, ec);
#endif
}

bool ProjectScriptRunBypassWouldBeShadowedByConversationScript(
    const ToolContext& ctx,
    const std::string& createdDisplayName)
{
    // Project-scoped python_create_script writes to the project's Workflows
    // folder, but python_run_script resolves bare filenames by checking the
    // conversation Scripts lane first.  If a stale same-named script already
    // exists there, a filename-only one-shot bypass would execute that older
    // higher-priority file instead of the just-reviewed project workflow file.
    if (ctx.activeProjectRoot.empty() || createdDisplayName.empty()) return false;

    std::string scriptsDir = AgentConversationScriptsDirForCwd(ctx.cwd);
    if (scriptsDir.empty()) return false;

    return AgentRegularFileExists(AgentJoinPath(scriptsDir, createdDisplayName));
}

std::string NormalizeScriptNameForOneShotApproval(const std::string& input)
{
    // python_run_script's preferred contract is multiline args:
    //   script.py
    //   arg1
    //   arg2
    // The one-shot bypass must compare only the script request line, not the
    // argv payload.  Otherwise a legitimate immediate run such as
    // "report.py\nC:\\input.csv" would miss the carry-forward approval.
    std::string name = input;
    size_t lineEnd = name.find_first_of("\r\n");
    if (lineEnd != std::string::npos)
        name = name.substr(0, lineEnd);

    size_t a = name.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::string();
    size_t b = name.find_last_not_of(" \t\r\n");
    name = name.substr(a, b - a + 1);

    // The carry-forward approval is intentionally narrow: it applies only to
    // the exact filename created by python_create_script.  python_run_script
    // also accepts path-shaped in-lane requests, but those may resolve to a
    // different older script with the same basename.  Do not collapse paths to
    // basenames here; path-shaped requests must show the normal approval card.
    if (name.find('/') != std::string::npos ||
        name.find('\\') != std::string::npos ||
        name.find(':') != std::string::npos) {
        return std::string();
    }

    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) name += ".py";

    std::string out;
    out.reserve(name.size());
    for (char ch : name) {
        unsigned char c = static_cast<unsigned char>(ch);
        out.push_back(static_cast<char>(lb_ascii::ToLower(c)));
    }
    return out;
}

// Signature of a tool call's arguments for the repeat/cycle guards.
// Signatures are only ever compared for equality.
//
// Normalization is deliberately minimal: only line endings (CRLF/CR ->
// LF) and outer whitespace, which transports change without the model
// meaning anything.  Collapsing interior whitespace would make a write
// that only fixed Python indentation sign identically to the call it
// corrected.
//
// Long arguments are hashed in full.  Hashing only a prefix plus the
// length would let two equal-length scripts that differ past the prefix
// collide; with identical "wrote N bytes" results the guard would then
// call a progressing edit loop "identical" and could stop the agent.
std::string NormalizeForToolSignature(const std::string& input)
{
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        char ch = input[i];
        if (ch == '\r') {
            if (i + 1 < input.size() && input[i + 1] == '\n') ++i;
            ch = '\n';
        }
        out.push_back(ch);
    }

    const size_t a = out.find_first_not_of(" \t\n");
    if (a == std::string::npos) return std::string();
    const size_t b = out.find_last_not_of(" \t\n");
    out = out.substr(a, b - a + 1);

    // Keep the ring buffer lightweight for long write/edit bodies: a
    // short readable prefix plus a 64-bit FNV-1a hash of the WHOLE
    // normalized text and its length.
    constexpr size_t kMaxSignatureArgChars = 4096;
    constexpr size_t kSignaturePrefixChars = 256;
    if (out.size() > kMaxSignatureArgChars) {
        unsigned long long h = 1469598103934665603ULL;   // FNV offset basis
        for (unsigned char c : out) {
            h ^= c;
            h *= 1099511628211ULL;                         // FNV prime
        }
        char hex[17];
        std::snprintf(hex, sizeof(hex), "%016llx", h);
        out = out.substr(0, kSignaturePrefixChars) +
              "\n...[signature: bytes=" + std::to_string(out.size()) +
              " fnv1a64=" + hex + "]";
    }
    return out;
}


AgentEventType ClassifyToolOutputEvent(const ToolInvocationResult& r)
{
    auto hasChip = [&](const std::string& needle) -> bool {
        return std::find(r.chips.begin(), r.chips.end(), needle) != r.chips.end();
    };

    if (r.toolTag == "agent_status")
        return AgentEventType::AgentStatus;

    if (r.toolTag == tool_names::kWrite && hasChip("created"))
        return AgentEventType::FileCreated;

    if (r.toolTag == tool_names::kEdit && hasChip("edited"))
        return AgentEventType::EditApplied;

    if (r.toolTag == tool_names::kMkdir && hasChip("created"))
        return AgentEventType::DirectoryCreated;

    if (r.toolTag == tool_names::kDelete && hasChip("deleted"))
        return AgentEventType::FileDeleted;

    if (!r.errorBody.empty() && r.body.empty())
        return AgentEventType::Error;

    return AgentEventType::ToolOutput;
}

bool HasChip(const ToolInvocationResult& r, const std::string& chip)
{
    return std::find(r.chips.begin(), r.chips.end(), chip) != r.chips.end();
}

bool IsAgentPythonAsyncToolName(const std::string& name)
{
    // py is async but completes on its own wxEVT_PY_SESSION_COMPLETE
    // event (PySessionResult), not wxEVT_PYTHON_COMPLETE — exclude it
    // here exactly like the other own-event async families, or the
    // cancel/error routing below would reach into the wrong executor.
    if (name == tool_names::kGrep ||
        name == tool_names::kPowerShell ||
        name == tool_names::kWebFetchUrl ||
        name == tool_names::kPy) {
        return false;
    }

    const ToolSpec* spec = GetGlobalRouter().Find(name);
    return spec && spec->safety.isAsync;
}

// Native batches are accepted only when every tool explicitly opted in and
// still satisfies the fail-closed read-only invariants.  ToolSpec::batchSafe
// expresses orchestration eligibility; the safety checks below prevent a
// future metadata edit from accidentally making a mutating/policy tool
// batchable without an intervening model turn.
bool IsNativeBatchSafeTool(const std::string& name)
{
    const ToolSpec* spec = GetGlobalRouter().Find(name);
    return spec &&
           spec->batchSafe &&
           spec->safety.readOnly &&
           !spec->safety.mutatesFiles &&
           !spec->safety.policyEnforced &&
           !spec->safety.requiresApproval();
}

// A native batch made ONLY of write/mkdir calls to distinct, relative
// (workspace-local) paths may run as a batch.  The calls still execute in
// the order listed, one result per call, so "mkdir x" then "write x/a.py"
// works; they cannot depend on each other's *results* (no call reads what
// another returns), and a relative path never needs a Folder Access card
// mid-batch.  Without this, a model writing code + tests in one reply had
// the second file dropped and had to regenerate it in full (3.1 KB and
// ~16 s for Qwen3.8 on the lbtodo spec).  Absolute paths, "..", repeated
// paths, overwrite_file and every other tool keep the one-at-a-time rule.
bool IsNativeBatchSafeWriteSet(const std::vector<ToolInvocation>& invocations)
{
    if (invocations.size() < 2) return false;
    std::vector<std::string> seen;
    for (const ToolInvocation& inv : invocations) {
        if (inv.name != tool_names::kWrite && inv.name != tool_names::kMkdir)
            return false;
        const size_t nl = inv.args.find('\n');
        std::string path = inv.args.substr(0, nl);
        const size_t a = path.find_first_not_of(" \t\r");
        const size_t b = path.find_last_not_of(" \t\r");
        if (a == std::string::npos) return false;
        path = path.substr(a, b - a + 1);
        for (char& c : path) {
            if (c == '/') c = '\\';
            c = static_cast<char>(lb_ascii::ToLower(static_cast<unsigned char>(c)));
        }
        if (path.size() >= 2 && path[1] == ':') return false;      // C:\...
        if (path[0] == '\\' || path[0] == '%' || path[0] == '~') return false;
        if (("\\" + path + "\\").find("\\..\\") != std::string::npos) return false;
        while (!path.empty() && path.back() == '\\') path.pop_back();
        if (std::find(seen.begin(), seen.end(), path) != seen.end()) return false;
        seen.push_back(path);
    }
    return true;
}

bool IsAgentPySessionToolName(const std::string& name)
{
    return name == tool_names::kPy;
}

bool IsAgentWebFetchAsyncToolName(const std::string& name)
{
    return name == tool_names::kWebFetchUrl;
}

ToolInvocationResult MakeWebFetchToolResult(const ToolInvocation& inv,
                                            const WebFetchResult& webResult)
{
    ToolInvocationResult r;
    r.toolTag       = tool_names::kWebFetchUrl;
    r.invocationRaw = inv.rawBlock;
    r.iconUtf8      = tool_approval::ToolIcon(tool_names::kWebFetchUrl);
    r.toolName      = tool_approval::ToolDisplayName(tool_names::kWebFetchUrl);
    r.commandEcho   = webResult.commandEcho.empty()
                        ? std::string("/web_fetch_url ") + inv.args
                        : webResult.commandEcho;
    r.chips         = webResult.chips;
    r.body          = webResult.body;
    r.errorBody     = webResult.errorBody;
    r.bodyLang      = webResult.bodyLang;

    if (!webResult.textPath.empty()) {
        PresentedFile textFile;
        textFile.displayName = webResult.textDisplayName.empty()
            ? std::string("webpage_text.md")
            : webResult.textDisplayName;
        textFile.language  = "markdown";
        textFile.diskPath  = webResult.textPath;
        textFile.sizeBytes = webResult.textBytes;
        textFile.lineCount = webResult.textLineCount;
        r.presentedFiles.push_back(std::move(textFile));
    }

    if (!webResult.rawHtmlPath.empty()) {
        PresentedFile htmlFile;
        htmlFile.displayName = webResult.rawHtmlDisplayName.empty()
            ? std::string("webpage_raw.html")
            : webResult.rawHtmlDisplayName;
        htmlFile.language  = "html";
        htmlFile.diskPath  = webResult.rawHtmlPath;
        htmlFile.sizeBytes = webResult.htmlBytes;
        htmlFile.lineCount = 0;
        r.presentedFiles.push_back(std::move(htmlFile));
    }

    return r;
}

ToolInvocationResult MakeAsyncLaunchErrorResult(const ToolInvocation& inv,
                                                const std::string&    errorText)
{
    ToolInvocationResult r;
    r.toolTag       = inv.name.empty() ? std::string("tool") : inv.name;
    r.invocationRaw = inv.rawBlock;
    r.iconUtf8      = tool_approval::ToolIcon(inv.name);
    r.toolName      = tool_approval::ToolDisplayName(inv.name);
    r.commandEcho   = tool_approval::CommandEcho(inv);
    r.chips         = { "error", "launch failed" };
    r.errorBody     = errorText.empty()
        ? std::string("Tool failed to start before producing a result.")
        : errorText;
    return r;
}

// Standalone file/artifact requests usually end immediately after write or
// overwrite_file succeeds. Without this deterministic stop, small local models
// often ask for the same write again; write then reports "exists", the model
// switches to overwrite_file, and the loop keeps replacing the same artifact.
//
// Keep this scoped to conversations with no active project attached so project
// workflows can still do multi-step flows such as overwriting Inputs\*.txt and
// then running a workflow script. Project chats can still terminate normally
// when the model emits final prose after the write result.
//
// Stop only on the SECOND successful write of the same artifact WITH THE SAME
// CONTENT in one turn.  Stopping after the first write would cut capable
// models' multi-step plans short (a solo overwrite followed by a planned ZIP
// step).  The loop this guards against re-writes identical bytes, so that
// repeat is the signal.  A second write with DIFFERENT content is a
// correction and must not end the turn: GPT-6 Luna overwrote a staging
// version.json with the wrong copy, immediately corrected it, and this stop
// fired on the correction -- replacing the rest of a two-step request with a
// synthetic "I have updated version.json."  `writtenThisTurn` records
// "<lowercased path>|<content sha256>" for each successful write (Windows
// paths are case-insensitive).
bool IsSuccessfulStandaloneWrite(const ToolInvocation& inv,
                                 const ToolInvocationResult& r,
                                 const ToolContext& ctx)
{
    if (inv.name != tool_names::kWrite &&
        inv.name != tool_names::kOverwriteFile) {
        return false;
    }

    if (!ctx.activeProjectRoot.empty()) return false;
    if (!r.errorBody.empty()) return false;
    if (r.presentedFiles.empty()) return false;

    return HasChip(r, "created") || HasChip(r, "overwritten");
}

bool ShouldStopAfterStandaloneWriteArtifact(const ToolInvocation& inv,
                                            const ToolInvocationResult& r,
                                            const ToolContext& ctx,
                                            std::vector<std::string>& writtenThisTurn)
{
    if (!IsSuccessfulStandaloneWrite(inv, r, ctx)) return false;

    const PresentedFile& f = r.presentedFiles.front();
    std::string key = f.diskPath.empty() ? f.displayName : f.diskPath;
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char ch) { return static_cast<char>(lb_ascii::ToLower(ch)); });
    {
        // write/overwrite_file args: path on line 1, content after it.
        const size_t nl = inv.args.find('\n');
        const std::string content = nl == std::string::npos ? std::string()
                                                            : inv.args.substr(nl + 1);
        key += "|" + lb_sha256::HexOf(content);
    }

    if (std::find(writtenThisTurn.begin(), writtenThisTurn.end(), key) !=
        writtenThisTurn.end()) {
        // The loop re-writes a file that still EXISTS (write reports
        // "exists", the model switches to overwrite_file -> "overwritten").
        // A repeat that reports "created" means the file was gone -- the
        // model deleted it and is recreating it, a deliberate step.  Qwen3.8
        // did exactly that (write n1.txt, delete it, write it again) and
        // this stop ended a 14-step task at step 2 with a synthetic
        // "I have created n1.txt."
        if (HasChip(r, "created")) return false;
        return true;   // same artifact written again this turn: the loop
    }
    writtenThisTurn.push_back(std::move(key));
    return false;
}

std::string StandaloneWriteCompletionMessage(const ToolInvocation& inv,
                                             const ToolInvocationResult& r)
{
    std::string name = r.presentedFiles.empty()
        ? std::string("the file")
        : r.presentedFiles.front().displayName;

    if (name.empty()) name = "the file";

    if (inv.name == tool_names::kOverwriteFile)
        return "I have updated " + name + ".";

    return "I have created " + name + ".";
}

// Convert the result's structural history policy into the existing var-store
// configuration.  A zero budget leaves every non-ranged tool on the global
// 12 KiB threshold; read_range supplies a context-aware value capped at
// 48 KiB.  No command echo, chip, or rendered body text is inspected.
varstore::DemotionConfig DemotionConfigForResult(
    const ToolInvocationResult& r)
{
    varstore::DemotionConfig cfg;
    if (r.historyInlineBudgetBytes > 0)
        cfg.thresholdBytes = r.historyInlineBudgetBytes;
    return cfg;
}

} // namespace

// ═══════════════════════════════════════════════════════════════════
//  Construction
// ═══════════════════════════════════════════════════════════════════

AgentController::AgentController(std::unique_ptr<ChatHistory>& history,
                                 AgentEventSink* sink,
                                 AppState*       appState,
                                 GrepExecutor*   grepExec,
                                 CmdExecutor*    cmdExec,
                                 PythonRunner*   pythonRunner,
                                 PythonSessionManager* pySession,
                                 WebFetchExecutor* webFetchExec,
                                 ToolWorkerExecutor* toolWorker,
                                 WaitExecutor*   waitExec)
    : m_history(history)
    , m_sink(sink)
    , m_appState(appState)
    , m_grepExec(grepExec)
    , m_cmdExec(cmdExec)
    , m_pythonRunner(pythonRunner)
    , m_pySession(pySession)
    , m_webFetchExec(webFetchExec)
    , m_toolWorker(toolWorker)
    , m_waitExec(waitExec)
{}

// ═══════════════════════════════════════════════════════════════════
//  Lifecycle
// ═══════════════════════════════════════════════════════════════════

void AgentController::Begin()
{
    m_active               = true;
    m_cancelled            = false;
    m_iterationsUsed       = 0;   // incremented when a counted tool result is fed back
    m_waitSecondsUsed      = 0;   // wait tool's per-turn budget consumption
    m_consecutiveMalformed = 0;
    m_consecutiveEmptyAssistant = 0;
    m_transientRetries = 0;
    m_awaitingTransientRetry = false;
    ++m_transientRetryToken;
    m_nextRequestSystemNudge.clear();
    m_announcedStepRecoveries = 0;
    m_toolAttemptsThisTurn = 0;
    m_lastRequestWasAnnouncedRecovery = false;
    m_nextRequestTrailingNote.clear();
    m_awaitingAsyncResult    = false;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext    = ToolContext{};
    m_awaitingApproval       = false;
    m_pendingApprovalInvocation = ToolInvocation{};
    m_pendingApprovalContext    = ToolContext{};
    m_pendingWriteRootGrant.clear();
    m_currentToolCallId.clear();
    m_recentToolSignatures.clear();
    m_standaloneWritePathsThisTurn.clear();
    m_pendingSoftHint.clear();
    m_challengedLoopGuardSignature.clear();   // loop-guard checkpoint state
    m_cycleGuardChallenged = false;
    m_queuedInvocations.clear();
    // The one-shot python_create_script -> python_run_script bypass may
    // survive one follow-up user turn so a natural "yes, run it" can work.
    // If it was not consumed in that next turn, clear it on the following
    // Begin() so an old approval cannot surprise-run an unrelated script.
    if (!m_oneShotApprovedScriptRun.empty()) {
        if (m_oneShotApprovedScriptRunBeginCredits <= 0) {
            m_oneShotApprovedScriptRun.clear();
        } else {
            --m_oneShotApprovedScriptRunBeginCredits;
        }
    }

    // Signal loop start so the frame can install loop-scoped UI state.
    // MyFrame's implementation is currently a no-op (the user message
    // and first request are already on screen by the time Begin()
    // runs); the seam exists for future hooks.
    if (m_sink) m_sink->OnAgentEvent(AgentEvent::LoopBegin());
}

void AgentController::Cancel()
{
    if (!m_active) return;
    m_cancelled = true;

    // Agent-owned async tools run while MyFrame's coarse state may still
    // look like Streaming.  Cancel them here so the Stop button reaches
    // the actual worker instead of only stopping a chat stream.
    if (m_awaitingAsyncResult) {
        if (m_pendingAsyncInvocation.name == tool_names::kGrep && m_grepExec) {
            m_grepExec->Cancel();
        }
        else if (m_pendingAsyncInvocation.name == tool_names::kPowerShell && m_cmdExec) {
            m_cmdExec->Cancel();
        }
        else if (IsAgentPythonAsyncToolName(m_pendingAsyncInvocation.name) &&
                 m_pythonRunner) {
            m_pythonRunner->Cancel();
        }
        else if (IsAgentPySessionToolName(m_pendingAsyncInvocation.name) &&
                 m_pySession) {
            m_pySession->Cancel();
        }
        else if (IsAgentWebFetchAsyncToolName(m_pendingAsyncInvocation.name) &&
                 m_webFetchExec) {
            m_webFetchExec->Cancel();
        }
        else if (m_pendingAsyncInvocation.name == tool_names::kWait &&
                 m_waitExec) {
            m_waitExec->Cancel();
        }
        else if (ShouldDispatchToolOnWorker(m_pendingAsyncInvocation.name) &&
                 m_toolWorker) {
            m_toolWorker->Cancel();
        }
    }
}

bool AgentController::FinishCancelledStream()
{
    // Approval and async-worker cancellation each have their own terminal
    // path. This method is only for the model-stream case, where ChatClient
    // deliberately suppresses COMPLETE/ERROR after StopGeneration().
    if (!m_active || m_awaitingAsyncResult || m_awaitingApproval)
        return false;

    m_cancelled = true;
    DrainQueuedInvocationsWithSkippedResults(
        "the agent loop was stopped by the user.");

    // The Stop handler has already rendered its standard user-facing line.
    // EndLoop still emits the structured Cancelled reason so loop-scoped
    // owners unwind through the normal sink callback.
    EndLoop(AgentEndReason::Cancelled, "");
    return true;
}

void AgentController::EndLoop(AgentEndReason     reason,
                              const std::string& userFacingMessage)
{
    m_active                 = false;
    m_awaitingAsyncResult    = false;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext    = ToolContext{};
    m_awaitingApproval       = false;
    m_pendingApprovalInvocation = ToolInvocation{};
    m_pendingApprovalContext    = ToolContext{};
    m_pendingWriteRootGrant.clear();
    m_currentToolCallId.clear();
    m_recentToolSignatures.clear();
    m_standaloneWritePathsThisTurn.clear();
    m_pendingSoftHint.clear();
    m_consecutiveEmptyAssistant = 0;
    m_transientRetries = 0;
    m_awaitingTransientRetry = false;
    ++m_transientRetryToken;   // invalidates any pending retry timer
    m_nextRequestSystemNudge.clear();
    m_announcedStepRecoveries = 0;
    m_toolAttemptsThisTurn = 0;
    m_lastRequestWasAnnouncedRecovery = false;
    m_nextRequestTrailingNote.clear();
    m_challengedLoopGuardSignature.clear();   // loop-guard checkpoint state
    m_cycleGuardChallenged = false;
    // Safety net: call sites that abandon a partially-executed batch
    // must drain it (with skipped results) BEFORE calling EndLoop so
    // native transcript pairing survives.  Clearing here guards any
    // future path that forgets, at the cost of the sanitizer stripping
    // the orphaned sidecar on the next request.
    m_queuedInvocations.clear();
    // Bundled-approval bypass survives a Normal exit (model paused with
    // "Want me to run it?" prose).  Abnormal exits — user cancelled,
    // loop guard tripped, malformed cap, iteration cap, send/stream
    // errors — wipe it because the user's intent context is gone.
    if (reason != AgentEndReason::Normal) {
        m_oneShotApprovedScriptRun.clear();
        m_oneShotApprovedScriptRunBeginCredits = 0;
    }

    // The frame's implementation surfaces the message via
    // DisplaySystemMessage when non-empty and runs its standard
    // finalization sequence.
    if (m_sink) m_sink->OnAgentEvent(AgentEvent::LoopEnd(reason, userFacingMessage));
}

void AgentController::SetMaxToolSteps(int steps)
{
    if (steps < kMinConfigurableToolSteps) steps = kMinConfigurableToolSteps;
    if (steps > kMaxConfigurableToolSteps) steps = kMaxConfigurableToolSteps;
    m_maxToolSteps = steps;
}

// ═══════════════════════════════════════════════════════════════════
//  Native multi-call batch queue
// ═══════════════════════════════════════════════════════════════════

bool AgentController::DispatchNextQueuedInvocation()
{
    if (m_queuedInvocations.empty()) return false;

    ToolInvocation next = m_queuedInvocations.front();
    m_queuedInvocations.erase(m_queuedInvocations.begin());
    return DispatchAndContinue(next);
}

void AgentController::DrainQueuedInvocationsWithSkippedResults(
    const std::string& reason)
{
    if (m_queuedInvocations.empty()) return;

    std::vector<ToolInvocation> drained;
    drained.swap(m_queuedInvocations);

    for (const ToolInvocation& inv : drained) {
        ToolInvocationResult r;
        r.toolTag       = inv.name.empty() ? std::string("tool") : inv.name;
        r.invocationRaw = inv.rawBlock;
        r.iconUtf8      = tool_approval::ToolIcon(inv.name);
        r.toolName      = tool_approval::ToolDisplayName(inv.name);
        r.commandEcho   = tool_approval::CommandEcho(inv);
        r.chips         = { "skipped" };
        r.errorBody     = "Not executed: " + reason +
                          " Re-issue this tool call in your next turn if it "
                          "is still needed.";

        // Thread each skipped result with its own call id so the
        // assistant.tool_calls sidecar persisted for this batch keeps a
        // complete, consecutive set of role:"tool" replies.
        m_currentToolCallId = inv.toolCallId;
        EmitAndStoreTerminalToolResult(r, /*startExpanded=*/false);
    }
}

// Pack a ToolInvocationResult into a ToolBlock and send it to the sink.
// Shared by sync dispatch (FeedResultAndIterate), grep/cmd cancel
// rendering, and malformed-cap error rendering.
void AgentController::EmitToolBlock(const ToolInvocationResult& r,
                                    bool startExpanded)
{
    if (!m_sink) return;
    ToolBlock tb;
    tb.iconUtf8    = r.iconUtf8;
    tb.toolName    = r.toolName;
    tb.statusChips = r.chips;
    tb.commandEcho = r.commandEcho;
    tb.body        = r.body;
    tb.errorBody   = r.errorBody;
    tb.bodyLang    = r.bodyLang;
    tb.presentedFiles = r.presentedFiles;
    m_sink->OnAgentEvent(AgentEvent::ToolOutput(tb, startExpanded, ClassifyToolOutputEvent(r)));
}


void AgentController::EmitAndStoreTerminalToolResult(const ToolInvocationResult& r,
                                                     bool startExpanded)
{
    EmitToolBlock(r, startExpanded);

    // RLM Phase A: history copy may be demoted to a Vars\ handle card.
    std::string historyBody = r.body;
    {
        const std::string cwd =
            m_cb.buildToolContext ? m_cb.buildToolContext().cwd : std::string();
        varstore::DemoteOutcome d = varstore::MaybeDemoteToolBody(
            r.toolTag, r.commandEcho, r.body, cwd,
            DemotionConfigForResult(r));
        if (d.demoted) historyBody = d.cardBody;
    }

    std::string formatted = ChatHistory::FormatToolBlockAsUserMessage(
        r.toolTag, r.commandEcho, historyBody, r.errorBody, r.chips, r.bodyLang, r.presentedFiles);
    m_history->AddToolResultMessage(m_currentToolCallId, formatted, r.viewImages);
    m_currentToolCallId.clear();
}

void AgentController::EmitPendingToolBlock(const ToolInvocation& inv,
                                           const ToolContext&    ctx)
{
    if (!m_sink) return;

    ToolBlock tb;
    tb.iconUtf8    = tool_approval::ToolIcon(inv.name);
    tb.toolName    = tool_approval::ToolDisplayName(inv.name);
    tb.statusChips = { "running" };
    tb.commandEcho.clear();
    tb.isPending = true;

    if (inv.name == tool_names::kPowerShell && ctx.timeoutMs > 0) {
        tb.pendingTimeoutSec = static_cast<int>(
            (ctx.timeoutMs + 999UL) / 1000UL);
    } else if (inv.name == tool_names::kWait) {
        int seconds = 0;
        std::string reason;
        if (ParseWaitArgs(inv.args, seconds, reason)) {
            tb.pendingWaitTotalSec = seconds;
            tb.pendingWaitReason   = reason;
        }
    }

    // Keep this intentionally body-less and echo-less. The completed ToolBlock
    // carries the command, stdout/stderr, and artifacts. Repeating a long
    // PowerShell command here made the pending + terminal pair consume most of
    // the viewport even though this card is only a lightweight acknowledgement
    // that the approved async tool has started. It is UI-only and is not added
    // to chat history.
    m_sink->OnAgentEvent(AgentEvent::ToolOutput(
        tb, /*expanded=*/false, AgentEventType::AgentStatus));
}

void AgentController::EmitAndStoreAgentStatusCard(
    const std::string& title,
    const std::vector<std::string>& chips,
    const std::string& message,
    bool startExpanded)
{
    ToolInvocationResult r;
    r.toolTag     = "agent_status";
    r.iconUtf8    = "\xE2\x9A\xA0";  // ⚠
    r.toolName    = title.empty() ? "Agent Status" : title;
    r.commandEcho = "agent loop";
    r.chips       = chips;
    r.errorBody   = message;

    EmitAndStoreTerminalToolResult(r, startExpanded);
}

std::string AgentController::BuildToolSignature(const ToolInvocation& inv) const
{
    std::string name = inv.name;
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(lb_ascii::ToLower(c));
                   });

    std::string signature = name + "|" + NormalizeForToolSignature(inv.args);
    if (inv.timeoutMsOverride > 0) {
        signature += "|timeout_ms=" + std::to_string(inv.timeoutMsOverride);
    }
    return signature;
}

bool AgentController::WouldTripLoopGuard(const ToolInvocation& inv,
                                         std::string&          signatureOut,
                                         int&                  repeatCountOut) const
{
    signatureOut = BuildToolSignature(inv);
    repeatCountOut = 1;  // include the candidate invocation

    if (signatureOut.empty()) return false;

    const size_t keepBeforeCandidate =
        (kLoopGuardWindow > 0) ? static_cast<size_t>(kLoopGuardWindow - 1) : 0;
    const size_t n = m_recentToolSignatures.size();
    const size_t start = (n > keepBeforeCandidate) ? (n - keepBeforeCandidate) : 0;

    for (size_t i = start; i < n; ++i) {
        if (m_recentToolSignatures[i].signature == signatureOut)
            ++repeatCountOut;
    }

    return repeatCountOut >= kLoopGuardRepeatThreshold;
}

bool AgentController::WouldTripCycleGuard(const ToolInvocation& inv,
                                          std::string&          signatureOut,
                                          int&                  distinctCountOut) const
{
    signatureOut = BuildToolSignature(inv);
    distinctCountOut = 0;
    if (signatureOut.empty()) return false;

    std::vector<std::string> window;
    window.reserve(static_cast<size_t>(kCycleGuardWindow));

    const size_t keepBeforeCandidate =
        (kCycleGuardWindow > 0) ? static_cast<size_t>(kCycleGuardWindow - 1) : 0;
    const size_t n = m_recentToolSignatures.size();
    const size_t start = (n > keepBeforeCandidate) ? (n - keepBeforeCandidate) : 0;

    for (size_t i = start; i < n; ++i) {
        if (!m_recentToolSignatures[i].signature.empty())
            window.push_back(m_recentToolSignatures[i].signature);
    }
    window.push_back(signatureOut);

    if (window.size() < static_cast<size_t>(kCycleGuardWindow))
        return false;

    std::map<std::string, int> counts;
    for (const auto& sig : window)
        ++counts[sig];

    distinctCountOut = static_cast<int>(counts.size());
    if (distinctCountOut > kCycleGuardMaxDistinct)
        return false;

    for (const auto& kv : counts) {
        if (kv.second < kCycleGuardMinRepeats)
            return false;
    }

    return true;
}

void AgentController::RecordToolSignature(const std::string& signature)
{
    if (signature.empty()) return;

    m_recentToolSignatures.push_back(ToolSignatureRecord{signature, false});
    const size_t maxKeep = static_cast<size_t>(
        std::max(kLoopGuardWindow,
                 std::max(kLoopGuardRepeatThreshold,
                          kCycleGuardWindow - 1)));
    while (m_recentToolSignatures.size() > maxKeep)
        m_recentToolSignatures.erase(m_recentToolSignatures.begin());
}

uint64_t AgentController::HashToolOutputForLoopGuard(const std::string& text)
{
    // FNV-1a 64-bit over the output with whitespace runs collapsed to
    // a single space.  Collapsing keeps trivial reflow/indent jitter
    // from defeating the identical-output test, while leaving every
    // number and word intact -- scroll positions, byte counts, and
    // listing contents ARE the progress signal and must stay hashed.
    //
    // Deliberately NOT stripped: timestamps/durations.  If a tool
    // stamps a volatile field into every success body, its successful
    // repeats simply never match and the repeat guard stays lenient
    // for that tool -- a safe failure direction (the failure-loop
    // guard, the cycle guard, and the iteration cap still apply).
    // Per-tool normalization can be added here later if one tool
    // proves to need it.
    uint64_t h = 1469598103934665603ULL;              // FNV offset basis
    bool pendingSpace = false;
    bool emitted      = false;
    for (unsigned char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            pendingSpace = emitted;                   // no leading space
            continue;
        }
        if (pendingSpace) {
            h ^= static_cast<uint64_t>(' ');
            h *= 1099511628211ULL;                    // FNV prime
            pendingSpace = false;
        }
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
        emitted = true;
    }
    return h;
}

void AgentController::ResolveToolSignatureOutcome(const ToolInvocation& inv,
                                                  bool                  failed,
                                                  const std::string&    outputText)
{
    const std::string sig = BuildToolSignature(inv);
    if (sig.empty() || m_recentToolSignatures.empty()) return;

    const uint64_t outHash = HashToolOutputForLoopGuard(outputText);

    // The matching record is normally the newest one (recorded at this
    // call's dispatch).  An async completion can only resolve after its
    // own dispatch, and the batch queue is sequential, so back() is the
    // right slot whenever the signatures agree.
    if (m_recentToolSignatures.back().signature == sig) {
        ToolSignatureRecord& rec = m_recentToolSignatures.back();
        rec.failed        = failed;
        rec.resolved      = true;
        rec.hasOutputHash = !failed;   // output hash only meaningful on success
        rec.outputHash    = outHash;
    }

    if (!failed) {
        // A success after earlier failures of the SAME call proves the
        // blocking state changed (run(missing) -> python_create_script
        // -> run(ok) is the canonical transcript).  Purge those failed
        // records so a later legitimate identical call is not
        // hard-blocked or soft-hinted as a "stuck loop".
        //
        // Progress detection: a success whose OUTPUT differs from an
        // earlier success of the same call proves the call is doing
        // real work -- same question, different answer means the world
        // is moving (scroll -> snapshot paging through a long page is
        // the canonical transcript).  Purge those stale successful
        // records too.  Successful records whose output MATCHES the new
        // one stay, so identical-successful-call doom loops (same
        // question, same answer, repeated) still accumulate and trip the
        // guard at the usual threshold.  Records never resolved (loop
        // ended mid-flight) are conservative: they stay.
        for (size_t i = 0; i + 1 < m_recentToolSignatures.size(); ) {
            const ToolSignatureRecord& rec = m_recentToolSignatures[i];
            const bool sameSig = (rec.signature == sig);

            const bool purgeFailed = sameSig && rec.failed;
            const bool purgeProgressed =
                sameSig && rec.resolved && !rec.failed &&
                rec.hasOutputHash && rec.outputHash != outHash;

            if (purgeFailed || purgeProgressed) {
                m_recentToolSignatures.erase(
                    m_recentToolSignatures.begin() +
                    static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
}

void AgentController::EmitToolCallEvent(const ToolInvocation& inv,
                                        const std::string&   signature)
{
    if (!m_sink) return;

    m_sink->OnAgentEvent(AgentEvent::ToolCall(
        inv.name,
        tool_approval::CommandEcho(inv),
        inv.toolCallId,
        signature));
}


// ═══════════════════════════════════════════════════════════════════
//  Request building
// ═══════════════════════════════════════════════════════════════════

// See Callbacks::resolveWireModel in the header for why this must not
// read AppState::GetModel() directly.  The fallback preserves the old
// behaviour when no callback was installed.
std::string AgentController::ResolveWireModel() const
{
    if (m_cb.resolveWireModel) {
        std::string pinned = m_cb.resolveWireModel();
        if (!pinned.empty()) return pinned;
    }
    return m_appState ? m_appState->GetModel() : std::string();
}

std::string AgentController::BuildRequestBody()
{
    // ChatHistory::BuildChatRequestJson accepts an optional system
    // prompt as its third arg.  Poco handles proper JSON escaping
    // (including UTF-8 multi-byte sequences) — don't reinvent it.
    //
    // Fourth arg is the context-size hint in tokens; when provided,
    // the builder elides old tool-result bodies if the request would
    // exceed ~70% of the budget.  We grab the live ctx size from
    // AppState so Settings changes mid-loop take effect on the next
    // iteration without needing to restart anything.
    //
    // Fifth arg is an optional tools-array JSON string, attached only
    // when protocol detection confirmed the active model supports
    // native function calling.  On Xml/Unknown protocol the field is
    // empty and the builder produces the XML-only request shape.
    std::string model     = ResolveWireModel();

    // Snapshot the protocol ONCE for this request.  The system prompt,
    // the tools array, and HandleAssistantComplete's parse path must all
    // agree; reading the live value separately let detection flip it
    // between build and parse.
    const ToolProtocol requestProto = m_cb.getActiveProtocol
                                        ? m_cb.getActiveProtocol()
                                        : ToolProtocol::Unknown;
    // A protocol flip inside one agent loop changes the system prompt and
    // drops/adds the whole tool catalog (full cache miss, and a native
    // model left without tools writes calls as text).  It should never
    // happen now that remote lanes resolve their own protocol; log it so
    // a recurrence is visible in the log rather than only in the export.
    if (m_requestProtocol != ToolProtocol::Unknown &&
        requestProto != m_requestProtocol) {
        if (auto* logger = m_appState->GetLogger())
            logger->warning(std::string("Agent request protocol changed mid-loop: ") +
                            ToolProtocolName(m_requestProtocol) + " -> " +
                            ToolProtocolName(requestProto));
    }
    m_requestProtocol = requestProto;

    std::string sysPrompt = m_cb.buildSystemPrompt
                              ? m_cb.buildSystemPrompt()
                              : std::string();

    // Empty-completion recovery is deliberately ephemeral. The nudge belongs
    // only to this retry request; storing it as a user/system history message
    // would make an internal transport recovery line appear when the
    // conversation is reloaded and would keep biasing later turns.
    if (!m_nextRequestSystemNudge.empty()) {
        if (!sysPrompt.empty() && sysPrompt.back() != '\n')
            sysPrompt.push_back('\n');
        sysPrompt += m_nextRequestSystemNudge;
        m_nextRequestSystemNudge.clear();
    }
    int ctxTokens = m_conversationContextTokens > 0
        ? m_conversationContextTokens
        : m_appState->GetCtxSize();
    if (ctxTokens <= 0) ctxTokens = 8192;  // defensive fallback

    std::string tools;
    const bool native = (requestProto == ToolProtocol::Native);
    if (native) {
        tools = GetCachedToolsArrayJson();
    }

    // Elided tool results spool into the same Vars\ lane that append-time
    // demotion uses (ToolContext::cwd), so the marker can name a file.
    if (m_cb.buildToolContext)
        m_history->SetElisionSpoolWorkspace(m_cb.buildToolContext().cwd);

    // One-request loop note (announced-step recovery) rides at the END of
    // the wire, never in the system prompt; cleared right after the build
    // so no other request (estimates, prewarm, the next step) can see it.
    if (!m_nextRequestTrailingNote.empty()) {
        m_history->SetOneShotTrailingNote(m_nextRequestTrailingNote);
        m_nextRequestTrailingNote.clear();
    }
    std::string body = m_history->BuildChatRequestJson(model, /*stream*/ true,
                                                       sysPrompt, ctxTokens,
                                                       tools, native,
                                                       true);
    m_history->SetOneShotTrailingNote(std::string());
    return body;
}

// ═══════════════════════════════════════════════════════════════════
//  Dispatch + iteration
// ═══════════════════════════════════════════════════════════════════

bool AgentController::ApprovePendingTool(bool rememberForChat)
{
    if (!m_active || !m_awaitingApproval) return false;

    ToolInvocation inv = m_pendingApprovalInvocation;
    ToolContext    ctx = m_pendingApprovalContext;
    std::string    writeRootGrant = m_pendingWriteRootGrant;

    m_awaitingApproval = false;
    m_pendingApprovalInvocation = ToolInvocation{};
    m_pendingApprovalContext    = ToolContext{};
    m_pendingWriteRootGrant.clear();

    // A folder grant authorizes the location only.  Re-enter the normal
    // dispatch gate with a freshly-built context so Dangerous-tier actions
    // (delete, script creation, etc.) still receive their own review card.
    if (!writeRootGrant.empty()) {
        if (!m_history ||
            !m_history->GrantWriteRootForChat(writeRootGrant)) {
            ToolInvocationResult r = tool_approval::DeniedResult(
                inv, "Folder access could not be granted. Tool was not executed.");
            FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
            return true;
        }
        return DispatchAndContinue(inv);
    }

    // Mark approval memory BEFORE dispatch so an immediate follow-up
    // tool call in the same loop can skip another card.  "Approve
    // always" now means one-approval mode for this conversation, not
    // only this individual tool name.
    if (rememberForChat && m_history) {
        m_history->RememberAllToolApprovalsForChat();
    }

    return DispatchApprovedAndContinue(inv, ctx);
}

bool AgentController::DenyPendingTool()
{
    if (!m_active || !m_awaitingApproval) return false;

    ToolInvocation inv = m_pendingApprovalInvocation;
    m_awaitingApproval = false;
    m_pendingApprovalInvocation = ToolInvocation{};
    m_pendingApprovalContext    = ToolContext{};
    m_pendingWriteRootGrant.clear();
    m_pendingSoftHint.clear();

    ToolInvocationResult r = tool_approval::DeniedResult(
        inv, "Denied by user. Tool was not executed.");

    // A deny aborts the rest of the current batch.  Later calls in the
    // same assistant turn may depend on the denied one (e.g. write file
    // -> run script), and executing them would do work the user just
    // declined.  Feed the denial, emit skipped results for the
    // remainder (keeping native transcript pairing), then continue to
    // the next model request so the model can re-plan with the full
    // picture.
    FeedResultOnly(r, /*countTowardIterationCap=*/false);
    DrainQueuedInvocationsWithSkippedResults(
        "an earlier tool call in this batch was denied by the user.");
    ContinueLoop();
    return true;
}

bool AgentController::CancelPendingApproval()
{
    if (!m_active || !m_awaitingApproval) return false;

    ToolInvocation inv = m_pendingApprovalInvocation;
    m_awaitingApproval = false;
    m_pendingApprovalInvocation = ToolInvocation{};
    m_pendingApprovalContext    = ToolContext{};
    m_pendingWriteRootGrant.clear();
    m_pendingSoftHint.clear();

    ToolInvocationResult r = tool_approval::DeniedResult(
        inv, "Cancelled by user before approval. Tool was not executed.");
    EmitAndStoreTerminalToolResult(r, true);

    DrainQueuedInvocationsWithSkippedResults(
        "the agent loop was stopped by the user before this call ran.");

    EndLoop(AgentEndReason::Cancelled, "Agent stopped by user.");
    return true;
}

bool AgentController::DispatchAndContinue(const ToolInvocation& inv)
{
    // Thread the call id through to FeedResultAndIterate so the
    // eventual tool-result message can carry the right tool_call_id.
    // Empty for XML-protocol invocations and for malformed/missing
    // invocations — both are stored as plain user messages.
    m_currentToolCallId = inv.toolCallId;
    ++m_toolAttemptsThisTurn;   // valid or not: the turn is mid-task

    if (!inv.valid) {
        // Malformed / unknown tool.  Feed the reason back to the
        // model as an error result — it may self-correct.  Counter
        // ticks up; if we exceed the cap, EndLoop.
        //
        // An argument-VALUE error (inv.argumentError) is an ordinary tool
        // error: it neither ticks the malformed counter nor gets the
        // "Reply with ONLY one corrected tool call" escalation, and it
        // counts toward the normal tool-step cap so it stays bounded.
        const bool argumentError = inv.argumentError;
        if (!argumentError) ++m_consecutiveMalformed;

        // Echo a head+tail PREVIEW of the broken block, never the full
        // block. The batch parser already previews its malformed
        // rawText, but invocations that arrive here via the recovery
        // shims (parsed-but-invalid: unknown tool, bad args) carry the
        // full rawBlock. Echoing a multi-KB copy of the model's own
        // mistake back into context makes the broken pattern the
        // strongest signal the model sees, and small models then repeat
        // it verbatim until the cap trips.
        const std::string rawPreview =
            MakeToolCallDiagnosticPreview(inv.rawBlock);

        ToolInvocationResult r;
        r.toolTag       = inv.name.empty() ? "tool" : inv.name;
        r.invocationRaw = rawPreview;
        r.toolName      = inv.name.empty() ? "Tool" : inv.name;
        r.commandEcho   = rawPreview.empty()
            ? std::string("<malformed tool_call>") : rawPreview;
        r.errorBody     = inv.invalidReason.empty()
            ? "Invalid tool invocation."
            : inv.invalidReason;
        r.iconUtf8      = "\xE2\x9A\xA0";  // ⚠
        r.chips         = { "error" };

        // Second strike and beyond: the first corrective message did
        // not land, so escalate. Name the repetition explicitly and
        // demand a bare corrected block — small models that ignore the
        // format reminder often still respond to a direct prohibition
        // on repeating the previous output.
        if (!argumentError &&
            m_consecutiveMalformed >= 2 &&
            m_consecutiveMalformed < kMaxMalformedPerTurn) {
            // The corrective instruction has to name the protocol the
            // model is actually speaking: the protocol of the request that
            // produced this reply (m_requestProtocol, see SetRequestProtocol).
            // toolCallId is NOT a usable signal here: a native call with
            // invalid argument JSON has its id cleared on purpose so the
            // malformed sidecar is never persisted, which used to send
            // native models XML repair instructions.  Telling a native
            // caller to emit a literal </tool_call> tag is guidance it
            // cannot act on, and inviting it to hand-write XML mid-turn is
            // worse than saying nothing.
            const bool nativeProtocolCall =
                (m_requestProtocol == ToolProtocol::Native);
            r.errorBody +=
                "\nThis is malformed tool call " +
                std::to_string(m_consecutiveMalformed) + " of " +
                std::to_string(kMaxMalformedPerTurn) +
                " allowed. Do NOT repeat the previous block. Reply with"
                " ONLY one corrected tool call and nothing else," +
                std::string(nativeProtocolCall
                    ? " using the same native tool-call format as before"
                      " with corrected arguments."
                    : " ending with the literal closing tag"
                      " </tool_call>.");
        }

        if (!argumentError &&
            m_consecutiveMalformed >= kMaxMalformedPerTurn) {
            // Render and store the terminal error so native tool-call
            // sidecars are not left orphaned on disk.  No iteration
            // follow-up, but the final error still round-trips through
            // history with the current tool_call_id when one exists.
            EmitAndStoreTerminalToolResult(r, true);

            DrainQueuedInvocationsWithSkippedResults(
                "the agent stopped on repeated malformed tool calls "
                "before this call ran.");

            EndLoop(AgentEndReason::MalformedCap,
                    "Agent stopped: " +
                    std::to_string(kMaxMalformedPerTurn) +
                    " malformed tool calls in a row.");
            return false;
        }

        // Feed the error back and let the model try again.
        if (argumentError) r.chips = { "error", "invalid arguments" };
        FeedResultAndIterate(r, /*countTowardIterationCap=*/argumentError);
        return true;
    }

    // Valid invocation — reset malformed counter (we saw progress).
    m_consecutiveMalformed = 0;

    // Loop guard: stop before dispatch if the model is about to repeat
    // the same exact tool call too many times in a small rolling window.
    std::string signature;
    int repeatCount = 0;
    if (WouldTripLoopGuard(inv, signature, repeatCount)) {
        // Checkpoint before the hard block.  With output-hash progress
        // purging in ResolveToolSignatureOutcome, reaching the threshold
        // means the SAME call has already returned IDENTICAL output on
        // its previous successful runs (progressing repeats were purged
        // and never accumulate).  Give the model exactly one
        // model-facing challenge to change course; the challenged call
        // is NOT dispatched and NOT recorded, so re-issuing the same
        // signature trips the guard again and hard-blocks below.
        if (signature != m_challengedLoopGuardSignature) {
            m_challengedLoopGuardSignature = signature;

            ToolInvocationResult r;
            r.toolTag       = inv.name.empty() ? "tool" : inv.name;
            r.invocationRaw = inv.rawBlock;
            r.iconUtf8      = "\xE2\x9A\xA0";  // ⚠
            r.toolName      = "Loop Guard";
            r.commandEcho   = tool_approval::CommandEcho(inv);
            r.chips         = { "blocked", "loop guard", "checkpoint" };
            r.errorBody     =
                "Loop-guard checkpoint: this exact tool call has been "
                "requested " + std::to_string(repeatCount) +
                " times in the recent window, and its previous identical "
                "runs returned identical output. Repeating it unchanged "
                "will not produce a different result; the next identical "
                "request will hard-stop the agent. Do one of these "
                "instead: change the arguments, use a different tool, use "
                "/wait if you are waiting for something external to "
                "change (a completed wait re-legitimizes an identical "
                "re-check), or ask the user for direction. This call was "
                "not executed.";

            // Same shape as the user-deny path: answer this call, skip
            // the rest of the batch (later calls may depend on this
            // one), then let the model re-plan with the full picture.
            FeedResultOnly(r, /*countTowardIterationCap=*/false);
            DrainQueuedInvocationsWithSkippedResults(
                "the loop-guard checkpoint stopped this batch before "
                "this call ran.");
            ContinueLoop();
            return true;
        }

        ToolInvocationResult r;
        r.toolTag       = inv.name.empty() ? "tool" : inv.name;
        r.invocationRaw = inv.rawBlock;
        r.iconUtf8      = "\xE2\x9A\xA0";  // ⚠
        r.toolName      = "Loop Guard";
        r.commandEcho   = tool_approval::CommandEcho(inv);
        r.chips         = { "blocked", "loop guard" };
        r.errorBody     =
            "Agent stopped before dispatch: the same tool call was requested " +
            std::to_string(repeatCount) +
            " times within the recent loop window and was repeated again "
            "after a checkpoint warning. Tool was not executed.";

        EmitAndStoreTerminalToolResult(r, true);
        DrainQueuedInvocationsWithSkippedResults(
            "the loop guard stopped the agent before this call ran.");
        EndLoop(AgentEndReason::LoopGuard,
                "Agent stopped: repeated the same tool call.");
        return false;
    }

    int cycleDistinctCount = 0;
    if (WouldTripCycleGuard(inv, signature, cycleDistinctCount)) {
        // One checkpoint per agent turn for the cycle guard.  Progress
        // purging already keeps legitimately-progressing A/B/A/B
        // patterns (scroll/snapshot alternation) out of the window: each
        // new-output success purges its stale predecessor, so no
        // progressing signature reaches the kCycleGuardMinRepeats floor.
        // Reaching this point means the window really is churning
        // without progress.
        if (!m_cycleGuardChallenged) {
            m_cycleGuardChallenged = true;

            ToolInvocationResult r;
            r.toolTag       = inv.name.empty() ? "tool" : inv.name;
            r.invocationRaw = inv.rawBlock;
            r.iconUtf8      = "\xE2\x9A\xA0";  // ⚠
            r.toolName      = "Loop Guard";
            r.commandEcho   = tool_approval::CommandEcho(inv);
            r.chips         = { "blocked", "loop guard", "cycle",
                                "checkpoint" };
            r.errorBody     =
                "Cycle-guard checkpoint: the recent tool window is "
                "cycling across " + std::to_string(cycleDistinctCount) +
                " repeated calls without producing new results. Another "
                "cycling call will hard-stop the agent. Break the cycle: "
                "take a genuinely different action, use /wait if you are "
                "waiting for something external, or ask the user for "
                "direction. This call was not executed.";

            FeedResultOnly(r, /*countTowardIterationCap=*/false);
            DrainQueuedInvocationsWithSkippedResults(
                "the cycle-guard checkpoint stopped this batch before "
                "this call ran.");
            ContinueLoop();
            return true;
        }

        ToolInvocationResult r;
        r.toolTag       = inv.name.empty() ? "tool" : inv.name;
        r.invocationRaw = inv.rawBlock;
        r.iconUtf8      = "\xE2\x9A\xA0";  // ⚠
        r.toolName      = "Loop Guard";
        r.commandEcho   = tool_approval::CommandEcho(inv);
        r.chips         = { "blocked", "loop guard", "cycle" };
        r.errorBody     =
            "Agent stopped before dispatch: the recent tool window appears "
            "to be cycling across " + std::to_string(cycleDistinctCount) +
            " repeated tool calls after a checkpoint warning. Tool was "
            "not executed.";

        EmitAndStoreTerminalToolResult(r, true);
        DrainQueuedInvocationsWithSkippedResults(
            "the cycle guard stopped the agent before this call ran.");
        EndLoop(AgentEndReason::LoopGuard,
                "Agent stopped: repeated a cycle of tool calls.");
        return false;
    }
    // NOTE: the signature is recorded in DispatchApprovedAndContinue,
    // i.e. only when the tool actually dispatches.  Recording here —
    // before the approval gate — would count a DENIED call as a repeat,
    // so a legitimate deny → model re-asks → user approves sequence
    // could trip the guard on a tool that only ever ran once.

    ToolContext ctx = m_cb.buildToolContext ? m_cb.buildToolContext()
                                              : ToolContext{};
    if (inv.name == tool_names::kPowerShell && inv.timeoutMsOverride > 0) {
        ctx.timeoutMs = inv.timeoutMsOverride;
    }

    // Per-chat remembered approvals.  If the user has previously
    // approved this tool in this conversation with the "always"
    // variant, skip the approval card entirely and dispatch directly.
    // Read-only tools never enter the gate to begin with.
    const bool alreadyApproved =
        m_history && m_history->IsToolChatApproved(inv.name);

    bool oneShotScriptRunApproved = false;
    if (inv.name == tool_names::kPythonRunScript &&
        !m_oneShotApprovedScriptRun.empty()) {
        std::string requested = NormalizeScriptNameForOneShotApproval(inv.args);
        if (!requested.empty()) {
            for (const auto& candidate : m_oneShotApprovedScriptRun) {
                if (requested == candidate) {
                    oneShotScriptRunApproved = true;
                    break;
                }
            }
        }

        // The carry-forward approval is single-use. If the model asks to run
        // a different script, fall through to the normal approval card and
        // do not keep a stale bypass around for later.
        m_oneShotApprovedScriptRun.clear();
        m_oneShotApprovedScriptRunBeginCredits = 0;
    }

    tool_approval::ApprovalDecision approval;
    const bool needsWriteRoot =
        tool_approval::RequiresWriteRootGrant(inv, ctx, approval);
    const bool needsActionApproval =
        !needsWriteRoot &&
        !alreadyApproved &&
        !oneShotScriptRunApproved &&
        tool_approval::RequiresApproval(inv, ctx, approval);

    if (needsWriteRoot || needsActionApproval) {
        m_awaitingApproval = true;
        m_pendingApprovalInvocation = inv;
        m_pendingApprovalContext    = ctx;
        m_pendingWriteRootGrant = needsWriteRoot
            ? approval.writeRoot
            : std::string();
        if (m_sink) m_sink->OnAgentEvent(AgentEvent::ApprovalRequired(approval.block));
        return true;
    }

    return DispatchApprovedAndContinue(inv, ctx);
}

bool AgentController::DispatchApprovedAndContinue(const ToolInvocation& inv,
                                                  const ToolContext&    ctx)
{
    // Soft-hint nudge.  Set this only at the approved dispatch point so
    // a denied approval cannot receive a factually-wrong repeat warning.
    // The exact-repeat hard guard already ran before any approval card
    // was shown; this is only the one-step-early model-facing hint.
    std::string signature;
    int repeatCount = 0;
    (void)WouldTripLoopGuard(inv, signature, repeatCount);
    const bool consecutiveRepeat =
        !signature.empty() &&
        !m_recentToolSignatures.empty() &&
        m_recentToolSignatures.back().signature == signature;

    // The hint fires only when the previous identical call FAILED.  A
    // progressing repeat (different output each time) is legitimate
    // and is purged by ResolveToolSignatureOutcome, and a
    // non-progressing one runs into the loop-guard checkpoint above,
    // which is the real warning.
    if (consecutiveRepeat &&
        m_recentToolSignatures.back().resolved &&
        m_recentToolSignatures.back().failed &&
        repeatCount == kLoopGuardRepeatThreshold - 1 &&
        repeatCount >= 2) {
        m_pendingSoftHint +=
            "\n\n[notice] You just repeated an exact tool call that "
            "previously FAILED. One more identical call will trip the "
            "loop guard. Try a different approach: fix the cause of the "
            "failure first, read the user's notes (paths.md) if a saved path may exist, "
            "ask the user where the file lives, or use a different tool. "
            "Do NOT repeat this exact call.";
    }

    // Loop guard bookkeeping happens HERE — at the moment the tool
    // actually dispatches — not at the pre-approval check in
    // DispatchAndContinue.  Denied or cancelled approvals therefore
    // never count as "repeats" against a later, genuinely-approved
    // attempt at the same call.
    const std::string dispatchSignature =
        signature.empty() ? BuildToolSignature(inv) : signature;
    RecordToolSignature(dispatchSignature);

    // Typed, non-rendered event for observers/tests/loggers.  Emitted at
    // the approved-dispatch point so trace durations do not include
    // approval wait time or denied calls.
    EmitToolCallEvent(inv, dispatchSignature);

    // wait is agent-loop-owned: no worker, no process -- the frame's
    // WaitExecutor arms a one-shot timer and the loop suspends on
    // m_awaitingAsyncResult until the timer (or Stop) posts the
    // completion event.  Intercepted before DispatchInvocation; the
    // router's DoWait body only serves non-agent paths.
    if (inv.name == tool_names::kWait) {
        return StartWaitTool(inv, ctx);
    }

    // Filesystem tools are synchronous at the router layer, but reads,
    // listings, writes, and Python syntax checks can all block on
    // antivirus or slow/network-backed paths.  Run registered candidates on
    // the frame-owned serialized worker rather than in this wx event handler.
    if (ShouldDispatchToolOnWorker(inv.name)) {
        if (!m_toolWorker || !m_toolWorker->Start(inv, ctx)) {
            ResolveToolSignatureOutcome(inv, /*failed=*/true);
            ToolInvocationResult r = MakeAsyncLaunchErrorResult(
                inv, "The background tool worker is already busy or could not start.");
            FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
            return true;
        }

        m_awaitingAsyncResult    = true;
        m_pendingAsyncInvocation = inv;
        m_pendingAsyncContext    = ctx;
        EmitPendingToolBlock(inv, ctx);
        return true;
    }

    const DispatchOutcome out = DispatchInvocation(
        inv, ctx, m_grepExec, m_cmdExec, m_pythonRunner, m_webFetchExec,
        m_pySession);
    return FinishDispatchedInvocation(inv, ctx, out);
}

bool AgentController::FinishDispatchedInvocation(
    const ToolInvocation& inv,
    const ToolContext&    ctx,
    const DispatchOutcome& out)
{
    switch (out.status) {
        case DispatchStatus::Completed:
            if (inv.name == tool_names::kSetupConnection) {
                ResolveToolSignatureOutcome(inv, !out.result.errorBody.empty(), out.result.body);
                EmitAndStoreTerminalToolResult(out.result, !out.result.errorBody.empty());
                DrainQueuedInvocationsWithSkippedResults("connection setup ended this turn.");
                // Setup may replace the active endpoint/key. Do not continue this
                // turn using the target snapshot taken before the modal dialog.
                EndLoop(AgentEndReason::Normal, "");
                return true;
            }
            // Resolve the just-recorded signature's outcome so the loop
            // guards can distinguish failure loops from legitimate
            // successful repeats.  The success body rides along so
            // progress purging can compare outputs.
            ResolveToolSignatureOutcome(inv, !out.result.errorBody.empty(),
                                        out.result.body);

            if (inv.name == tool_names::kPythonCreateScript &&
                out.result.errorBody.empty() &&
                !out.result.presentedFiles.empty()) {
                m_oneShotApprovedScriptRun.clear();
                m_oneShotApprovedScriptRunBeginCredits = 0;

                // Grant the one-shot run bypass ONLY for the final on-disk
                // artifact filename returned by python_create_script.  The
                // bypass is filename-only by design; path-shaped run requests
                // are forced through the normal approval card.
                //
                // Important safety edge case:
                //   requested: report.py
                //   existing : report.py
                //   created  : report_2.py
                //
                // If we also approved the originally-requested name, the next
                // python_run_script report.py could bypass approval and run the
                // older script instead of the just-reviewed artifact.  Collision
                // renamed scripts therefore require the model to run the final
                // displayed artifact name, or the normal approval card appears.
                const PresentedFile& createdScript = out.result.presentedFiles.front();
                std::string finalName = NormalizeScriptNameForOneShotApproval(
                    createdScript.displayName);

                // Project scripts are created in the project Workflows lane,
                // but bare python_run_script filenames resolve conversation
                // Scripts first.  If a stale same-named conversation script
                // exists, skip the bypass so the normal approval card appears
                // instead of silently running the higher-priority older file.
                if (!finalName.empty() &&
                    !ProjectScriptRunBypassWouldBeShadowedByConversationScript(
                        ctx, createdScript.displayName)) {
                    m_oneShotApprovedScriptRun.push_back(finalName);
                    m_oneShotApprovedScriptRunBeginCredits = 1;
                }
            }

            // The deterministic write-and-stop heuristic exists to keep
            // small models from re-writing the same artifact in a
            // solo-call loop.  When the model explicitly batched more
            // calls behind this write, it has a plan — let the batch run.
            if (m_queuedInvocations.empty() &&
                ShouldStopAfterStandaloneWriteArtifact(
                    inv, out.result, ctx, m_standaloneWritePathsThisTurn)) {
                EmitAndStoreTerminalToolResult(out.result, false);

                if (m_sink) {
                    m_sink->OnAgentEvent(AgentEvent::TurnComplete(
                        StandaloneWriteCompletionMessage(inv, out.result)));
                }

                EndLoop(AgentEndReason::Normal, "");
                return true;
            }

            FeedResultAndIterate(out.result);
            return true;

        case DispatchStatus::Invalid:
            // Dispatch-level failure (e.g. path resolution).  Render, feed
            // back, continue loop — the invocation itself was well-formed.
            ResolveToolSignatureOutcome(inv, /*failed=*/true);
            FeedResultAndIterate(out.result);
            return true;

        case DispatchStatus::Async:
            // Specialized worker running.  Stash both the invocation and its
            // original context so all async completion paths have one state
            // shape and future result policy remains deterministic.
            m_awaitingAsyncResult    = true;
            m_pendingAsyncInvocation = inv;
            m_pendingAsyncContext    = ctx;
            EmitPendingToolBlock(inv, ctx);
            return true;
    }
    return false;
}

bool AgentController::HandleToolWorkerComplete(
    const ToolWorkerResult& workerResult)
{
    if (!m_active || !m_awaitingAsyncResult) return false;
    if (!ShouldDispatchToolOnWorker(m_pendingAsyncInvocation.name)) return false;
    if (workerResult.toolName != m_pendingAsyncInvocation.name) return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    ToolContext ctx = m_pendingAsyncContext;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    if (m_cancelled || workerResult.cancelled) {
        // A filesystem operation may have crossed its non-cancellable commit
        // point before Stop was pressed.  Preserve the real result on screen
        // and in history, then terminate the loop rather than asking the model
        // for another step.
        ResolveToolSignatureOutcome(
            inv, workerResult.outcome.status != DispatchStatus::Completed ||
                 !workerResult.outcome.result.errorBody.empty(),
            workerResult.outcome.result.body);
        return FinishAsyncToolResult(
            inv, workerResult.outcome.result, /*cancelled=*/true);
    }

    return FinishDispatchedInvocation(inv, ctx, workerResult.outcome);
}

void AgentController::FeedResultAndIterate(const ToolInvocationResult& rIn,
                                           bool countTowardIterationCap)
{
    FeedResultOnly(rIn, countTowardIterationCap);
    ContinueLoop();
}

void AgentController::FeedResultOnly(const ToolInvocationResult& rIn,
                                     bool countTowardIterationCap)
{
    ToolInvocationResult r = rIn;
    InlineSmallPdfExtractedMarkdown(r);

    // Decide history demotion (var store) on the RAW body, before the
    // soft hint rides along — a demoted spool must contain tool output
    // only, and the hint must stay visible in the model context.
    std::string historyBody = r.body;
    {
        const std::string cwd =
            m_cb.buildToolContext ? m_cb.buildToolContext().cwd : std::string();
        varstore::DemoteOutcome d = varstore::MaybeDemoteToolBody(
            r.toolTag, r.commandEcho, r.body, cwd,
            DemotionConfigForResult(r));
        if (d.demoted) historyBody = d.cardBody;
    }

    // Consume the pending soft hint set at dispatch.  Appended to body
    // so the notice surfaces in both the model-facing tool message and
    // the on-screen tool block, then cleared (one-shot).
    if (!m_pendingSoftHint.empty()) {
        r.body       += m_pendingSoftHint;   // display copy
        historyBody  += m_pendingSoftHint;   // model copy (card or full)
        m_pendingSoftHint.clear();
    }

    // Emit a ToolBlock event; MyFrame's sink forwards it to
    // DisplayToolBlock.
    EmitToolBlock(r);

    // Round-trip to history.  Uses the exact same format as a
    // user-typed invocation — so from the model's POV, its own
    // calls look identical to user calls on the next turn.  That's
    // deliberate: uniform history means uniform behavior.
    //
    // AddToolResultMessage attaches the tool_call_id sidecar (if any)
    // so the next request — under native protocol — can emit a proper
    // role:"tool" reply threaded to the assistant call.  XML-protocol
    // invocations have empty ids, and AddToolResultMessage degrades to
    // AddUserMessage in that case.
    std::string formatted = ChatHistory::FormatToolBlockAsUserMessage(
        r.toolTag, r.commandEcho, historyBody, r.errorBody, r.chips, r.bodyLang, r.presentedFiles);

    // Step-budget trailer (model-facing only).  Only counted, actually
    // dispatched tool results consume the hard cap; approval denials and
    // malformed-call coaching are recovery/control messages, not tool work.
    //
    // The trailer is stored with the result and replayed unchanged in
    // later turns (ChatHistory no longer strips it: rewriting old tool
    // results broke every provider's prompt cache at each new user
    // message).  So the wording names its scope -- "this turn" -- and an
    // old "nearly used up" line reads as history, not as the budget of
    // whatever turn is current when it is replayed.
    if (countTowardIterationCap) {
        const int stepsUsed = m_iterationsUsed + 1;   // this result inclusive
        const int remaining = m_maxToolSteps - stepsUsed;
        formatted += "\n\n[agent tool step " + std::to_string(stepsUsed) +
                     " of " + std::to_string(m_maxToolSteps) + " this turn]";
        if (remaining <= 2 && remaining > 0) {
            formatted += " Tool steps for this turn are nearly used up: answer "
                         "from the evidence you already have unless one final "
                         "tool call is essential to complete the user's request.";
        }
    }

    m_history->AddToolResultMessage(m_currentToolCallId, formatted, r.viewImages);

    // Consumed — clear so the next iteration's malformed-error
    // path or sync dispatch doesn't accidentally re-use it.
    m_currentToolCallId.clear();

    if (countTowardIterationCap)
        ++m_iterationsUsed;
}

void AgentController::ContinueLoop()
{
    // Iteration-cap check BEFORE kicking off the next request.  A
    // partially-executed batch is drained with skipped results first so
    // the persisted assistant.tool_calls sidecar keeps one reply per
    // call and the next native request stays valid.
    if (m_iterationsUsed >= m_maxToolSteps) {
        DrainQueuedInvocationsWithSkippedResults(
            "the agent reached its tool step cap before this call ran.");

        // Only advertise /agent_steps when there is headroom to raise.
        // At the ceiling the suggestion cannot work, and the model would
        // relay it anyway (it told the user to set 120, which clamps).
        const bool atCeiling = m_maxToolSteps >= kMaxConfigurableToolSteps;
        const std::string msg =
            "Agent stopped after " +
            std::to_string(m_maxToolSteps) +
            " tool step(s). This is a safety cap to prevent runaway loops. " +
            (atCeiling
                ? std::string("Ask the model to continue if you want more "
                              "work; the next turn starts a fresh step budget.")
                : std::string("Ask the model to continue if you want more "
                              "inspection, or raise the cap with /agent_steps <n> "
                              "(maximum ") +
                  std::to_string(kMaxConfigurableToolSteps) + ").");

        EmitAndStoreAgentStatusCard(
            "Agent Status",
            { "stopped", "tool cap", std::to_string(m_maxToolSteps) + " steps" },
            msg,
            true);

        EndLoop(AgentEndReason::IterationCap, msg);
        return;
    }
    if (m_cancelled) {
        DrainQueuedInvocationsWithSkippedResults(
            "the agent loop was stopped by the user.");
        EndLoop(AgentEndReason::Cancelled, "Agent stopped by user.");
        return;
    }

    // Still inside a multi-call batch — execute the next queued
    // invocation from this assistant turn before asking the model for
    // anything new.
    if (!m_queuedInvocations.empty()) {
        DispatchNextQueuedInvocation();
        return;
    }

    // Fire next iteration: add a fresh assistant placeholder for
    // the upcoming streamed reply, prepare the UI, send request.
    // OnAgentIterationBegin lets the frame reset streaming state,
    // render the assistant prefix, and re-arm the streaming flag.
    //
    // The model is pinned, not app-global: it names the assistant turn
    // in the saved transcript AND rides along to sendRequest.  Reading
    // the global would let window A's transcript credit whichever model
    // window B had just loaded.
    std::string model = ResolveWireModel();
    m_history->AddAssistantPlaceholder(model);

    unsigned long genId = m_cb.bumpGenerationId ? m_cb.bumpGenerationId() : 0;
    if (m_sink) m_sink->OnAgentEvent(AgentEvent::IterationBegin());

    std::string body = BuildRequestBody();
    if (!m_cb.sendRequest || !m_cb.sendRequest(model, body, genId)) {
        m_history->RemoveLastAssistantMessage();
        EndLoop(AgentEndReason::SendFailed,
                "Agent stopped: failed to send next request.");
    }
}

// ═══════════════════════════════════════════════════════════════════
//  Event handlers
// ═══════════════════════════════════════════════════════════════════

bool AgentController::HandleAssistantComplete(const std::string& fullResponse,
                                                const std::string& toolCallsJson)
{
    if (!m_active) return false;

    if (m_cancelled) {
        EndLoop(AgentEndReason::Cancelled, "Agent stopped by user.");
        return true;
    }

    // Was the request that produced THIS reply an announced-step nudge?
    // Consumed here so a second announcement in a row ends the turn.
    const bool replyFollowsAnnouncedRecovery = m_lastRequestWasAnnouncedRecovery;
    m_lastRequestWasAnnouncedRecovery = false;

    // Reasoning is not an answer: a reply that is only <think>...</think>
    // (the worker closes reasoning that ran straight to end-of-stream) has
    // nothing the user can read and nothing that reaches the wire.  It is
    // an empty completion and gets the bounded recovery below, instead of
    // ending the loop as if it were a final answer.  Two exceptions keep
    // their own, more specific handling: a complete call written inside
    // leaked reasoning (announced-step recovery names it), and anything the
    // XML parser would still read as a call or a malformed call.
    const bool reasoningOnlyReply =
        toolCallsJson.empty() &&
        lb_completion::IsReasoningOnly(fullResponse) &&
        !lb_announced_step::HasCallInsideLeakedReasoning(fullResponse) &&
        (m_requestProtocol == ToolProtocol::Native || [&] {
            const ParsedAssistantResponse p = ParseAssistantResponse(fullResponse);
            return !p.hasInvocation && p.malformed.empty();
        }());
    const bool hasVisibleAssistantText =
        lb_completion::HasAnyText(fullResponse) && !reasoningOnlyReply;

    // A provider can occasionally end a follow-up stream cleanly but
    // supply neither content nor tool_calls. Treating that as a normal
    // final answer would leave the UI at a bare "model:" prefix right
    // after a successful tool result. Treat it as a transient empty
    // completion instead: remove the unused history placeholder and
    // retry exactly once with an ephemeral system nudge.  The cap is
    // independent of the tool-step budget because no tool ran.
    if (!hasVisibleAssistantText && toolCallsJson.empty()) {
        if (m_history->HasAssistantPlaceholder())
            m_history->RemoveLastAssistantMessage();

        // A reasoning-only reply stays in history (and on screen) as
        // evidence: HasAssistantPlaceholder() is false for it, and the
        // request builder drops a thinking-only assistant turn from the
        // wire, so the retry request is the same as for a blank reply.
        ++m_consecutiveEmptyAssistant;
        if (m_consecutiveEmptyAssistant <= kMaxEmptyAssistantRetries) {
            m_nextRequestSystemNudge =
                "EMPTY ASSISTANT RESPONSE RECOVERY: The immediately previous "
                "agent continuation completed with no prose and no tool call" +
                std::string(reasoningOnlyReply
                    ? " (it contained only reasoning, which the user cannot see). "
                    : ". ") +
                "Continue the user's original task now. If the task is "
                "complete, provide a concise final answer; otherwise call the "
                "next necessary tool. Do not return another empty response.";
            ContinueLoop();
            return true;
        }

        EndLoop(
            AgentEndReason::StreamError,
            reasoningOnlyReply
            ? "Agent stopped: the model replied with reasoning only and no "
              "answer or tool call twice in a row. Send `continue` to resume "
              "from the completed tool result."
            : "Agent stopped: the model returned an empty response twice in a "
              "row. Send `continue` to resume from the completed tool result.");
        return false;
    }

    // Visible prose or a structured tool call proves the provider recovered.
    m_consecutiveEmptyAssistant = 0;
    m_transientRetries = 0;
    m_nextRequestSystemNudge.clear();

    // ── Native protocol path ────────────────────────────────────
    // When the active model is on the native tool-calling protocol
    // AND the streaming layer extracted at least one structured
    // tool_call, we bypass the XML parser entirely.  The model's
    // call(s) arrive as a JSON array of {id, type, function:
    // {name, arguments}} objects; we synthesize ToolInvocations
    // (carrying the call ids), store the assistant message with
    // its tool_calls sidecar so the next request can thread
    // role:"tool" replies, and dispatch through the router exactly
    // the same way XML invocations dispatch.
    //
    // Multi-call batches: when every parsed call has a usable unique
    // id, the full tool_calls sidecar is persisted and the calls
    // execute sequentially (first now, the rest queued); the
    // controller guarantees one role:"tool" reply per persisted call
    // so the transcript stays paired.  Id-less or ambiguous batches
    // fall back to executing only the first invocation and persisting
    // only its matching sidecar entry.
    // Judge by the protocol this response's REQUEST was built with (see
    // SetRequestProtocol).  The live protocol may have changed mid-stream.
    const bool nativeActive = (m_requestProtocol == ToolProtocol::Native);

    if (nativeActive && !toolCallsJson.empty()) {
        std::vector<ToolInvocation> invocations =
            ParseStructuredToolCalls(toolCallsJson);

        if (!invocations.empty()) {
            // Multi-call batch dispatch.  Persist the tool_calls sidecar
            // for every invocation we will execute, queue the rest of
            // the batch, and dispatch sequentially.  The controller
            // guarantees one role:"tool" reply per persisted call
            // (result, error, denied, or skipped), so the next native
            // request keeps a valid paired transcript:
            //   assistant.tool_calls[k].id == role:"tool"[k].tool_call_id
            //
            // Ceiling: anything past kMaxNativeCallsPerTurn is dropped
            // from the sidecar entirely (so no orphaned ids) and the
            // model is told to re-issue the remainder next turn.
            std::string overflowNotice;
            if (invocations.size() >
                static_cast<size_t>(kMaxNativeCallsPerTurn)) {
                const size_t dropped =
                    invocations.size() -
                    static_cast<size_t>(kMaxNativeCallsPerTurn);
                invocations.resize(
                    static_cast<size_t>(kMaxNativeCallsPerTurn));
                overflowNotice =
                    "\n\n[notice] You emitted more tool calls than the per-"
                    "turn batch ceiling (" +
                    std::to_string(kMaxNativeCallsPerTurn) + "). The last " +
                    std::to_string(dropped) + " call(s) were dropped. "
                    "Re-issue them after reading these results if they are "
                    "still needed.";
            }

            // A malformed inner function.arguments string must never be
            // persisted in assistant.tool_calls.  Strict providers validate
            // historical tool-call arguments on the next request and reject
            // the whole transcript before the model can self-correct.
            const bool hasUnsafeNativeArgs = std::any_of(
                invocations.begin(), invocations.end(),
                [](const ToolInvocation& inv) {
                    return AgentHasUnsafeNativeArgs(inv);
                });

            const bool allCallsBatchSafe = std::all_of(
                invocations.begin(), invocations.end(),
                [](const ToolInvocation& inv) {
                    return IsNativeBatchSafeTool(inv.name);
                });

            // Mixed batch: when the reply starts with two or more
            // batch-safe reads followed by a call that is not batch-safe
            // (e.g. read, read, powershell), run the read-only prefix as a
            // batch and drop the rest with a notice, instead of running
            // only the first call.  The dropped call is exactly what the
            // first-call-only rule would have dropped too; the reads it
            // keeps are independent by construction.  (2026-10-30: two
            // such notices left gpt-6-sol issuing one call per request for
            // the remaining ~210 requests of the chat.)
            std::string mixedBatchNotice;
            if (invocations.size() > 1 && !hasUnsafeNativeArgs &&
                !allCallsBatchSafe &&
                !IsNativeBatchSafeWriteSet(invocations)) {
                size_t safePrefix = 0;
                while (safePrefix < invocations.size() &&
                       IsNativeBatchSafeTool(invocations[safePrefix].name))
                    ++safePrefix;
                if (safePrefix >= 2) {
                    std::string droppedNames;
                    for (size_t k = safePrefix; k < invocations.size(); ++k) {
                        if (!droppedNames.empty()) droppedNames += ", ";
                        droppedNames += invocations[k].name;
                    }
                    const size_t dropped = invocations.size() - safePrefix;
                    invocations.resize(safePrefix);
                    mixedBatchNotice =
                        "\n\n[notice] LlamaBoss ran the first " +
                        std::to_string(safePrefix) +
                        " read-only calls of your reply together. The other " +
                        std::to_string(dropped) + " call(s) (" + droppedNames +
                        ") are not batch-safe and were not run; re-issue them "
                        "after reading these results. Independent read-only "
                        "calls (read, read_range, ls, grep, hash, zip_inspect, "
                        "...) may still be batched.";
                }
            }
            const bool runAsBatch = !mixedBatchNotice.empty();

            bool batchMode = invocations.size() > 1 &&
                             !hasUnsafeNativeArgs &&
                             (allCallsBatchSafe || runAsBatch ||
                              IsNativeBatchSafeWriteSet(invocations));
            std::string sidecarJson;
            if (batchMode) {
                sidecarJson =
                    KeepExecutableToolCallsJson(toolCallsJson, invocations);
                // Fail closed to the conservative single-call path when
                // ids are missing, duplicated, or unmatched — pairing
                // would be ambiguous otherwise.
                if (sidecarJson.empty()) batchMode = false;
            }

            if (batchMode) {
                m_history->SetLastAssistantToolCalls(sidecarJson);

                m_queuedInvocations.assign(invocations.begin() + 1,
                                           invocations.end());
                if (!overflowNotice.empty()) {
                    m_pendingSoftHint += overflowNotice;
                }
                if (!mixedBatchNotice.empty()) {
                    m_pendingSoftHint += mixedBatchNotice;
                }

                bool cont = DispatchAndContinue(invocations.front());
                return cont;
            }

            // ── Single-call path (also the id-less fallback) ─────
            // Execute exactly one native tool call and persist only the
            // matching sidecar entry.
            ToolInvocation first = invocations.front();
            if (invocations.size() > 1) {
                if (hasUnsafeNativeArgs) {
                    m_pendingSoftHint +=
                        "\n\n[notice] One or more native tool calls contained "
                        "truncated or invalid JSON arguments. LlamaBoss did not "
                        "persist or execute those unsafe calls. Re-issue any "
                        "remaining calls after reading this result.";
                } else if (!allCallsBatchSafe) {
                    m_pendingSoftHint +=
                        "\n\n[notice] This native response contained " +
                        std::to_string(invocations.size()) +
                        " tool calls, but only independent tools explicitly "
                        "marked batch-safe may execute before you inspect any "
                        "intermediate result. LlamaBoss executed only the first "
                        "call. Re-issue any remaining calls after reading this "
                        "result; do not batch dependent mutations or shell/code "
                        "execution.";
                } else {
                    m_pendingSoftHint +=
                        "\n\n[notice] You emitted " +
                        std::to_string(invocations.size()) +
                        " tool calls in one assistant turn, but this provider did "
                        "not supply usable tool call ids, so LlamaBoss executed only "
                        "the first one to keep the native transcript valid. Re-issue "
                        "any remaining tool calls one at a time after reading this result.";
                }
            }

            if (AgentHasUnsafeNativeArgs(first)) {
                // Do not retain the malformed assistant.tool_calls sidecar and
                // do not thread the error as role:"tool".  A normal user-style
                // corrective result keeps the next provider request valid and
                // gives the model a chance to emit a complete tool call.
                first.toolCallId.clear();
            } else {
                std::string oneToolCallJson =
                    KeepOnlySelectedToolCallJson(toolCallsJson, first.toolCallId);

                if (!oneToolCallJson.empty()) {
                    m_history->SetLastAssistantToolCalls(oneToolCallJson);
                } else {
                    // Defensive fallback: if we could not safely attach the
                    // assistant.tool_calls sidecar, do not add the upcoming
                    // result as role:"tool".  Let AddToolResultMessage degrade
                    // to the legacy user-message format instead; that is valid
                    // for both XML and native requests, while an orphan tool
                    // message is not.
                    first.toolCallId.clear();
                }
            }

            bool cont = DispatchAndContinue(first);
            return cont;
        }

        // Model emitted structured toolCallsJson but none of the entries
        // could be projected into a ToolInvocation.  Treat this like a
        // malformed tool call and feed the error back once; silently ending
        // the loop here makes native-tool regressions look like the assistant
        // simply ignored its own call.
        ToolInvocation bad;
        bad.valid         = false;
        bad.rawBlock      = "[native tool_call] " + toolCallsJson;
        bad.invalidReason = "Native tool call payload could not be parsed.";
        bool cont = DispatchAndContinue(bad);
        return cont;
    }

    // When native protocol is active and the model emitted NO
    // toolCallsJson at all, the response is the model's final prose
    // answer.  Do NOT fall through to XML parsing of fullResponse --
    // prose can legitimately contain <tool_call> as plain text (when
    // the model explains its own tool-call protocol, cites docs, or
    // quotes source code that mentions <tool_call> blocks), and the
    // XML parser would synthesize a spurious malformed-invocation
    // error.  Native function-call is authoritative when active;
    // empty == final answer, end loop.
    // Announced-step recovery: mid-task (at least one tool step this
    // turn), the reply only promises the next step ("Now step 9:", "Let me
    // write it.") with no call.  Ending here leaves the task half done, so
    // give the model one more request with a trailing control note.
    // Bounded per turn and never twice in a row; the prose stays in
    // history and on screen exactly as streamed.
    // A complete call written inside leaked reasoning (before a stray
    // </think>) is never executed -- correctly -- but the model then
    // reports it as done.  Nudge it to re-issue the call properly.
    // Checked on any reply, including a turn's first.
    //
    // Shared by BOTH no-call exits.  It used to live only on the XML path,
    // so on native tool calling (Strata, llama-server --jinja, OpenAI) a
    // reply like "Let me write it." with no tool_calls ended the turn at
    // the native early-exit below and the user had to type "go ahead".
    auto tryAnnouncedStepRecovery = [&](const std::string& prose) -> bool {
        const bool callInLeakedReasoning =
            lb_announced_step::HasCallInsideLeakedReasoning(fullResponse);
        const bool midTask = m_iterationsUsed > 0 || m_toolAttemptsThisTurn > 0;
        if (replyFollowsAnnouncedRecovery ||
            m_announcedStepRecoveries >= kMaxAnnouncedStepRecoveries ||
            !(callInLeakedReasoning ||
              (midTask && lb_announced_step::LooksLikeAnnouncedNextStep(prose)))) {
            return false;
        }
        ++m_announcedStepRecoveries;
        m_lastRequestWasAnnouncedRecovery = true;
        m_nextRequestTrailingNote = callInLeakedReasoning
            ? "[LlamaBoss loop note, not from the user] Your previous reply "
              "wrote a tool call inside your reasoning (before </think>), so "
              "it did NOT run and no tool result exists for it. Do not report "
              "it as done. If you still need it, emit the tool call now, "
              "outside your reasoning."
            : "[LlamaBoss loop note, not from the user] Your previous reply "
              "described a next step but contained no tool call, so nothing "
              "ran. If every requested step is complete, give the final "
              "answer now. Otherwise call the tool for that step now.";
        ContinueLoop();
        return true;
    };

    if (nativeActive && toolCallsJson.empty()) {
        // Native reply with no structured tool_calls.  VisibleText() inside
        // the detector strips <think> blocks, so the raw reply is the prose.
        if (tryAnnouncedStepRecovery(fullResponse))
            return true;

        // Diagnostic only: a native turn whose text still carries an XML
        // tool-call block usually means a protocol mismatch between the
        // request and this parse.  Behaviour is unchanged (end loop), but
        // leave a trail so it never again looks like the model just quit.
        if (fullResponse.find("<tool_call") != std::string::npos) {
            if (m_appState) {
                if (auto* logger = m_appState->GetLogger())
                    logger->warning(
                        "Native turn ended with no structured tool_calls but "
                        "the response text contains <tool_call - possible "
                        "tool-protocol mismatch");
            }
        }
        EndLoop(AgentEndReason::Normal, "");
        return false;
    }

    // ── XML protocol path ───────────────────────────────────────
    ParsedAssistantResponse parsed = ParseAssistantResponse(fullResponse);

    // Malformed-only reply (has blocks but all unparseable).
    // Treat this as if we received one invalid invocation — the
    // counter-based stop rule kicks in.
    if (!parsed.hasInvocation && !parsed.malformed.empty()) {
        // Strip the unparseable block from the stored assistant
        // message, mirroring the valid-invocation strip below.
        // MyFrame's OnAssistantComplete already finalized the last
        // assistant message with the FULL response — broken block
        // included — and replaying a multi-KB verbatim copy of the
        // model's own mistake on every remaining iteration re-anchors
        // exactly the pattern the error result is coaching it away
        // from (see the preview note in DispatchAndContinue).  The
        // compact head+tail preview still reaches the model once, via
        // the error result's command echo, so it can self-correct
        // without the full block dominating its context.
        if (m_history->HasAssistantPlaceholder() ||
            m_history->GetMessageCount() > 0) {
            m_history->UpdateLastAssistantMessage(parsed.prose);
        }
        if (parsed.prose.empty()) {
            m_history->RemoveLastAssistantMessage();
        }

        ToolInvocation bad;
        bad.valid         = false;
        bad.rawBlock      = parsed.malformed.front().rawText;
        bad.invalidReason = parsed.malformed.front().reason;
        bool cont = DispatchAndContinue(bad);
        return cont;  // true if loop continuing; false if we bailed
    }

    // No tool call at all — this is the model's final answer.
    // MyFrame already rendered the streamed prose; we just exit
    // the loop and let normal completion flow through.
    if (!parsed.hasInvocation) {
        // Announced-step recovery (see tryAnnouncedStepRecovery above).
        if (tryAnnouncedStepRecovery(parsed.prose))
            return true;

        // Normal end of loop — no user message needed.
        EndLoop(AgentEndReason::Normal, "");
        return false;   // let MyFrame do normal completion handling
    }

    // Has a tool call.  The model's reply may have included prose
    // before the <tool_call>.  That prose was already streamed to
    // the display via DisplayAssistantDelta; we only need to clean
    // up history — strip the <tool_call> block from the stored
    // assistant message so it reads as prose-only.
    if (m_history->HasAssistantPlaceholder() ||
        m_history->GetMessageCount() > 0) {
        // Replace the last assistant message (which was just
        // finalized by MyFrame's OnAssistantComplete before this
        // call) with the prose portion only.  If prose is empty,
        // the message effectively disappears — that's fine,
        // reduces noise.
        m_history->UpdateLastAssistantMessage(parsed.prose);
    }

    // If prose is empty AND the model emitted only a tool call,
    // remove the now-empty assistant message so history stays tidy.
    // (An empty assistant message before a tool-result user message
    // confuses chat templates on some models.)
    if (parsed.prose.empty()) {
        m_history->RemoveLastAssistantMessage();
    }

    AgentApplyXmlPowerShellTimeoutDirective(parsed.invocation);
    bool cont = DispatchAndContinue(parsed.invocation);
    return cont;
}

// Parse the structured tool_calls JSON from the streaming response
// into ToolInvocations.  Each entry's `function.arguments` is a
// JSON-encoded string per OpenAI spec; ProjectStructuredArgs flattens
// it into the args-string contract the dispatchers expect.
//
// On any malformed entry we skip it rather than abort the whole
// batch — partial dispatch is better than total failure.
std::vector<ToolInvocation> AgentController::ParseStructuredToolCalls(
    const std::string& toolCallsJson)
{
    std::vector<ToolInvocation> out;
    if (toolCallsJson.empty()) return out;

    Poco::JSON::Array::Ptr arr;
    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(toolCallsJson);
        arr = var.extract<Poco::JSON::Array::Ptr>();
    } catch (...) {
        return out;
    }
    if (!arr) return out;

    for (size_t i = 0; i < arr->size(); ++i) {
        Poco::JSON::Object::Ptr entry;
        try { entry = arr->getObject(i); } catch (...) { continue; }
        if (!entry) continue;

        ToolInvocation inv;
        try { inv.toolCallId = entry->getValue<std::string>("id"); }
        catch (...) { /* leave empty */ }

        Poco::JSON::Object::Ptr fn;
        try { fn = entry->getObject("function"); } catch (...) { continue; }
        if (!fn) continue;

        try { inv.name = fn->getValue<std::string>("name"); }
        catch (...) { /* leave empty */ }

        // arguments is a JSON-encoded string.  We parse it as a
        // small JSON object and project to the legacy args-string
        // shape that ValidateToolArgs and the dispatchers expect.
        std::string argsRaw;
        bool argsFieldIsString = true;
        try { argsRaw = fn->getValue<std::string>("arguments"); }
        catch (...) {
            argsRaw.clear();
            argsFieldIsString = false;
        }

        inv.rawBlock = "[native tool_call] " + inv.name + "(" + argsRaw + ")";

        // Validate the inner JSON before projecting it into the legacy
        // single-string command shape.  The outer tool_calls array may be
        // perfectly valid while function.arguments is a truncated string.
        // Passing that string through as PowerShell both misdiagnoses the
        // failure and poisons the next native transcript.
        if (!argsFieldIsString || !AgentNativeArgsJsonIsValidObject(argsRaw)) {
            inv.args.clear();
            inv.valid = false;
            inv.invalidReason =
                std::string(kInvalidNativeArgsJsonPrefix) +
                " No tool was executed. Reissue the complete tool call "
                "using the parameter names from the tool catalog.";
            out.push_back(std::move(inv));
            continue;
        }

        // Envelope unwrap: {"arguments":{"args":"..."}} or
        // {"arguments":"{\"args\":...}"} -- the model nested the real
        // parameters one level down.  Only when "arguments" is the sole key
        // and the tool has no parameter of that name, so nothing valid is
        // reinterpreted.  The stored tool_calls sidecar keeps the model's
        // original text (the Responses replay compares against it); only
        // the projection for validation, approval and dispatch changes.
        {
            std::string unwrapped;
            if (AgentUnwrapArgumentsEnvelope(inv.name, argsRaw, unwrapped)) {
                argsRaw = unwrapped;
                m_pendingSoftHint +=
                    "\n\n[notice] Your " + inv.name + " call nested its "
                    "parameters inside an \"arguments\" key. LlamaBoss "
                    "unwrapped it this time; pass the parameters at the top "
                    "level of the arguments object.";
            }
        }

        if (inv.name == tool_names::kPowerShell) {
            std::string timeoutError;
            if (!AgentReadNativePowerShellTimeout(
                    argsRaw, inv.timeoutMsOverride, timeoutError)) {
                inv.args.clear();
                inv.valid = false;
                inv.invalidReason = timeoutError;
                out.push_back(std::move(inv));
                continue;
            }
        }

        if (inv.name == tool_names::kGrep) {
            std::string grepError;
            if (AgentNativeGrepHasLineBreak(argsRaw, grepError)) {
                inv.args.clear();
                inv.valid = false;
                inv.invalidReason = grepError;
                out.push_back(std::move(inv));
                continue;
            }
        }

        // Copied elision marker: checked on the RAW arguments so a
        // marker in any field -- projected or not -- is caught before
        // projection, approval or execution.  Routed as an ordinary
        // invalid call; the arguments are valid JSON, so the native
        // sidecar stays safe to persist.
        if (lb_toolcall_elision::ContainsArgElisionMarker(argsRaw)) {
            inv.args.clear();
            inv.valid = false;
            // Does the spool file the marker names actually exist?  Models
            // also INVENT the marker on brand-new calls (seen with
            // Qwen3.8-Flash-Next writing _harn3.txt), with a made-up hash;
            // pointing them at a file that was never written cost a failed
            // read and another rejected call.
            inv.invalidReason =
                lb_toolcall_elision::CopiedElisionRejection(
                    argsRaw, AgentSpoolStateForMarker(
                        argsRaw, m_cb.buildToolContext
                                     ? m_cb.buildToolContext().cwd
                                     : std::string()));
            out.push_back(std::move(inv));
            continue;
        }

        inv.args = ProjectStructuredArgs(inv.name, argsRaw);

        // Validate now so DispatchAndContinue can route the same
        // way malformed XML invocations route.
        std::string reason;
        if (inv.name.empty()) {
            inv.valid         = false;
            inv.invalidReason = "tool call missing function name";
        } else if (!ValidateToolArgs(inv.name, inv.args, reason)) {
            inv.valid         = false;
            inv.invalidReason = reason;
            // Valid JSON for a known tool; a value failed validation.
            // Cleared below when none of the parameter names match.
            inv.argumentError = true;

            // The most common native-path validation failure is a
            // hallucinated parameter name: ProjectStructuredArgs found
            // none of the schema fields, projected an empty args
            // string, and the validator reported a generic "requires
            // a path"-style error.  Name the keys the model actually
            // sent so it can fix the parameter name on the next try
            // instead of re-guessing blind.
            if (inv.args.empty() && !argsRaw.empty()) {
                std::string known, unknown, missing;
                const ToolSpec* spec = GetGlobalRouter().Find(inv.name);
                const bool haveSchema = spec &&
                    AgentSplitKeysBySchema(argsRaw, spec->parameters_json_schema,
                                           known, unknown, missing);
                if (haveSchema && !known.empty()) {
                    // Some names are right: say exactly what is wrong
                    // instead of the legacy validator's "received no
                    // arguments" plus its one-line text syntax, which
                    // does not apply to native calls.
                    std::string why = inv.name +
                        " could not use these arguments; no tool was executed."
                        " Recognised parameters: " + known + ".";
                    if (!missing.empty())
                        why += " Missing required parameter(s): " + missing + ".";
                    if (!unknown.empty())
                        why += " Not parameters of this tool: " + unknown + ".";
                    if (missing.empty() && unknown.empty()) {
                        const std::string badValues =
                            AgentDescribeBadArgValues(argsRaw);
                        if (!badValues.empty())
                            why += " " + badValues;
                        else
                            why += " Every parameter name is right, so at least one"
                                   " value has the wrong type or shape; check that"
                                   " parameter's description in the tool catalog.";
                    }
                    if (inv.name == tool_names::kReadRange)
                        why += " read_range example: {\"path\":\"file.txt\","
                               "\"ranges\":[{\"start\":60,\"end\":115}]}.";
                    inv.invalidReason = why;
                } else {
                    // No parameter name matches: the call shape itself is
                    // wrong, so it stays a malformed call.
                    inv.argumentError = false;
                    std::string keys = AgentListJsonObjectKeys(argsRaw);
                    if (!keys.empty()) {
                        inv.invalidReason +=
                            " (your tool call sent JSON argument keys: " + keys +
                            " — none match this tool's parameter schema; use the"
                            " parameter names from the tool catalog)";
                    }
                }
            }
        } else {
            inv.valid = true;
        }

        out.push_back(std::move(inv));
    }

    return out;
}

// Project the OpenAI structured arguments (a JSON object inside a
// stringified payload) onto LlamaBoss's legacy args-string form.
//
// Most tools' wire schemas declare a single string parameter named
// "args" carrying the same legacy args body the XML protocol
// produced, and the dispatchers reuse their existing per-tool
// parsers without a structured-args branch.  pwd is the lone
// no-args exception: empty string always.
//
// Tools with structured shapes:
//   write             : {path, content}              → "path\ncontent"
//   overwrite_file    : {path, content}              → "path\ncontent"
//   read/open/ls/mkdir/delete: {path} or aliases     → "path"
//   edit              : {path, old_str, new_str}     → sentinel form
//   grep              : {pattern, path?}             → "pattern\npath"
//   python_run_script : {script, argv?[]}            → "script\narg1\narg2"
// The flattened result feeds the existing dispatcher/parser code
// verbatim, so tool internals stay unchanged.  Backward-compat:
// if a model emits the old {args} shape, the trailing fallback at
// the bottom picks it up.
//
// Parse failures fail closed.  ParseStructuredToolCalls validates the
// inner JSON before calling this helper; the empty fallback below is a
// defensive backstop for any future direct caller.
std::string AgentController::ProjectStructuredArgs(
    const std::string& toolName,
    const std::string& argsJson)
{
    if (toolName == tool_names::kPwd) return std::string();
    if (toolName == tool_names::kSetupConnection) return argsJson;

    Poco::JSON::Object::Ptr obj;
    try {
        Poco::JSON::Parser parser;
        auto var = parser.parse(argsJson.empty() ? std::string("{}") : argsJson);
        obj = var.extract<Poco::JSON::Object::Ptr>();
    } catch (...) {
        return std::string();
    }
    if (!obj) return std::string();

    // Small helper: pull a string field, return empty on absence
    // or type mismatch (rather than throw) so the projection
    // stays best-effort.
    auto getStr = [&](const std::string& key) -> std::string {
        if (!obj->has(key)) return std::string();
        try { return obj->getValue<std::string>(key); }
        catch (...) { return std::string(); }
    };

    // Small helper: pull the most common path-ish native field.
    // A few providers/models keep choosing {path} even for legacy
    // single-string tools that historically declared {args}; accept
    // those aliases so harmless read/open/ls/mkdir calls do not burn
    // the malformed-call budget.
    auto getPathLike = [&]() -> std::string {
        static const char* kKeys[] = {
            "path", "file_path", "filepath", "file", "filename", "directory", "dir"
        };
        for (const char* key : kKeys) {
            std::string v = getStr(key);
            if (!v.empty()) return v;
        }
        return std::string();
    };

    // Small helper: pull a JSON array field as text argv tokens.
    // String entries pass through unchanged; simple scalar entries are
    // converted by Poco so native callers cannot accidentally drop
    // a numeric option value such as 1.
    auto getStringArray = [&](const std::string& key) -> std::vector<std::string> {
        std::vector<std::string> out;
        if (!obj->has(key)) return out;
        try {
            Poco::JSON::Array::Ptr arr = obj->getArray(key);
            if (!arr) return out;
            out.reserve(arr->size());
            for (size_t i = 0; i < arr->size(); ++i) {
                try {
                    std::string item = arr->get(i).convert<std::string>();
                    out.push_back(std::move(item));
                } catch (...) {
                    // Skip malformed argv entries; validator/runtime
                    // will still reject an empty script name below.
                }
            }
        } catch (...) {
            // Not an array.  Leave empty so legacy {args} fallback
            // can still run if present.
        }
        return out;
    };

    // ── python_create_script: {filename, content} → "filename\n" + content
    // This creates a reviewable .py artifact in the Scripts lane.
    // It does not execute the script.
    if (toolName == tool_names::kPythonCreateScript && obj->has("filename")) {
        std::string filename = getStr("filename");
        std::string content  = getStr("content");
        if (!filename.empty()) {
            return filename + "\n" + content;
        }
    }

    // ── write: {path, content} → "path\n" + content ─────────────
    // SplitPathAndContent reads the first line as the path and
    // everything after the first '\n' as the content body, so the
    // simple concatenation reproduces the legacy shape exactly.
    // We only engage this branch if `path` is present; otherwise we
    // fall through so a model still emitting the old {args} shape
    // gets handled as a backward-compat case.
    //
    // `content` is REQUIRED and must be a JSON string.  A missing key,
    // a misspelled key ("contents", "text") or a non-string value (an
    // object for a .json file) projects to "", which the validator
    // rejects; the diagnostic below then names the missing or
    // wrongly-typed parameter.  Projecting "path\n" instead would
    // create an empty file, or make overwrite_file truncate an
    // existing one, while reporting success.  An explicit
    // "content":"" still works.
    if ((toolName == tool_names::kWrite ||
         toolName == tool_names::kOverwriteFile ||
         toolName == tool_names::kWritePowerShellScript) && obj->has("path")) {
        std::string path = getStr("path");
        if (!obj->has("content")) return std::string();
        std::string content;
        try { content = obj->getValue<std::string>("content"); }
        catch (...) { return std::string(); }
        if (!path.empty()) {
            return path + "\n" + content;
        }
    }

    // ── edit: {path, old_str, new_str} → sentinel form ──────────
    // ParseEditArgs requires <<<OLD>>> and <<<NEW>>> each on their
    // own line.  We surround them with '\n' on both sides; a missing
    // trailing newline on new_str is fine — ParseEditArgs accepts
    // either shape.  Empty new_str produces a delete-OLD operation
    // (allowed).  Empty old_str makes ParseEditArgs reject with a
    // useful "<<<OLD>>> block is empty" message — the model gets
    // clear feedback instead of silent misbehavior.
    if (toolName == tool_names::kEdit && obj->has("path")) {
        std::string path = getStr("path");
        std::string oldS = getStr("old_str");
        std::string newS = getStr("new_str");
        if (!path.empty()) {
            return path + "\n<<<OLD>>>\n" + oldS +
                   "\n<<<NEW>>>\n" + newS;
        }
    }

    // ── simple path tools: {path} / {file_path} → "path" ─────────
    // Some native callers prefer structured path keys even when the
    // tool catalog still exposes a legacy {args} string.  Keep the
    // legacy {args} fallback below, but accept path-like aliases for
    // tools whose dispatcher consumes a single path argument.
    if (toolName == tool_names::kRead ||
        toolName == tool_names::kOpen ||
        toolName == tool_names::kLs ||
        toolName == tool_names::kMkdir ||
        toolName == tool_names::kDelete) {
        std::string path = getPathLike();
        if (!path.empty()) return path;
    }

    // ── copy: {source, destination, overwrite?} → "src\ndst[\noverwrite]"
    // Common aliases (src/dst, from/to) are accepted so a reasonable
    // first attempt does not burn a malformed-call strike.
    if (toolName == tool_names::kCopy) {
        std::string src = getStr("source");
        if (src.empty()) src = getStr("src");
        if (src.empty()) src = getStr("from");
        std::string dst = getStr("destination");
        if (dst.empty()) dst = getStr("dest");
        if (dst.empty()) dst = getStr("dst");
        if (dst.empty()) dst = getStr("to");
        if (!src.empty() && !dst.empty()) {
            bool overwrite = false;
            if (obj->has("overwrite")) {
                try { overwrite = obj->getValue<bool>("overwrite"); }
                catch (...) {
                    const std::string v = getStr("overwrite");
                    overwrite = (v == "true" || v == "True" || v == "1");
                }
            }
            return src + "\n" + dst + (overwrite ? "\noverwrite" : "");
        }
    }

    // ── hash: {path, expected?} → "path[\nexpected]" ─────────────
    if (toolName == tool_names::kHash) {
        std::string path = getPathLike();
        std::string expected = getStr("expected");
        if (expected.empty()) expected = getStr("sha256");
        if (expected.empty()) expected = getStr("compare_to");
        if (!path.empty()) return expected.empty() ? path : path + "\n" + expected;
    }

    // ── view_image: {paths:[...]} / {path} / {paths:"a"} → one per line
    // Models routinely send a single string where an array was declared,
    // or fall back to the {path} alias used by read; accept all three.
    if (toolName == tool_names::kViewImage) {
        std::vector<std::string> paths = getStringArray("paths");
        if (paths.empty()) {
            std::string one = getStr("paths");
            if (one.empty()) one = getPathLike();
            if (!one.empty()) paths.push_back(one);
        }
        if (!paths.empty()) {
            std::string joined;
            for (size_t i = 0; i < paths.size(); ++i) {
                if (i) joined += "\n";
                joined += paths[i];
            }
            return joined;
        }
    }

    // ── read_head: {path, lines} → "<lines>\n<path>" ─────────
    if (toolName == tool_names::kReadHead) {
        std::string path = getPathLike();
        std::string lines;
        if (obj->has("lines")) {
            try { lines = std::to_string(obj->getValue<int>("lines")); }
            catch (...) { lines.clear(); }
        }
        if (!path.empty()) {
            return (lines.empty() ? std::string("40") : lines) + "\n" + path;
        }
    }

    // ── read_range: multi-range or backward-compatible single range ──
    // Native multi-range shape:
    //   {path, ranges:[{start,end}, ...]}
    // becomes the router's compact transport:
    //   "start:end,start:end\n<path>"
    // The {path,start,end} shape is also accepted.
    //
    // Pair form {path, ranges:[[start,end], ...]} is accepted too: the
    // intent is unambiguous, and rejecting it costs malformed-call
    // strikes plus a misleading error.  Mixed objects and pairs are
    // fine.  Anything else still projects to "" and fails validation
    // with the shape-specific message below.
    if (toolName == tool_names::kReadRange) {
        std::string path = getPathLike();
        if (!path.empty() && obj->has("ranges")) {
            try {
                Poco::JSON::Array::Ptr arr = obj->getArray("ranges");
                if (arr && arr->size() > 0) {
                    std::ostringstream flat;
                    for (size_t i = 0; i < arr->size(); ++i) {
                        long long start = 0, end = 0;
                        if (Poco::JSON::Object::Ptr one = arr->getObject(i)) {
                            if (!one->has("start") || !one->has("end"))
                                return std::string();
                            try {
                                start = one->getValue<long long>("start");
                                end   = one->getValue<long long>("end");
                            } catch (...) {
                                return std::string();
                            }
                        } else if (Poco::JSON::Array::Ptr pair = arr->getArray(i)) {
                            if (pair->size() != 2) return std::string();
                            try {
                                start = pair->getElement<long long>(0);
                                end   = pair->getElement<long long>(1);
                            } catch (...) {
                                return std::string();
                            }
                        } else {
                            return std::string();
                        }
                        if (start <= 0 || end <= 0) return std::string();
                        if (i) flat << ',';
                        flat << start << ':' << end;
                    }
                    flat << '\n' << path;
                    return flat.str();
                }
            } catch (...) {
                return std::string();
            }
        }

        long long start = 0, end = 0;
        if (obj->has("start")) { try { start = obj->getValue<long long>("start"); } catch (...) {} }
        if (obj->has("end"))   { try { end   = obj->getValue<long long>("end");   } catch (...) {} }
        if (!path.empty() && start > 0 && end > 0) {
            return std::to_string(start) + ":" + std::to_string(end) + "\n" + path;
        }
    }

    // ── grep: {pattern, path?, context?} → optional marker + lines ──
    // The newline shape lets native callers search for literal patterns
    // containing spaces without triggering the legacy "first whitespace
    // token is pattern" parser.  A private @context=N first line carries
    // grep -C semantics unambiguously to the shared legacy dispatcher.
    if (toolName == tool_names::kGrep && obj->has("pattern")) {
        std::string pattern = getStr("pattern");
        std::string path    = getStr("path");
        if (!pattern.empty()) {
            long long context = 0;
            if (obj->has("context")) {
                try { context = obj->getValue<long long>("context"); }
                catch (...) { return std::string(); }
                if (context < 0) return std::string();
            }

            std::ostringstream flat;
            // Always emit the native marker, including context=0.  Besides
            // carrying -C, it keeps a space-containing pattern unambiguous
            // even when no path argument follows it.
            flat << "@context=" << context << '\n';
            flat << pattern;
            if (!path.empty()) flat << '\n' << path;
            return flat.str();
        }
    }

    // ── python_run_script: {script, argv?[]} → script + arg lines ──
    // The runner already treats every later line as exactly one argv
    // token.  Native structured argv removes the fragile model-facing
    // "one token per line" prose while preserving runner behavior.
    if (toolName == tool_names::kPythonRunScript && obj->has("script")) {
        std::string script = getStr("script");
        if (!script.empty()) {
            std::ostringstream flat;
            flat << script;
            for (const std::string& arg : getStringArray("argv")) {
                // The legacy runner's transport is one argv token per
                // line, so keep each native argv element on exactly one
                // line.  If a model tries to put embedded newlines in an
                // argument, collapse them to spaces instead of letting one
                // JSON array element become several argv tokens.
                std::string oneLineArg = arg;
                std::replace(oneLineArg.begin(), oneLineArg.end(), '\r', ' ');
                std::replace(oneLineArg.begin(), oneLineArg.end(), '\n', ' ');
                flat << "\n" << oneLineArg;
            }
            return flat.str();
        }
    }

    // ── Single-string tools, plus backward-compat fallback ──────
    // Remaining single-string tools (read, ls, open, mkdir, delete,
    // powershell, etc.) declare one "args" string property and the
    // dispatcher's per-tool parser consumes it. This branch is also
    // the backward-compat fallback for tools migrated to structured
    // schemas when a model or saved replay still emits {args}.
    if (obj->has("args")) {
        try { return obj->getValue<std::string>("args"); }
        catch (...) { /* fall through */ }
    }
    return std::string();
}


bool AgentController::FinishAsyncToolResult(const ToolInvocation&       inv,
                                            const ToolInvocationResult& r,
                                            bool                        cancelled,
                                            bool countTowardIterationCap)
{
    if (cancelled) {
        // Still render the (likely-partial) result so the user sees
        // what came back before the cancel landed, and round-trip it
        // to history so the model's transcript reflects what actually
        // happened.
        EmitToolBlock(r);

        // RLM Phase A: history copy may be demoted to a Vars\ handle card.
        std::string historyBody = r.body;
        {
            const std::string cwd =
                m_cb.buildToolContext ? m_cb.buildToolContext().cwd : std::string();
            varstore::DemoteOutcome d = varstore::MaybeDemoteToolBody(
                r.toolTag, r.commandEcho, r.body, cwd,
                DemotionConfigForResult(r));
            if (d.demoted) historyBody = d.cardBody;
        }

        std::string formatted = ChatHistory::FormatToolBlockAsUserMessage(
            r.toolTag, r.commandEcho, historyBody, r.errorBody, r.chips, r.bodyLang, r.presentedFiles);
        m_history->AddToolResultMessage(inv.toolCallId, formatted, r.viewImages);

        DrainQueuedInvocationsWithSkippedResults(
            "the agent loop was stopped by the user before this call ran.");

        EndLoop(AgentEndReason::Cancelled, "Agent stopped by user.");
        return true;
    }

    // Async outcome lands here; resolve before continuing so a
    // successful retry-after-fix purges the earlier failed records of
    // the same call (e.g. python_run_script after python_create_script).
    // The success body rides along so progress purging can compare
    // outputs.
    ResolveToolSignatureOutcome(inv, !r.errorBody.empty(), r.body);

    FeedResultAndIterate(r, countTowardIterationCap);
    return true;
}

bool AgentController::HandleGrepComplete(const GrepResult& grepResult)
{
    if (!m_active || !m_awaitingAsyncResult) return false;

    // Defensive: only consume the event if THIS controller fired
    // the grep call.  Without this check, a stale /grep result
    // could be mis-attributed while another async tool is pending.
    if (m_pendingAsyncInvocation.name != tool_names::kGrep)
        return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    ToolInvocationResult r;
    r.toolTag       = tool_names::kGrep;
    r.invocationRaw = inv.rawBlock;
    r.iconUtf8      = tool_approval::ToolIcon(inv.name);
    r.toolName      = tool_approval::ToolDisplayName(inv.name);
    r.commandEcho   = grepResult.commandEcho;
    r.chips         = grepResult.chips;
    r.body          = grepResult.body;
    r.errorBody     = grepResult.errorBody;
    r.bodyLang      = grepResult.bodyLang;

    return FinishAsyncToolResult(inv, r, m_cancelled || grepResult.cancelled);
}

// ─── powershell completion ──────────────────────────────────────
//
// Mirrors HandleGrepComplete.  The chip composition matches
// the slash /cmd renderer so the agent-rendered ToolBlock and the
// history round-trip carry the same status / elapsed / truncated
// markers a user-typed /cmd would.
//
// Cancel handling: if either the loop was cancelled OR the
// executor reports cancelled, render whatever output we have, feed
// it back to history (so the model's transcript reflects what
// actually happened), and end the loop.
bool AgentController::HandleCmdComplete(const CmdResult& cmdResult)
{
    if (!m_active || !m_awaitingAsyncResult) return false;

    // Defensive: only consume the event if THIS controller fired
    // the call.  Without this check, a /cmd run started before the
    // loop began (and still in flight) could be mis-attributed.
    if (m_pendingAsyncInvocation.name != tool_names::kPowerShell)
        return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    // Build chips identical to the slash /cmd result layout.
    std::vector<std::string> chips;
    if (cmdResult.cancelled) {
        chips.push_back("cancelled");
    } else if (cmdResult.timedOut) {
        chips.push_back("timed out");
    } else {
        std::ostringstream ec;
        ec << "exit " << cmdResult.exitCode;
        chips.push_back(ec.str());
    }
    {
        std::ostringstream ts;
        ts << std::fixed;
        ts.precision(cmdResult.elapsedSec < 10.0 ? 2 : 1);
        ts << cmdResult.elapsedSec << "s";
        chips.push_back(ts.str());
    }
    if (cmdResult.truncated) chips.push_back("truncated");
    if (cmdResult.descendantsTerminated)
        chips.push_back(cmdResult.buildHelpersCleaned
            ? "build helpers cleaned" : "background stopped");

    ToolInvocationResult r;
    r.toolTag       = tool_names::kPowerShell;
    r.invocationRaw = inv.rawBlock;
    r.iconUtf8      = tool_approval::ToolIcon(inv.name);
    r.toolName      = tool_approval::ToolDisplayName(inv.name);
    r.commandEcho   = cmdResult.command;
    r.chips         = chips;
    r.body          = cmdResult.stdoutText;
    r.errorBody     = cmdResult.stderrText;
#ifdef _WIN32
    r.bodyLang      = "powershell";
#else
    r.bodyLang      = "bash";
#endif
    r.presentedFiles = cmdResult.presentedFiles;

    return FinishAsyncToolResult(inv, r, m_cancelled || cmdResult.cancelled);
}

// ─── wait tool ───────────────────────────────────────────────────
//
// StartWaitTool runs at agent dispatch (after approval, signature
// recording, and the ToolCall trace event; before DispatchInvocation).
// HandleWaitComplete consumes the WaitExecutor's completion event.
//
// Budget policy: waits are exempt from the tool-step cap -- they
// consume wall-clock budget (m_waitSecondsUsed vs m_waitBudgetSeconds)
// instead of steps, because the step cap protects against runaway
// token burn and a wait burns none.  A budget-exceeded wait feeds an
// uncounted control message so the model can wrap up with the
// evidence it has; repeated retries of the identical denied wait are
// backstopped by the ordinary repeat guard.

bool AgentController::ParseWaitArgs(const std::string& args,
                                    int&               secondsOut,
                                    std::string&       reasonOut)
{
    secondsOut = 0;
    reasonOut.clear();

    // First whitespace-delimited token is the seconds; everything
    // after it (trimmed) is an optional human-readable reason.
    size_t start = args.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return false;
    size_t end = args.find_first_of(" \t\r\n", start);
    const std::string tok = (end == std::string::npos)
        ? args.substr(start) : args.substr(start, end - start);

    long v = 0;
    if (tok.empty()) return false;
    for (char c : tok) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
        if (v > 100000) break;   // fails the range check below
    }
    if (v < kMinWaitSecondsPerCall || v > kMaxWaitSecondsPerCall)
        return false;
    secondsOut = static_cast<int>(v);

    if (end != std::string::npos) {
        size_t rs = args.find_first_not_of(" \t\r\n", end);
        if (rs != std::string::npos) {
            size_t re = args.find_last_not_of(" \t\r\n");
            reasonOut = args.substr(rs, re - rs + 1);
        }
    }
    return true;
}

bool AgentController::StartWaitTool(const ToolInvocation& inv,
                                    const ToolContext&    ctx)
{
    auto makeWaitResult = [&]() {
        ToolInvocationResult r;
        r.toolTag       = tool_names::kWait;
        r.invocationRaw = inv.rawBlock;
        r.iconUtf8      = tool_approval::ToolIcon(inv.name);
        r.toolName      = tool_approval::ToolDisplayName(inv.name);
        r.commandEcho   = tool_approval::CommandEcho(inv);
        return r;
    };

    int seconds = 0;
    std::string reason;
    if (!ParseWaitArgs(inv.args, seconds, reason)) {
        // Shape-level validation normally catches this upstream; this
        // covers protocol paths that skip ValidateToolArgs.
        ResolveToolSignatureOutcome(inv, /*failed=*/true);
        ToolInvocationResult r = makeWaitResult();
        r.chips     = { "error" };
        r.errorBody =
            "wait args must be '<seconds> [reason]' with seconds " +
            std::to_string(kMinWaitSecondsPerCall) + "-" +
            std::to_string(kMaxWaitSecondsPerCall) + ".";
        FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
        return true;
    }

    // Per-turn budget.  Denials are uncounted control messages (the
    // recovery-message precedent), not tool work.
    const int remaining = m_waitBudgetSeconds - m_waitSecondsUsed;
    if (seconds > remaining) {
        ResolveToolSignatureOutcome(inv, /*failed=*/true);
        ToolInvocationResult r = makeWaitResult();
        r.chips     = { "blocked", "wait budget" };
        r.errorBody =
            "Wait budget exhausted for this turn (" +
            std::to_string(m_waitSecondsUsed) + "s used of " +
            std::to_string(m_waitBudgetSeconds) + "s; " +
            std::to_string(remaining > 0 ? remaining : 0) +
            "s remaining, " + std::to_string(seconds) +
            "s requested). Do not call wait again this turn. Report the "
            "current status of the monitored work from the evidence you "
            "already have, tell the user it is still in progress, and "
            "suggest they ask you to check again later.";
        FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
        return true;
    }

    if (!m_waitExec || !m_waitExec->Start(seconds, reason)) {
        ResolveToolSignatureOutcome(inv, /*failed=*/true);
        ToolInvocationResult r = MakeAsyncLaunchErrorResult(
            inv, "The wait timer is unavailable or already running.");
        FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
        return true;
    }

    // Budget is consumed at grant time: a cancelled wait ends the
    // loop anyway, so refunding the unused remainder buys nothing.
    m_waitSecondsUsed += seconds;

    m_awaitingAsyncResult    = true;
    m_pendingAsyncInvocation = inv;
    m_pendingAsyncContext    = ctx;
    EmitPendingToolBlock(inv, ctx);
    return true;
}

bool AgentController::HandleWaitComplete(const WaitResult& waitResult)
{
    if (!m_active || !m_awaitingAsyncResult) return false;

    // Defensive: only consume the event if THIS controller armed the
    // wait -- same mis-attribution guard as the other handlers.
    if (m_pendingAsyncInvocation.name != tool_names::kWait)
        return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    const bool cancelled = m_cancelled || waitResult.cancelled;

    std::vector<std::string> chips;
    if (cancelled) {
        chips.push_back("cancelled");
    } else {
        chips.push_back("waited");
    }
    {
        std::ostringstream ts;
        ts << std::fixed;
        ts.precision(waitResult.elapsedSec < 10.0 ? 2 : 0);
        ts << waitResult.elapsedSec << "s";
        chips.push_back(ts.str());
    }

    ToolInvocationResult r;
    r.toolTag       = tool_names::kWait;
    r.invocationRaw = inv.rawBlock;
    r.iconUtf8      = tool_approval::ToolIcon(inv.name);
    r.toolName      = tool_approval::ToolDisplayName(inv.name);
    r.commandEcho   = tool_approval::CommandEcho(inv);
    r.chips         = chips;
    {
        std::ostringstream body;
        body << "Waited " << waitResult.requestedSeconds << " seconds";
        if (!waitResult.reason.empty())
            body << " (" << waitResult.reason << ")";
        body << ".";
        if (!cancelled) {
            body << " Wait budget this turn: " << m_waitSecondsUsed
                 << "s used of " << m_waitBudgetSeconds
                 << "s. Run ONE status check now; if the work is still "
                    "in progress, you may wait again.";
        }
        r.body = body.str();
    }

    // Policy: a completed wait clears the loop-guard signature
    // window.  The guards catch state-free repetition -- re-asking
    // the same question expecting a different answer.  A wait
    // changes the one input that makes an identical re-check
    // legitimate: time.  Without this, wait -> poll -> wait -> poll
    // trips the cycle guard on the third poll and identical polls
    // trip the repeat guard, killing exactly the monitoring pattern
    // the tool exists for.  The per-call floor plus the wait budget
    // keep tiny spam waits from resetting the guards for free.
    if (!cancelled)
        m_recentToolSignatures.clear();

    return FinishAsyncToolResult(inv, r, cancelled,
                                 /*countTowardIterationCap=*/false);
}

// ─── persistent Python session completion (RLM step 2, S2) ────────
// Mirrors HandlePythonComplete's consume-or-decline contract, keyed
// on the py tool's own event/result type.  The card parts come from
// BuildPySessionCardParts — the single shared presentation — so the
// agent rendering can never drift from the slash rendering.
bool AgentController::HandlePySessionComplete(const PySessionResult& sessionResult)
{
    if (!m_active || !m_awaitingAsyncResult) return false;

    if (!IsAgentPySessionToolName(m_pendingAsyncInvocation.name))
        return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    ToolInvocationResult r;
    r.toolTag       = tool_names::kPy;
    r.invocationRaw = inv.rawBlock;
    r.iconUtf8      = tool_approval::ToolIcon(tool_names::kPy);
    r.toolName      = tool_approval::ToolDisplayName(tool_names::kPy);
    r.commandEcho   = sessionResult.commandEcho.empty()
                        ? std::string("/py")
                        : sessionResult.commandEcho;
    r.bodyLang.clear();
    BuildPySessionCardParts(sessionResult, r.body, r.errorBody, r.chips);

    return FinishAsyncToolResult(inv, r,
                                 m_cancelled || sessionResult.cancelled);
}

// ─── controlled Python helper completion ─────────────────────────
// Mirrors HandleCmdComplete, but for fixed Python helper tools.
bool AgentController::HandlePythonComplete(const PythonRunResult& pythonResult)
{
    if (!m_active || !m_awaitingAsyncResult) return false;

    if (!IsAgentPythonAsyncToolName(m_pendingAsyncInvocation.name))
        return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    std::vector<std::string> chips;
    if (pythonResult.cancelled) {
        chips.push_back("cancelled");
    } else if (pythonResult.timedOut) {
        chips.push_back("timed out");
    } else {
        std::ostringstream ec;
        ec << "exit " << pythonResult.exitCode;
        chips.push_back(ec.str());
    }
    {
        std::ostringstream ts;
        ts << std::fixed;
        ts.precision(pythonResult.elapsedSec < 10.0 ? 2 : 1);
        ts << pythonResult.elapsedSec << "s";
        chips.push_back(ts.str());
    }
    if (!pythonResult.pythonCommand.empty())
        chips.push_back(pythonResult.pythonCommand);
    if (pythonResult.truncated) chips.push_back("truncated");
    if (!pythonResult.connectionsPassed.empty()) {
        std::string keys = "keys: ";
        for (size_t i = 0; i < pythonResult.connectionsPassed.size(); ++i)
            keys += (i ? ", " : "") + pythonResult.connectionsPassed[i];
        chips.push_back(keys);
    }

    // Presentation comes from the spec's kPresentation row via the
    // router-backed tool_approval helpers.  This replaces the
    // 13-flag ternary ladder that hand-duplicated icon, display
    // name, and echo fallback per Python helper — the third copy of
    // that mapping in the codebase, and the one that drifted first.
    const bool isXlsxCreate = (inv.name == tool_names::kXlsxCreateWorkbook);
    const bool isRun        = (inv.name == tool_names::kPythonRunScript);
    const bool isInstall    = (inv.name == tool_names::kPythonInstallPackage);

    ToolInvocationResult r;
    r.toolTag       = inv.name;
    r.invocationRaw = inv.rawBlock;
    r.iconUtf8      = tool_approval::ToolIcon(inv.name);
    r.toolName      = tool_approval::ToolDisplayName(inv.name);
    // The helper's own echo wins; the fallback is the wire name,
    // which is exactly what the old per-tool fallback ladder spelled
    // out ("python_run_script", "csv_inspect", ...).
    r.commandEcho   = pythonResult.commandEcho.empty()
                        ? inv.name
                        : pythonResult.commandEcho;
    r.chips         = chips;
    r.body          = pythonResult.stdoutText;
    r.errorBody     = pythonResult.stderrText;
    r.bodyLang      = (isRun || isInstall) ? std::string() : std::string("json");
    r.presentedFiles = pythonResult.presentedFiles;
    if (isRun && pythonResult.exitCode == 0 && !pythonResult.cancelled && !pythonResult.timedOut) {
        ApplyArtifactPresentation(r);
    }
    ApplyMissingPythonPackageRecovery(r, pythonResult);
    ApplyPythonHttpBlockedHint(r, pythonResult);

    if (m_cancelled || pythonResult.cancelled) {
        return FinishAsyncToolResult(inv, r, true);
    }

    // If workbook creation failed after the fixed helper had a chance to
    // validate/repair the spec, stop the turn instead of feeding the same
    // failing tool result back into the model. Local models commonly retry
    // the identical bad JSON, which looks like a loop to the user.
    if (isXlsxCreate &&
        m_queuedInvocations.empty() &&
        pythonResult.exitCode != 0 &&
        !pythonResult.cancelled &&
        !pythonResult.timedOut) {
        EmitAndStoreTerminalToolResult(r, true);
        // ToolFailedStop, not Normal: the loop is stopping BECAUSE a
        // tool failed terminally.  The agent-trace JSONL records the
        // end reason verbatim, and labeling failure stops "normal"
        // silently skews any analysis run over the traces.
        EndLoop(AgentEndReason::ToolFailedStop,
                "I couldn't create the Excel workbook. Check the tool details above for the exact error.");
        return true;
    }

    // Artifact-producing create helpers are complete once the file card is
    // rendered. Do not feed a successful workbook creation back into the
    // model for another iteration, because smaller/local models may simply
    // repeat the same create call and generate duplicate files until the
    // loop guard stops them.
    //
    // Still end with a short deterministic completion message so the turn
    // feels finished even though we intentionally skip the model's final
    // prose pass.
    if (isXlsxCreate &&
        m_queuedInvocations.empty() &&
        pythonResult.exitCode == 0 &&
        !pythonResult.timedOut &&
        !pythonResult.presentedFiles.empty()) {
        EmitAndStoreTerminalToolResult(r, false);

        std::string workbookName = pythonResult.presentedFiles.front().displayName;

        std::string completionMessage;
        if (workbookName.empty()) {
            completionMessage = "I have created the Excel workbook.";
        } else {
            completionMessage = "I have created the " + workbookName + " Excel workbook.";
        }

        // Render the deterministic completion as a normal assistant reply,
        // not as a gray/italic system status line.  This keeps successful
        // xlsx_create_workbook turns visually consistent with CSV/write
        // completions while still avoiding another model pass that could
        // repeat the same create call.
        if (m_sink)
            m_sink->OnAgentEvent(AgentEvent::TurnComplete(completionMessage));

        EndLoop(AgentEndReason::Normal, "");
        return true;
    }

    return FinishAsyncToolResult(inv, r, false);
}


bool AgentController::HandleWebFetchComplete(const WebFetchResult& webResult)
{
    if (!m_active || !m_awaitingAsyncResult) return false;

    if (!IsAgentWebFetchAsyncToolName(m_pendingAsyncInvocation.name))
        return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    ToolInvocationResult r = MakeWebFetchToolResult(inv, webResult);

    return FinishAsyncToolResult(inv, r, m_cancelled || webResult.cancelled);
}

bool AgentController::HandleCmdError(const std::string& errorText)
{
    if (!m_active || !m_awaitingAsyncResult) return false;
    if (m_pendingAsyncInvocation.name != tool_names::kPowerShell) return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    // A launch failure is a FAILED outcome for the loop-guard records.
    // Otherwise launch-failed attempts stay marked as non-failed, a
    // later success of the same call cannot purge them, and a
    // legitimate retry after the fix can trip the exact-repeat guard
    // (run(launch-fail) ×2 → fix → run(ok) → run again blocked).
    ResolveToolSignatureOutcome(inv, /*failed=*/true);

    ToolInvocationResult r = MakeAsyncLaunchErrorResult(inv, errorText);
    FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
    return true;
}

bool AgentController::HandlePythonError(const std::string& errorText)
{
    if (!m_active || !m_awaitingAsyncResult) return false;
    if (!IsAgentPythonAsyncToolName(m_pendingAsyncInvocation.name)) return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    // See HandleCmdError — launch failures must be marked failed so a
    // later success of the same call purges them.
    ResolveToolSignatureOutcome(inv, /*failed=*/true);

    ToolInvocationResult r = MakeAsyncLaunchErrorResult(inv, errorText);
    FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
    return true;
}


bool AgentController::HandleWebFetchError(const std::string& errorText)
{
    if (!m_active || !m_awaitingAsyncResult) return false;
    if (!IsAgentWebFetchAsyncToolName(m_pendingAsyncInvocation.name)) return false;

    m_awaitingAsyncResult = false;
    ToolInvocation inv = m_pendingAsyncInvocation;
    m_pendingAsyncInvocation = ToolInvocation{};
    m_pendingAsyncContext = ToolContext{};

    // See HandleCmdError — launch failures must be marked failed so a
    // later success of the same call purges them.
    ResolveToolSignatureOutcome(inv, /*failed=*/true);

    ToolInvocationResult r = MakeAsyncLaunchErrorResult(inv, errorText);
    FeedResultAndIterate(r, /*countTowardIterationCap=*/false);
    return true;
}

bool AgentController::HandleAssistantError(const std::string& errorText)
{
    if (!m_active) return false;
    // Errors end the loop (after MyFrame's automatic transient retries,
    // see BeginTransientRetry).  Record WHY as an agent status card: it is
    // stored in history, so the saved/exported transcript no longer just
    // stops after a successful tool result, and a follow-up "continue"
    // gives the model the context that its last request failed.
    // Two internal callers pass fixed labels and own their messaging (the
    // repetition notice; the send-failure path, whose placeholder is removed
    // AFTER this call, so a stored card would sit in front of it).
    const bool frameOwnsMessage = errorText == "repetition loop" ||
                                  errorText == "Failed to start chat request";
    if (!m_cancelled && !frameOwnsMessage) {
        std::vector<std::string> chips = { "stopped", "model request failed" };
        // Errors often end in a period already; don't print "..".
        std::string reason = lb_transient_error::ShortForm(errorText, 300);
        while (!reason.empty() && (reason.back() == '.' || reason.back() == ' '))
            reason.pop_back();
        std::string msg = "The model request failed: " + reason + ".";
        if (m_transientRetries > 0)
            msg += " Automatic retries used: " +
                   std::to_string(m_transientRetries) + ".";
        msg += " No tool from the failed reply ran. Send `continue` to resume "
               "from the last completed step.";
        EmitAndStoreAgentStatusCard("Agent Status", chips, msg, true);
    }
    EndLoop(AgentEndReason::StreamError, "");  // card above carries the message
    return false;
}

bool AgentController::BeginTransientRetry(const std::string& errorText,
                                          int& attemptOut, int& delayMsOut)
{
    attemptOut = 0;
    delayMsOut = 0;
    if (!m_active || m_cancelled || m_awaitingAsyncResult || m_awaitingApproval)
        return false;
    if (!lb_transient_error::IsTransient(errorText)) return false;
    if (m_transientRetries >= lb_transient_error::kMaxRetries) return false;

    ++m_transientRetries;
    attemptOut = m_transientRetries;
    delayMsOut = lb_transient_error::RetryDelayMs(attemptOut);
    m_awaitingTransientRetry = true;
    ++m_transientRetryToken;

    if (m_appState) {
        if (auto* logger = m_appState->GetLogger())
            logger->warning("Agent: transient model error, retry " +
                            std::to_string(attemptOut) + " of " +
                            std::to_string(lb_transient_error::kMaxRetries) +
                            " in " + std::to_string(delayMsOut) + " ms: " +
                            lb_transient_error::ShortForm(errorText, 400));
    }
    return true;
}

void AgentController::ResumeAfterTransientRetry(unsigned long token)
{
    if (!m_active || !m_awaitingTransientRetry || token != m_transientRetryToken)
        return;
    m_awaitingTransientRetry = false;
    // The failed request left no assistant message behind (MyFrame removed
    // the empty placeholder), so the history still ends with the last tool
    // result or user message: ContinueLoop re-sends exactly that request.
    // It also honours a Stop pressed during the wait (m_cancelled).
    ContinueLoop();
}
