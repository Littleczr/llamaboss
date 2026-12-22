// tool_call_elision_tests.cpp
//
// Regression harness for tool_call_elision.h.  Poco::JSON only, no wx:
//   g++ -std=c++17 -I . tool_call_elision_tests.cpp -lPocoJSON -lPocoFoundation && ./a.out
// (Windows: link PocoJSON/PocoFoundation the same way the app does.)
//
// Pins: valid JSON out, key order kept, UTF-8-safe cuts, idempotence,
// small arguments untouched, the stored tool_calls array never mutated,
// and the Responses adapter contract behind "drop the sidecar":
//   * shortened arguments + the ORIGINAL sidecar -> the adapter throws
//     "does not match the executed tool call" (why the sidecar must go);
//   * shortened arguments + no sidecar -> legacy replay succeeds and
//     carries the shortened arguments.
// And the copy guard (models re-issue shortened calls verbatim, and
// invent the placeholder on new calls): moved values are spooled and the
// description names the file; ContainsArgElisionMarker matches the meta
// key and the older in-place markers, but not a grep for either; the
// rejection text never spells out a placeholder.
#include "tool_call_elision.h"
#include "openai_responses.h"

#include <iostream>
#include <string>

using namespace lb_toolcall_elision;
using Poco::JSON::Array;
using Poco::JSON::Object;

static int fails = 0, passes = 0;
static void check(bool ok, const std::string& what)
{
    if (ok) ++passes; else ++fails;
    std::cout << (ok ? "PASS " : "FAIL ") << what << "\n";
}

static Object::Ptr ParseObj(const std::string& s)
{
    Poco::JSON::Parser p(new Poco::JSON::ParseHandler(true));
    return p.parse(s).extract<Object::Ptr>();
}

static std::string JStr(const std::string& s)   // JSON string literal
{
    std::ostringstream o;
    Poco::JSON::Stringifier::stringify(Poco::Dynamic::Var(s), o);
    return o.str();
}

static std::string BigScript(std::size_t n)
{
    std::string s = "$ErrorActionPreference = 'Continue'\n";
    while (s.size() < n) s += "Get-ChildItem -LiteralPath \"C:\\Users\\cesar\\src\" -Recurse | Out-Null\n";
    return s;
}

static Array::Ptr MakeToolCalls(const std::string& id, const std::string& args)
{
    Array::Ptr calls = new Array;
    Object::Ptr fn = new Object;
    fn->set("name", std::string("run_command"));
    fn->set("arguments", args);
    Object::Ptr call = new Object;
    call->set("id", id);
    call->set("type", std::string("function"));
    call->set("function", fn);
    calls->add(call);
    return calls;
}

static std::string Desc(const Object::Ptr& o, const std::string& key)
{
    if (!o || !o->has(ElidedKey())) return {};
    Object::Ptr m = o->getObject(ElidedKey());
    return (m && m->has(key)) ? m->getValue<std::string>(key) : std::string();
}

static bool NoPlaceholderText(const std::string& why)
{
    return why.find("TRUNCATED") == std::string::npos &&
           why.find("elided to fit context") == std::string::npos &&
           why.find(ElidedKey()) == std::string::npos &&
           why.find("more bytes") == std::string::npos;
}

