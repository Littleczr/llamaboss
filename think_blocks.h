// think_blocks.h
//
// Prior-turn reasoning on the wire: the stripper the request builder
// applies to every stored assistant message, and a length-only twin the
// context meter uses to count what that stripper leaves.
//
// Moved out of chat_history.cpp unchanged so the meter's estimate
// (ChatHistory::EstimateHistoryBytes) and the wire builder can never
// disagree on what reasoning costs, and so both are testable without
// Poco or wx (context_stats_tests.cpp).
//
// Pure std only.

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>

namespace lb_think {

// ─── Reasoning stripping ─────────────────────────────────────────
//
// Model thinking is display/storage-only: it renders once in the
// collapsed block and persists in the conversation file, but it is
// never resent on the wire.  Resending burns context (the meter
// reclaims it automatically since counting happens on the stripped
// wire copy) and deviates from what reasoning-model templates
// expect — llama-server's own webui and the DeepSeek/OpenAI APIs
// all drop prior-turn reasoning.
//
// Handles multiple blocks per message and an unterminated open tag
// (a turn cancelled mid-thinking stores "<think>partial…" with no
// close — dropped to end of content).  When anything was stripped,
// leading whitespace left behind by the "</think>\n" separator is
// trimmed so the wire content starts at the first visible byte.
inline std::string StripThinkBlocks(const std::string& content)
{
    static const std::string kOpen  = "<think>";
    static const std::string kClose = "</think>";

    std::string out = content;
    for (;;) {
        const size_t open = out.find(kOpen);
        if (open == std::string::npos) break;

        const size_t close = out.find(kClose, open + kOpen.size());
        if (close == std::string::npos) {
            out.erase(open);          // unterminated — drop to end
            break;
        }
        out.erase(open, close + kClose.size() - open);
    }

    // Orphan closer: reasoning that streamed as ordinary content (seen
    // with Qwen3.8 when its thinking quoted a literal "<tool_call>" tag)
    // arrives with no opening <think> but still ends in "</think>".  The
    // pair loop above cannot see it, so the whole leaked block -- 10 KB
    // in the observed case -- rode along on every later request.  Drop
    // everything up to the last stray closer, unless that closer is
    // quoted material: inside a ``` fence or wrapped in backticks/quotes
    // (code or prose ABOUT think tags must survive).
    {
        const size_t stray = out.rfind(kClose);
        if (stray != std::string::npos) {
            size_t fences = 0;
            for (size_t f = out.find("```"); f != std::string::npos && f < stray;
                 f = out.find("```", f + 3))
                ++fences;
            const char before = stray > 0 ? out[stray - 1] : '\n';
            const size_t afterPos = stray + kClose.size();
            const char after = afterPos < out.size() ? out[afterPos] : '\n';
            auto isQuote = [](char c) { return c == '`' || c == '"' || c == '\''; };
            if (fences % 2 == 0 && !isQuote(before) && !isQuote(after))
                out.erase(0, afterPos);
        }
    }

    if (out.size() != content.size()) {
        const size_t first = out.find_first_not_of(" \t\r\n");
        out.erase(0, first == std::string::npos ? out.size() : first);
    }
    return out;
}

// Size of StripThinkBlocks(content), without building the stripped
// string in the cases that matter: no tags at all, and any number of
// well-formed <think>...</think> blocks or a trailing unterminated one,
// followed by the leading-whitespace trim.  The rare shapes whose result
// depends on text the strip itself splices together (a tag formed
// across a removed block, or a leftover "</think>" that the orphan-
// closer rule has to judge) fall back to the real stripper, so the
// answer always equals StripThinkBlocks(content).size().
//
// The meter calls this for every assistant message on each history
// revision while it has no exact count, including while a reply
// streams, so the common path is a few find() calls and no allocation.
inline size_t ThinkStrippedSize(const std::string& content)
{
    static const std::string kOpen  = "<think>";
    static const std::string kClose = "</think>";
    const size_t n = content.size();
    if (content.find('<') == std::string::npos) return n;

    // Kept ranges of `content`, in order.  Mirrors the pair loop above:
    // each pass removes [open, close + kClose.size()) or, with no close,
    // everything from open on.
    size_t kept = 0;          // bytes kept so far
    size_t leadingWs = 0;     // whitespace at the start of the kept text
    bool   sawText = false;   // a non-whitespace byte has been kept
    bool   stripped = false;
    std::string tail;         // last kOpen.size() kept bytes (join check)

    auto keep = [&](size_t a, size_t b) -> bool {   // false: fall back
        if (b <= a) return true;
        // A "</think>" left in kept text is the orphan-closer rule's
        // business (fences, quotes); let the real stripper decide.
        const size_t c = content.find(kClose, a);
        if (c != std::string::npos && c + kClose.size() <= b) return false;
        // A tag spliced together across a removed block would be found
        // by the real stripper's next search; ours cannot see it.
        if (!tail.empty()) {
            const std::string join =
                tail + content.substr(a, std::min(kClose.size(), b - a));
            const size_t o = join.find(kOpen);
            const size_t k = join.find(kClose);
            if ((o != std::string::npos && o < tail.size()) ||
                (k != std::string::npos && k < tail.size()))
                return false;
        }
        if (!sawText) {
            const size_t f = content.find_first_not_of(" \t\r\n", a);
            if (f == std::string::npos || f >= b) {
                leadingWs += b - a;
            } else {
                leadingWs += f - a;
                sawText = true;
            }
        }
        kept += b - a;
        const size_t want = kClose.size();
        if (b - a >= want) tail = content.substr(b - want, want);
        else {
            tail += content.substr(a, b - a);
            if (tail.size() > want) tail.erase(0, tail.size() - want);
        }
        return true;
    };

    size_t pos = 0;
    for (;;) {
        const size_t open = content.find(kOpen, pos);
        if (open == std::string::npos) {
            if (!keep(pos, n)) return StripThinkBlocks(content).size();
            break;
        }
        if (!keep(pos, open)) return StripThinkBlocks(content).size();
        stripped = true;
        const size_t close = content.find(kClose, open + kOpen.size());
        if (close == std::string::npos) break;          // unterminated: drop to end
        pos = close + kClose.size();
    }
    if (!stripped) return n;   // no pair and no stray closer (keep() checked)
    return kept - leadingWs;
}

} // namespace lb_think
