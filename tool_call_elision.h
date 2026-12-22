#pragma once
// ═══════════════════════════════════════════════════════════════════
//  tool_call_elision.h — shorten the arguments of OLD tool calls
// ═══════════════════════════════════════════════════════════════════
//
// In long agent chats most of the context is the model's own tool-call
// ARGUMENTS: 2-4 KB PowerShell scripts, file bodies for write_file, and
// so on.  Eliding only tool RESULTS leaves the request over budget even
// with every eligible result elided.
//
// ShortenToolCallArguments() returns a shorter, still-valid JSON
// object for one call's `function.arguments` string.
//
// Form (20261219).  Long values are MOVED OUT, not cut in place:
//
//   {"path":"game.html",
//    "_elided_by_llamaboss":{"content":"14233 bytes not shown (this
//        call already ran); full text: Vars\elided_<hash>.txt;
//        began: <!DOCTYPE html>..."}}
//
//   * short top-level values stay verbatim, in their original order;
//   * every top-level value whose text (or JSON, for arrays/objects) is
//     long is removed from its key and described under the one meta key
//     kElidedKey, appended last: size, spool file, and how it began;
//   * if the result is still large, or the input is not a JSON object,
//     it falls back to {"_elided_by_llamaboss":{"arguments":"..."}}.
//
// Why not cut in place (the 0.1.2x form, "<head>... [TRUNCATED: N more
// bytes of this old, already-executed tool call elided to fit
// context...]")?  Models imitate their own history.  A file body that
// visibly ends in a truncation marker teaches the model that a call
// body may end that way, and at 60-80k context local models began
// writing the marker into brand-new calls (with invented spool hashes)
// instead of the full body.  In the new form no argument value is ever
// a truncated body: the real key is simply absent, and the description
// lives under a key no tool accepts.
//
// The input is returned unchanged when it is already small or already
// shortened, so the operation is idempotent across builds.
//
// Spool + guard: models DO copy an old call to rerun it.  Two defences:
//   * every moved value is spooled (when a spool callback is supplied)
//     and the description names the file, so the full text is one read
//     away -- the same pattern as tool-result elision;
//   * ContainsArgElisionMarker() lets argument validation reject any new
//     tool call that carries the meta key OR the older in-place marker,
//     for every tool, before approval or execution (tool_invocation.cpp
//     / agent_controller.cpp).
//
// The rejection text (CopiedElisionRejection) deliberately never spells
// out either form: quoting it put one more copy of the pattern into
// context on every rejection.
//
// ShortenToolCallsArray() deep-copies a tool_calls array with every
// call's arguments shortened.  The source array is the one stored in
// ChatHistory::m_messages and must never be mutated — elision is a
// per-request projection only.
//
// Header-only, Poco::JSON only (no wx), so it compiles standalone in
// tool_call_elision_tests.cpp.

#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/ParseHandler.h>
#include <Poco/JSON/Parser.h>
#include <Poco/JSON/Stringifier.h>
#include <Poco/Dynamic/Var.h>

#include <cstddef>
#include <functional>
#include <sstream>
#include <string>
#include <typeinfo>
#include <vector>