int main()
{
    // 1. Small arguments are returned byte-identical.
    {
        const std::string small = "{\"command\":\"Get-Location\"}";
        check(ShortenToolCallArguments(small) == small, "small args unchanged");
    }

    // 2. Large script: valid JSON, short keys kept in order, long value
    //    moved under the meta key (appended last), real key absent.
    {
        const std::string script = BigScript(3000);
        const std::string args = "{\"command\":" + JStr(script) +
                                 ",\"cwd\":\"C:\\\\work\",\"timeout_ms\":120000}";
        const std::string out = ShortenToolCallArguments(args);
        check(out.size() < 600, "3 KB script shrinks below 600 bytes (" + std::to_string(out.size()) + ")");
        Object::Ptr o;
        try { o = ParseObj(out); } catch (...) {}
        check(o != nullptr, "shortened args are valid JSON");
        if (o) {
            std::vector<std::string> names; o->getNames(names);
            check(names.size() == 3 && names[0] == "cwd" && names[1] == "timeout_ms" &&
                  names[2] == ElidedKey(), "short keys in order, meta key last");
            check(!o->has("command"), "long value removed from its own key (no truncated body)");
            const std::string d = Desc(o, "command");
            check(d.compare(0, std::to_string(script.size()).size() + 6,
                            std::to_string(script.size()) + " bytes") == 0, "description starts with size");
            check(d.find("not shown (this call already ran)") != std::string::npos, "description says it already ran");
            check(d.find("began: " + script.substr(0, 40)) != std::string::npos, "description shows how it began");
            check(o->getValue<std::string>("cwd") == "C:\\work", "short value untouched");
            check(o->getValue<int>("timeout_ms") == 120000, "number untouched");
            check(out.find("TRUNCATED") == std::string::npos &&
                  out.find(ArgElisionSentinel()) == std::string::npos, "old in-place marker no longer produced");
        }
        // 3. Idempotent: shortening again changes nothing.
        check(ShortenToolCallArguments(out) == out, "idempotent");
        check(ContainsArgElisionMarker(out), "guard matches the shortened form");
    }

    // 4. UTF-8: the preview never cuts inside a multibyte sequence.
    {
        std::string s;
        while (s.size() < 2000) s += "\xC3\xA9\xE2\x82\xAC";   // é €
        for (std::size_t keep = 195; keep <= 205; ++keep) {
            const std::string out = ShortenToolCallArguments("{\"content\":" + JStr(s) + "}", keep);
            Object::Ptr o;
            try { o = ParseObj(out); } catch (...) {}
            const std::string d = Desc(o, "content");
            const std::size_t b = d.find("began: ");
            bool ok = b != std::string::npos && d.size() >= 3 &&
                      d.compare(d.size() - 3, 3, "...") == 0;
            if (ok) {
                const std::string v = d.substr(b + 7, d.size() - 3 - (b + 7));
                ok = v.size() <= keep && s.compare(0, v.size(), v) == 0;
                for (std::size_t i = 0; ok && i < v.size(); ) {
                    unsigned char c = (unsigned char)v[i];
                    std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 0;
                    ok = len && i + len <= v.size(); i += len ? len : 1;
                }
            }
            if (!ok) { check(false, "utf8 preview at keep=" + std::to_string(keep)); goto utf8done; }
        }
        check(true, "utf8 previews land on sequence boundaries (keep 195..205)");
    }
utf8done:

    // 5. Long arrays/objects move out whole as JSON; short siblings stay.
    {
        const std::string big = BigScript(1500);
        const std::string args = "{\"edits\":[{\"path\":\"a.cpp\",\"new_text\":" + JStr(big) +
                                 "}],\"dry_run\":false}";
        const std::string out = ShortenToolCallArguments(args);
        Object::Ptr o; try { o = ParseObj(out); } catch (...) {}
        const std::string d = Desc(o, "edits");
        check(o && !o->has("edits") && o->getValue<bool>("dry_run") == false &&
              d.find("bytes of JSON not shown") != std::string::npos &&
              d.find("began: [{\"path\":\"a.cpp\"") != std::string::npos,
              "nested value moved as JSON, its preview names the path");
    }

    // 6. Many small values in one long array: moved as one JSON value.
    {
        std::string args = "{\"paths\":[";
        for (int i = 0; i < 200; ++i) args += (i ? "," : "") + JStr("C:\\dir\\file_" + std::to_string(i) + ".txt");
        args += "]}";
        const std::string out = ShortenToolCallArguments(args);
        Object::Ptr o; try { o = ParseObj(out); } catch (...) {}
        check(o && !o->has("paths") && !Desc(o, "paths").empty() && out.size() < 600,
              "long array of small values moved out");
    }

    // 6b. Many medium values: still over the cap after moving -> fallback.
    {
        std::string args = "{";
        for (int i = 0; i < 12; ++i)
            args += (i ? "," : "") + JStr("k" + std::to_string(i)) + ":" + JStr(BigScript(350));
        args += "}";
        const std::string out = ShortenToolCallArguments(args);
        Object::Ptr o; try { o = ParseObj(out); } catch (...) {}
        std::vector<std::string> names; if (o) o->getNames(names);
        check(o && names.size() == 1 && Desc(o, "arguments").find("bytes of JSON") != std::string::npos &&
              out.size() < 600, "over-cap object falls back to single meta key");
    }

    // 7. Non-JSON arguments: fallback, valid JSON.
    {
        const std::string raw = "not json " + BigScript(1000);
        const std::string out = ShortenToolCallArguments(raw);
        Object::Ptr o; try { o = ParseObj(out); } catch (...) {}
        check(o && Desc(o, "arguments").find("began: not json ") != std::string::npos,
              "non-JSON args fallback");
    }

    // 8. Array copy: stored array untouched; nullptr when nothing changes.
    {
        const std::string args = "{\"command\":" + JStr(BigScript(3000)) + "}";
        Array::Ptr stored = MakeToolCalls("call_1", args);
        Array::Ptr shorter = ShortenToolCallsArray(stored);
        check(shorter != nullptr, "array copy produced");
        check(stored->getObject(0)->getObject("function")->getValue<std::string>("arguments") == args,
              "stored tool_calls not mutated");
        check(shorter && shorter->getObject(0)->getValue<std::string>("id") == "call_1" &&
              shorter->getObject(0)->getObject("function")->getValue<std::string>("name") == "run_command",
              "copy keeps id and name");
        check(ShortenToolCallsArray(MakeToolCalls("c", "{\"command\":\"pwd\"}")) == nullptr,
              "nullptr when nothing to shorten");
    }

    // 9. Responses adapter contract.
    {
        const std::string args = "{\"command\":" + JStr(BigScript(3000)) + "}";
        Array::Ptr stored = MakeToolCalls("call_9", args);
        Array::Ptr shorter = ShortenToolCallsArray(stored);

        // Saved Responses output exactly as the model emitted it.
        Array::Ptr sidecar = new Array;
        Object::Ptr reasoning = new Object;
        reasoning->set("type", std::string("reasoning"));
        reasoning->set("id", std::string("rs_1"));
        reasoning->set("encrypted_content", std::string("opaque"));
        sidecar->add(reasoning);
        Object::Ptr fc = new Object;
        fc->set("type", std::string("function_call"));
        fc->set("id", std::string("fc_1"));
        fc->set("call_id", std::string("call_9"));
        fc->set("name", std::string("run_command"));
        fc->set("arguments", args);
        sidecar->add(fc);

        auto buildWith = [&](bool keepSidecar) -> std::string {
            Object::Ptr root = new Object;
            root->set("model", std::string("gpt-6-luna"));
            root->set("stream", true);
            Array::Ptr msgs = new Array;
            Object::Ptr u = new Object; u->set("role", std::string("user")); u->set("content", std::string("go"));
            msgs->add(u);
            Object::Ptr a = new Object;
            a->set("role", std::string("assistant"));
            a->set("tool_calls", shorter);
            if (keepSidecar) a->set(lb_responses::kOutputSidecarKey(), sidecar);
            msgs->add(a);
            Object::Ptr t = new Object;
            t->set("role", std::string("tool"));
            t->set("tool_call_id", std::string("call_9"));
            t->set("content", std::string("[tool: run_command]\n> ...\n\n[output]\n(no output)\n"));
            msgs->add(t);
            root->set("messages", msgs);
            return lb_responses::Stringify(root);
        };

        bool threw = false;
        try { lb_responses::BuildChatRequest(buildWith(true)); }
        catch (const std::exception& e) {
            threw = std::string(e.what()).find("does not match") != std::string::npos;
        }
        check(threw, "shortened args + original sidecar is rejected (sidecar must be dropped)");

        std::string req; bool ok = true;
        try { req = lb_responses::BuildChatRequest(buildWith(false)); }
        catch (const std::exception& e) { ok = false; std::cout << "  threw: " << e.what() << "\n"; }
        check(ok && req.find("\"function_call\"") != std::string::npos &&
              req.find("\"call_9\"") != std::string::npos &&
              req.find(ElidedKey()) != std::string::npos &&
              req.find("\"reasoning\"") == std::string::npos,
              "shortened args + no sidecar replays via legacy path");
    }

    // 10. Spool callback: description names the file; full text intact.
    {
        const std::string script = BigScript(3000);
        std::string spooled;
        SpoolFn spool = [&](const std::string& full) { spooled = full; return std::string("Vars\\elided_00ff.txt"); };
        const std::string out = ShortenToolCallArguments("{\"command\":" + JStr(script) + "}",
                                                         kKeepChars, kMinElideArgBytes, spool);
        Object::Ptr o; try { o = ParseObj(out); } catch (...) {}
        const std::string d = Desc(o, "command");
        check(spooled == script, "spool receives the exact full value");
        check(d.find("full text: Vars\\elided_00ff.txt; began: ") != std::string::npos, "description names the spool file");
        check(ContainsArgElisionMarker(out), "guard matches raw JSON shortened form");
        check(SpoolPathFromMarker(out) == "Vars\\elided_00ff.txt", "spool path from raw JSON (backslash collapsed)");
        const std::string why = CopiedElisionRejection(out, SpoolState::Exists);
        check(why.find("No tool was executed") == 0 && why.find("Vars\\elided_00ff.txt") != std::string::npos,
              "rejection names the spool file");
        check(NoPlaceholderText(why), "copied-call rejection never spells out the placeholder");
        check(ShortenToolCallArguments(out, kKeepChars, kMinElideArgBytes, spool) == out, "spooled form idempotent");
        // A throwing spool degrades to a description without a path.
        SpoolFn bad = [](const std::string&) -> std::string { throw std::runtime_error("disk"); };
        const std::string out2 = ShortenToolCallArguments("{\"command\":" + JStr(script) + "}",
                                                          kKeepChars, kMinElideArgBytes, bad);
        check(out2.find("full text") == std::string::npos && ContainsArgElisionMarker(out2), "throwing spool -> no path");
    }

    // 11. Older in-place markers are still caught (chats from earlier
    //     builds, and models reproducing them).
    {
        const std::string copied =
            "$ErrorActionPreference='Continue'; $ms='C:\\Program Files\\Microsoft Visual Studio\\18\\Communit"
            "... [1306 more bytes of this old, already-executed tool call elided to fit context]";
        check(ContainsArgElisionMarker(copied), "guard matches first-shipped marker (live transcript)");
        const std::string why = CopiedElisionRejection(copied);
        check(why.find("complete text, written out in full") != std::string::npos,
              "rejection without spool path asks for full rewrite");
        check(NoPlaceholderText(why), "no-path rejection never spells out the placeholder");

        const std::string truncForm =
            "{\"path\":\"a.html\",\"content\":\"<html>... [TRUNCATED: 9000 more bytes "
            "of this old, already-executed tool call elided to fit context. Not runnable as shown; "
            "full text: Vars\\\\elided_e7945b185a8b1364.txt]\"}";
        check(ContainsArgElisionMarker(truncForm), "guard matches TRUNCATED form");
        check(SpoolPathFromMarker(truncForm) == "Vars\\elided_e7945b185a8b1364.txt", "spool path from TRUNCATED form");
    }

    // 11b. Invented placeholder on a NEW call (the reported loop): the
    //      named file is missing -> rejection says so, without quoting it.
    {
        const std::string invented =
            "{\"path\":\"game.html\",\"" + std::string(ElidedKey()) +
            "\":{\"content\":\"9000 bytes not shown (this call already ran); full text: "
            "Vars\\\\elided_deadbeef00000000.txt; began: <html>...\"}}";
        check(ContainsArgElisionMarker(invented), "guard matches invented meta key");
        check(SpoolPathFromMarker(invented) == "Vars\\elided_deadbeef00000000.txt", "spool path from meta key");
        const std::string why = CopiedElisionRejection(invented, SpoolState::Missing);
        check(why.find("does not exist") != std::string::npos &&
              why.find("Vars\\elided_deadbeef00000000.txt") != std::string::npos &&
              why.find("use edit") != std::string::npos, "missing-file rejection names file and points to edit");
        check(NoPlaceholderText(why), "missing-file rejection never spells out the placeholder");
    }

    // 12. No false positives on legitimate work about the placeholders.
    {
        check(!ContainsArgElisionMarker("{\"pattern\":\"already-executed tool call elided to fit context\"}"),
              "grep for the phrase is allowed");
        check(!ContainsArgElisionMarker("of this old, already-executed tool call elided to fit context"),
              "bare sentinel is allowed");
        check(!ContainsArgElisionMarker("[more bytes of this old, already-executed tool call elided to fit context]"),
              "no digits -> allowed");
        check(!ContainsArgElisionMarker("{\"pattern\":\"_elided_by_llamaboss\",\"path\":\"src\"}"),
              "grep for the key name is allowed");
        check(!ContainsArgElisionMarker("{\"pattern\":\"\\\"_elided_by_llamaboss\\\":\",\"path\":\"src\"}"),
              "grep for the quoted key is allowed");
        check(!ContainsArgElisionMarker("@context=2\n\"_elided_by_llamaboss\":\nsrc"),
              "projected (non-JSON) grep args allowed");
        check(!ContainsArgElisionMarker("{\"edits\":[{\"_elided_by_llamaboss\":1}]}"),
              "nested key is not the top-level placeholder");
        check(!ContainsArgElisionMarker("Get-ChildItem C:\\src -Recurse"), "ordinary command allowed");
    }

    std::cout << "\n" << passes << "/" << (passes + fails) << " passed\n";
    return fails ? 1 : 0;
}
