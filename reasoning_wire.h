// reasoning_wire.h
//
// Reads back the reasoning control a FINAL request body actually carries
// (after the Responses conversion), so the turn log can show what was
// sent instead of what the UI thought it asked for.
//
//   DescribeSentReasoning(body) ->
//     "reasoning_effort=xhigh"    OpenAI-style Chat Completions field
//     "reasoning.effort=high"     OpenRouter-style object, or Responses API
//     "reasoning.enabled=false"   OpenRouter on/off form
//     "enable_thinking=true"      chat_template_kwargs (local / template lanes)
//     "template.reasoning_effort=xhigh"
//                                 chat_template_kwargs with an effort level
//                                 (local models whose template declares one)
//     "default"                   no reasoning control: the server or
//                                 provider default applies (thinking Auto
//                                 with no model default)
//     ""                          body could not be read
//
// Only top-level request fields count; text that merely mentions these
// words inside a message never matches.  Header-only; Poco JSON.

#pragma once

#include <string>

#include <Poco/JSON/Parser.h>
#include <Poco/JSON/Object.h>

namespace lb_reasoning {

inline std::string DescribeSentReasoning(const std::string& body)
{
    // Cheap exit for the common Auto case: none of the field names occur
    // anywhere in the bytes, so no top-level field can carry them.
    if (body.find("reasoning") == std::string::npos &&
        body.find("enable_thinking") == std::string::npos)
        return "default";

    Poco::JSON::Object::Ptr root;
    try {
        Poco::JSON::Parser parser;
        root = parser.parse(body).extract<Poco::JSON::Object::Ptr>();
    } catch (...) {
        return std::string();
    }
    if (!root) return std::string();

    auto scalarText = [](const Poco::Dynamic::Var& v) -> std::string {
        try {
            if (v.isEmpty()) return "null";
            if (v.isBoolean()) return v.convert<bool>() ? "true" : "false";
            return v.convert<std::string>();
        } catch (...) {
            return "?";
        }
    };

    try {
        if (root->has("reasoning_effort") && !root->isNull("reasoning_effort"))
            return "reasoning_effort=" + scalarText(root->get("reasoning_effort"));

        if (root->has("reasoning")) {
            Poco::JSON::Object::Ptr r = root->getObject("reasoning");
            if (r) {
                if (r->has("effort") && !r->isNull("effort"))
                    return "reasoning.effort=" + scalarText(r->get("effort"));
                if (r->has("enabled") && !r->isNull("enabled"))
                    return "reasoning.enabled=" + scalarText(r->get("enabled"));
                if (r->has("max_tokens") && !r->isNull("max_tokens"))
                    return "reasoning.max_tokens=" + scalarText(r->get("max_tokens"));
            }
        }

        if (root->has("chat_template_kwargs")) {
            Poco::JSON::Object::Ptr k = root->getObject("chat_template_kwargs");
            if (k && k->has("reasoning_effort") && !k->isNull("reasoning_effort"))
                return "template.reasoning_effort=" + scalarText(k->get("reasoning_effort"));
            if (k && k->has("enable_thinking") && !k->isNull("enable_thinking"))
                return "enable_thinking=" + scalarText(k->get("enable_thinking"));
        }
    } catch (...) {
        return std::string();
    }
    return "default";
}

// The effort level inside a DescribeSentReasoning label ("xhigh" from
// "reasoning.effort=xhigh"), or "" for the on/off and default forms.
inline std::string SentEffortLevel(const std::string& described)
{
    static const char* const prefixes[] = { "reasoning_effort=", "reasoning.effort=",
                                            "template.reasoning_effort=" };
    for (const char* p : prefixes) {
        const std::string pre(p);
        if (described.compare(0, pre.size(), pre) == 0)
            return described.substr(pre.size());
    }
    return std::string();
}

} // namespace lb_reasoning
