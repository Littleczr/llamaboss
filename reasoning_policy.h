#pragma once

#include <algorithm>
#include <string>
#include <vector>

namespace lb_reasoning {

// Confirmed by the provider's unsupported_value response for this model.
// Keep the exception narrow: an OpenAI-style wire format alone does not
// tell us which reasoning levels another model or provider supports.
inline bool RequiresReasoning(const std::string& model, bool openAIStyle)
{
    return openAIStyle && model == "gpt-6-astra";
}

inline std::string OpenAIEffort(const std::string& model,
                                const std::string& requested)
{
    if (requested == "none" && RequiresReasoning(model, true))
        return "low";
    return requested;
}

// Effort values a Jinja chat template declares for its own
// reasoning_effort variable, read from the template's validation check:
//   {%- if reasoning_effort ... not in ('xhigh', 'high', 'low', 'off') -%}
// (Qwen4).  Accepts "in" or "not in" with a (...) or [...] list of quoted
// values.  Empty when the template never names reasoning_effort or has no
// such list -- then its vocabulary is unknown and no level is sent.
inline std::vector<std::string> ParseTemplateEffortLevels(const std::string& tmpl)
{
    std::vector<std::string> out;
    const std::string var = "reasoning_effort";
    size_t at = 0;
    while ((at = tmpl.find(var, at)) != std::string::npos) {
        at += var.size();
        // Look a short way ahead for " in (" / " in [" on the same expression.
        const size_t window = std::min(tmpl.size(), at + 80);
        size_t in = tmpl.find(" in ", at);
        if (in == std::string::npos || in >= window) continue;
        size_t open = in + 4;
        while (open < tmpl.size() && tmpl[open] == ' ') ++open;
        if (open >= tmpl.size() || (tmpl[open] != '(' && tmpl[open] != '[')) continue;
        const char close = tmpl[open] == '(' ? ')' : ']';
        const size_t end = tmpl.find(close, open);
        if (end == std::string::npos) continue;
        for (size_t i = open + 1; i < end; ++i) {
            const char q = tmpl[i];
            if (q != '\'' && q != '"') continue;
            const size_t qe = tmpl.find(q, i + 1);
            if (qe == std::string::npos || qe > end) break;
            const std::string v = tmpl.substr(i + 1, qe - i - 1);
            if (!v.empty() && std::find(out.begin(), out.end(), v) == out.end())
                out.push_back(v);
            i = qe;
        }
        if (!out.empty()) return out;
    }
    return out;
}

// The effort level to send a template that accepts |levels|, for a
// requested "low" | "medium" | "high" | "xhigh": the requested one when
// listed, else the nearest listed level above it, else below it.  Qwen4
// has no "medium", so Medium goes out as "high".  Empty when |levels| is
// empty (vocabulary unknown) or holds no effort level at all.
inline std::string PickTemplateEffort(const std::vector<std::string>& levels,
                                      const std::string& requested)
{
    if (levels.empty()) return std::string();
    static const char* const ladder[] = { "low", "medium", "high", "xhigh" };
    constexpr int n = 4;
    auto listed = [&](const char* v) {
        return std::find(levels.begin(), levels.end(), std::string(v)) != levels.end();
    };
    int at = -1;
    for (int i = 0; i < n; ++i)
        if (requested == ladder[i]) at = i;
    if (at < 0) return std::string();
    for (int i = at; i < n; ++i)
        if (listed(ladder[i])) return ladder[i];
    for (int i = at - 1; i >= 0; --i)
        if (listed(ladder[i])) return ladder[i];
    return std::string();
}

} // namespace lb_reasoning