namespace lb_toolcall_elision {

// Arguments at or under this many bytes are left alone: shortening
// them saves little and costs the model its exact record.
constexpr std::size_t kMinElideArgBytes = 600;
// Characters of each moved value shown as "began: ..." in its
// description.
constexpr std::size_t kKeepChars = 200;
// A top-level value is moved out when its text is longer than
// keepChars plus this much (otherwise moving it saves nothing).
constexpr std::size_t kMoveSlackBytes = 160;
// After moving values out, a result still over this size falls back
// to the single-key form.
constexpr std::size_t kMaxShortenedArgBytes = 1200;

// The one meta key of the shortened form.  No tool schema has it.
inline const char* ElidedKey() { return "_elided_by_llamaboss"; }

// Saves the full text of one moved value and returns the path the model
// should read (e.g. "Vars\elided_<hash>.txt"), or "" when spooling is
// unavailable.  Must be deterministic for identical input so the
// description stays byte-stable across builds.
using SpoolFn = std::function<std::string(const std::string& fullText)>;

// Fixed phrase of the OLDER in-place marker ("... [N more bytes of this
// old, already-executed tool call elided to fit context]" and the
// "[TRUNCATED: N more bytes ..." form).  No longer produced, still
// detected: chats saved by older builds were shown it, and models
// reproduce it from memory of those turns.
inline const char* ArgElisionSentinel()
{
    return "of this old, already-executed tool call elided to fit context";
}

namespace detail {

inline bool ContainsOldInPlaceMarker(const std::string& s)
{
    const std::string sentinel = ArgElisionSentinel();
    const std::string tail = " more bytes ";
    std::size_t at = s.find(sentinel);
    while (at != std::string::npos) {
        if (at >= tail.size() && s.compare(at - tail.size(), tail.size(), tail) == 0) {
            std::size_t d = at - tail.size();
            std::size_t digits = 0;
            while (d > 0 && s[d - 1] >= '0' && s[d - 1] <= '9') { --d; ++digits; }
            if (digits > 0) {
                const std::string t1 = "[", t2 = "[TRUNCATED: ";
                if ((d >= t2.size() && s.compare(d - t2.size(), t2.size(), t2) == 0) ||
                    (d >= t1.size() && s.compare(d - t1.size(), t1.size(), t1) == 0))
                    return true;
            }
        }
        at = s.find(sentinel, at + 1);
    }
    return false;
}

// True when `s` parses as a JSON object with the meta key at top level.
// Cheap prefilter first: most strings never contain the key name.
inline bool HasTopLevelElidedKey(const std::string& s)
{
    if (s.find(ElidedKey()) == std::string::npos) return false;
    try {
        Poco::JSON::Parser parser;
        const Poco::Dynamic::Var v = parser.parse(s);
        if (v.type() != typeid(Poco::JSON::Object::Ptr)) return false;
        return v.extract<Poco::JSON::Object::Ptr>()->has(ElidedKey());
    } catch (...) {
        return false;
    }
}

} // namespace detail

// True when `s` carries a shortened-history placeholder: the meta key at
// the top level of a JSON object, or the older in-place marker (the
// sentinel preceded by "[<digits> more bytes " or "[TRUNCATED: <digits>
// more bytes ").  The bare phrase or key name inside a value does not
// match, so the model can still grep for them (agents working on
// LlamaBoss itself do).
inline bool ContainsArgElisionMarker(const std::string& s)
{
    return detail::ContainsOldInPlaceMarker(s) || detail::HasTopLevelElidedKey(s);
}

// The spool path named by the first placeholder in `s`, or "".  Works on
// raw JSON too: the doubled backslash is collapsed.
inline std::string SpoolPathFromMarker(const std::string& s)
{
    const std::string key = "full text: ";
    std::size_t at = s.find(ArgElisionSentinel());
    if (at == std::string::npos) at = s.find(ElidedKey());
    if (at == std::string::npos) return {};
    std::size_t p = s.find(key, at);
    if (p == std::string::npos) return {};
    p += key.size();
    const std::size_t end = s.find_first_of("];\"", p);
    if (end == std::string::npos || end - p > 260) return {};
    std::string path = s.substr(p, end - p);
    std::string out;
    for (std::size_t i = 0; i < path.size(); ++i) {
        out += path[i];
        if (path[i] == '\\' && i + 1 < path.size() && path[i + 1] == '\\') ++i;
    }
    return out;
}

// Whether the spool file a placeholder names was found.  Unknown when
// the caller did not (or could not) look.
enum class SpoolState { Unknown, Exists, Missing };

// Model-facing rejection text for a call that carries a placeholder.
// Never quotes the placeholder itself (see header comment).
inline std::string CopiedElisionRejection(const std::string& args,
                                          SpoolState state = SpoolState::Unknown)
{
    const std::string spool = SpoolPathFromMarker(args);
    if (!spool.empty() && state == SpoolState::Missing) {
        // No such file: LlamaBoss never shortened this call.  The model
        // imitated the shortened form of earlier calls in its history.
        return "No tool was executed. This call contains the placeholder "
               "LlamaBoss uses only for OLD, already-executed calls in the "
               "shortened history, and the file it names (" + spool +
               ") does not exist, so nothing was copied from history: the "
               "placeholder was written into this new call. A tool call must "
               "carry its complete text. Send the call again with the whole "
               "file body or the whole command and nothing left out. To "
               "change part of an existing file, use edit rather than "
               "rewriting it; if you need text from earlier, read the file "
               "on disk first.";
    }
    std::string msg =
        "No tool was executed. This call was copied from an OLD, "
        "already-executed tool call that is shown shortened in the "
        "conversation history, so it is incomplete: running it would run "
        "or write only part of the original. ";
    if (!spool.empty())
        msg += "The full original text is saved at " + spool +
               ": read it, then send the call again with the complete text "
               "(edited as needed).";
    else
        msg += "Send the call again with the complete text, written out in "
               "full.";
    msg += " Shortened history entries are a record, not a template.";
    return msg;
}

// Largest prefix of `s` that is <= maxBytes and does not split a
// UTF-8 sequence.
inline std::size_t Utf8SafeCut(const std::string& s, std::size_t maxBytes)
{
    if (s.size() <= maxBytes) return s.size();
    std::size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    return cut;
}

namespace detail {

inline std::string Stringify(const Poco::Dynamic::Var& v)
{
    std::ostringstream oss;
    Poco::JSON::Stringifier::stringify(v, oss);
    return oss.str();
}

// "<N> bytes[ of JSON] not shown (this call already ran); full text:
// <spool>; began: <preview>..."  Plain ASCII apart from the preview.
inline std::string Describe(const std::string& full, bool isJson,
                            std::size_t previewChars, const SpoolFn& spool)
{
    std::string path;
    if (spool) {
        try { path = spool(full); } catch (...) { path.clear(); }
    }
    std::string d = std::to_string(full.size()) + (isJson ? " bytes of JSON" : " bytes") +
                    " not shown (this call already ran)";
    if (!path.empty()) d += "; full text: " + path;
    d += "; began: " + full.substr(0, Utf8SafeCut(full, previewChars)) + "...";
    return d;
}

inline std::string FallbackForm(const std::string& args, bool isJson,
                                std::size_t keepChars, const SpoolFn& spool)
{
    Poco::JSON::Object::Ptr inner = new Poco::JSON::Object;
    inner->set("arguments", Describe(args, isJson, keepChars, spool));
    Poco::JSON::Object::Ptr o = new Poco::JSON::Object;
    o->set(ElidedKey(), inner);
    return Stringify(o);
}

} // namespace detail

// See header comment.  Never throws; returns `args` unchanged when it
// is small, already shortened, or when shortening would not make it
// smaller.
inline std::string ShortenToolCallArguments(const std::string& args,
                                            std::size_t keepChars = kKeepChars,
                                            std::size_t minBytes  = kMinElideArgBytes,
                                            const SpoolFn& spool  = SpoolFn())
{
    if (args.size() <= minBytes) return args;
    if (ContainsArgElisionMarker(args)) return args;   // already shortened
    std::string out;
    bool isObject = false;
    try {
        Poco::JSON::Parser parser(new Poco::JSON::ParseHandler(true /*preserve order*/));
        const Poco::Dynamic::Var parsed = parser.parse(args);
        if (parsed.type() == typeid(Poco::JSON::Object::Ptr)) {
            isObject = true;
            const Poco::JSON::Object::Ptr in = parsed.extract<Poco::JSON::Object::Ptr>();
            Poco::JSON::Object::Ptr kept  = new Poco::JSON::Object(Poco::JSON_PRESERVE_KEY_ORDER);
            Poco::JSON::Object::Ptr moved = new Poco::JSON::Object(Poco::JSON_PRESERVE_KEY_ORDER);
            std::vector<std::string> names;
            in->getNames(names);   // insertion order (preserving parser)
            const std::size_t limit = keepChars + kMoveSlackBytes;
            for (const auto& k : names) {
                const Poco::Dynamic::Var v = in->get(k);
                if (!v.isEmpty() && v.isString()) {
                    const std::string text = v.convert<std::string>();
                    if (text.size() > limit) {
                        moved->set(k, detail::Describe(text, false, keepChars, spool));
                        continue;
                    }
                } else if (v.type() == typeid(Poco::JSON::Object::Ptr) ||
                           v.type() == typeid(Poco::JSON::Array::Ptr)) {
                    const std::string json = detail::Stringify(v);
                    if (json.size() > limit) {
                        moved->set(k, detail::Describe(json, true, keepChars, spool));
                        continue;
                    }
                }
                kept->set(k, v);
            }
            if (moved->size() > 0) {
                kept->set(ElidedKey(), moved);
                out = detail::Stringify(kept);
                if (out.size() > kMaxShortenedArgBytes) out.clear();
            }
        }
    } catch (...) {
        out.clear();
    }
    try {
        if (out.empty()) out = detail::FallbackForm(args, isObject, keepChars, spool);
    } catch (...) {
        return args;
    }
    return out.size() < args.size() ? out : args;
}

// Deep copy of `toolCalls` with every call's function.arguments run
// through ShortenToolCallArguments.  Returns nullptr when nothing got
// shorter (the caller keeps the original and its Responses sidecar).
// The input array and its objects are never modified.
inline Poco::JSON::Array::Ptr ShortenToolCallsArray(const Poco::JSON::Array::Ptr& toolCalls,
                                                    std::size_t keepChars = kKeepChars,
                                                    std::size_t minBytes  = kMinElideArgBytes,
                                                    const SpoolFn& spool  = SpoolFn())
{
    if (!toolCalls) return nullptr;
    bool changed = false;
    Poco::JSON::Array::Ptr out = new Poco::JSON::Array;
    try {
        for (std::size_t i = 0; i < toolCalls->size(); ++i) {
            const Poco::Dynamic::Var item = toolCalls->get(static_cast<unsigned>(i));
            Poco::JSON::Object::Ptr call;
            if (item.type() == typeid(Poco::JSON::Object::Ptr))
                call = item.extract<Poco::JSON::Object::Ptr>();
            Poco::JSON::Object::Ptr fn = call ? call->getObject("function") : nullptr;
            if (!fn || !fn->has("arguments") || fn->isNull("arguments") ||
                !fn->get("arguments").isString()) {
                out->add(item);
                continue;
            }
            const std::string args = fn->getValue<std::string>("arguments");
            const std::string shorter =
                ShortenToolCallArguments(args, keepChars, minBytes, spool);
            if (shorter == args) {
                out->add(item);
                continue;
            }
            // Shallow copies: setting a key on the copy never reaches
            // the stored objects.
            Poco::JSON::Object::Ptr fnCopy   = new Poco::JSON::Object(*fn);
            Poco::JSON::Object::Ptr callCopy = new Poco::JSON::Object(*call);
            fnCopy->set("arguments", shorter);
            callCopy->set("function", fnCopy);
            out->add(callCopy);
            changed = true;
        }
    } catch (...) {
        return nullptr;
    }
    return changed ? out : nullptr;
}

} // namespace lb_toolcall_elision
