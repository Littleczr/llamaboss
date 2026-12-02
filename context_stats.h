// context_stats.h
//
// Data behind the context details panel (the "HUD" opened by clicking the
// ctx meter in the top bar):
//
//   * RequestBreakdown -- byte sizes of each part of the most recent wire
//     request, recorded by ChatHistory::BuildChatRequestJson.
//   * ParseLastCalibrationRow -- reads the same breakdown back from the
//     chat's ctx_calibration.tsv, so a reopened chat shows what filled its
//     last request before a new one is sent.
//   * HudInputs / HudModel / BuildContextHudModel -- turns the breakdown,
//     the meter numbers and the TurnStats history into rows of text that
//     ContextHud (context_hud.h) draws and "Copy" puts on the clipboard.
//
// Pure data + formatting, no wx / Poco, so it is unit-testable anywhere.

#pragma once

#include "turn_stats.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

// Byte sizes of the parts of one built request.  Content bytes only (the
// text the model reads); JSON syntax and base64 image data are counted
// separately so they don't distort the per-section token estimates.
struct RequestBreakdown
{
    size_t totalBytes      = 0;  // whole wire body
    size_t systemBytes     = 0;  // system prompt(s), incl. XML tool catalog when not native
    size_t toolsBytes      = 0;  // native "tools" array (function definitions)
    size_t userBytes       = 0;  // user messages (not tool results)
    size_t assistantBytes  = 0;  // assistant replies, incl. native tool_calls
    size_t toolResultBytes = 0;  // tool results fed back to the model
    size_t imageBytes      = 0;  // base64 image data URLs on the wire
    size_t replayBytes     = 0;  // OpenAI Responses: encrypted reasoning items replayed
                                 // from earlier tool turns (not in TextBytes)
    int    imageCount      = 0;
    bool   imageCountKnown = true;  // false: read back from a log that kept image
                                    // bytes but not how many images there were
    int    messageCount    = 0;  // wire messages, system included
    int    elidedCount     = 0;  // tool-result bodies trimmed by the budget pass
    int    argsElidedCount = 0;  // old tool-call arguments shortened (native protocol)
    uint32_t prefixHash    = 0;  // FNV-1a of leading system prompt + tools array
                                 // (cache-prefix fingerprint; 0 = not computed)
    bool   cacheControl    = false;  // Anthropic cache_control was sent
    // ChatHistory::EstimateHistoryBytes() of the stored history this
    // request was built from (0 = not recorded: an older log).  The
    // meter's reopened-chat estimate is this request's exact prompt
    // count plus whatever that same measure says was added since, so
    // anything the measure gets wrong about the history cancels out.
    size_t historyBytes    = 0;
    std::string model;               // model the request was built for

    size_t TextBytes() const
    {
        return systemBytes + toolsBytes + userBytes + assistantBytes + toolResultBytes;
    }
    // Bytes the stored-history estimate cannot see: they are added at
    // build time (system prompt, tool catalog) or live in a sidecar
    // (reasoning replay).  The meter's fallback adds them back.
    size_t FixedOverheadBytes() const { return systemBytes + toolsBytes + replayBytes; }
    bool empty() const { return totalBytes == 0; }
};

// ── Panel content model ─────────────────────────────────────────────

struct HudRow
{
    enum Tone { Normal, Muted, Warn, Danger, Good };
    std::string label;
    std::string value;
    int         swatch = -1;    // HudSegment slot drawn before the label, -1 = none
    Tone        tone = Normal;
};

// One piece of a section's stacked bar.  `slot` names WHAT it is, not its
// rank, so a part keeps its colour when others appear or vanish.
struct HudSegment
{
    enum Slot { System, Tools, User, Assistant, ToolResults, Replay, Images,
                Latest, Draft };
    int    slot = System;
    double frac = 0;            // 0..1 share of the bar
};

struct HudSection
{
    std::string title;
    std::string rightText;      // shown right-aligned on the title line
    double      headerBar = -1; // full-width occupancy bar under the title
    HudRow::Tone headerTone = HudRow::Normal;
    std::vector<HudRow> rows;
    double headerMarker = -1;  // Optional threshold tick; presentation only
    std::vector<HudSegment> segments;  // full-width stacked bar under the title
};

struct HudModel
{
    std::vector<HudSection> sections;
    std::string plainText;      // same content, for the clipboard
};

struct HudInputs
{
    // Meter (next request occupancy)
    long long ctxUsed    = 0;
    long long ctxWindow  = 0;
    bool      ctxExact   = false;   // ctxUsed as a whole is a server count
    bool      ctxBaseExact = false; // the history part is (draft rides on top)
    long long draftTokens = 0;
    double    elisionFraction = 0.75;
    bool      wouldElide = false;       // no exact report yet and the estimate says the
                                        // next build will trim (the meter's "elided")

    // Last built request
    RequestBreakdown request;
    long long requestPromptTokens = -1;   // exact prompt tokens for that request, -1 unknown
    bool      requestFromLog = false;     // read back from the chat's log (chat reopened)
    double    textBytesPerToken = 0;      // measured on an earlier image-free request of the
                                          // same model (0 unknown); prices text next to images

    // Replies
    TurnStats   last;
    std::vector<TurnStats> history;       // this chat since the last reset, oldest first
};

namespace context_stats {

// Use the reply's recorded identity, including after a chat is reopened.
// Keep provider-qualified remote ids intact; shorten GGUF paths for display.
inline std::string ReplyModelLabel(const TurnStats& t)
{
    if (t.modelId.empty()) return "Unknown (not recorded)";
    std::string name = t.modelId;
    if (t.modelRemote != 1 && name.size() >= 5) {
        std::string ext = name.substr(name.size() - 5);
        for (char& c : ext) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (ext == ".gguf") {
            const size_t sep = name.find_last_of("/\\");
            if (sep != std::string::npos) name.erase(0, sep + 1);
            name.resize(name.size() - 5);
        }
    }
    if (t.modelRemote == 0) name += " (local)";
    else if (t.modelRemote == 1) name += " (remote)";
    return name;
}

// 17214 -> "17,214"
inline std::string Thousands(long long n)
{
    if (n < 0) return "?";
    std::string d = std::to_string(n), out;
    int c = 0;
    for (auto it = d.rbegin(); it != d.rend(); ++it) {
        if (c && c % 3 == 0) out.push_back(',');
        out.push_back(*it);
        ++c;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

inline std::string Compact(long long n) { return TurnStats::FormatCount((long)n); }

inline std::string Fixed(double v, const char* fmt)
{
    char b[48];
    std::snprintf(b, sizeof(b), fmt, v);
    return b;
}

// The newest usable row of a chat's ctx_calibration.tsv (written by
// MyFrame::LogContextCalibration): the request makeup and the server's
// prompt count for it.  Columns are found by header name, and a header
// repeated mid-file (a log started by an older build) switches the
// mapping for the rows after it.  ok == false: no row with the makeup
// columns (old log, empty file).
struct CalibrationRow
{
    bool             ok = false;
    std::string      model;
    long long        promptTokens = -1;
    RequestBreakdown request;
    // Text bytes per prompt token on the newest request for the same
    // model that carried no image (0 = none in the log).  Prices the
    // text when an image makes the exact split impossible.
    double           textBytesPerToken = 0;
};

inline CalibrationRow ParseLastCalibrationRow(const std::string& tsv)
{
    auto split = [](const std::string& line) {
        std::vector<std::string> out;
        size_t a = 0;
        for (;;) {
            const size_t b = line.find('\t', a);
            out.push_back(line.substr(a, b == std::string::npos ? b : b - a));
            if (b == std::string::npos) break;
            a = b + 1;
        }
        return out;
    };
    std::vector<std::string> header;
    CalibrationRow last;
    std::vector<std::pair<std::string, double>> textBpt;   // model -> last image-free ratio
    size_t pos = 0;
    while (pos < tsv.size()) {
        size_t nl = tsv.find('\n', pos);
        if (nl == std::string::npos) nl = tsv.size();
        std::string line = tsv.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line.compare(0, 5, "time\t") == 0) { header = split(line); continue; }
        if (header.empty()) continue;

        const std::vector<std::string> cells = split(line);
        auto text = [&](const char* name) -> const std::string* {
            for (size_t i = 0; i < header.size() && i < cells.size(); ++i)
                if (header[i] == name) return &cells[i];
            return nullptr;
        };
        auto num = [&](const char* name, long long& out) {
            const std::string* c = text(name);
            if (!c || c->empty()) return false;
            char* end = nullptr;
            const long long v = std::strtoll(c->c_str(), &end, 10);
            if (end == c->c_str() || *end != '\0' || v < 0) return false;
            out = v;
            return true;
        };
        long long total = 0, prompt = 0, sys = 0, tools = 0, user = 0, asst = 0, res = 0;
        if (!num("req_bytes", total) || !num("prompt_tokens", prompt) ||
            !num("system_bytes", sys) || !num("tools_bytes", tools) ||
            !num("user_bytes", user) || !num("assistant_bytes", asst) ||
            !num("tool_result_bytes", res) || total <= 0 || prompt <= 0)
            continue;   // truncated row or a pre-makeup header: keep the previous one
        long long img = 0, replay = 0, elided = 0, argsElided = 0;
        long long imgCount = -1, histBytes = 0;
        num("image_bytes", img);
        num("reasoning_replay_bytes", replay);
        num("elided", elided);
        num("args_elided", argsElided);
        if (!num("image_count", imgCount)) imgCount = -1;
        num("history_bytes", histBytes);

        CalibrationRow row;
        row.ok = true;
        if (const std::string* mdl = text("model")) row.model = *mdl;
        row.promptTokens = prompt;
        row.request.totalBytes      = (size_t)total;
        row.request.systemBytes     = (size_t)sys;
        row.request.toolsBytes      = (size_t)tools;
        row.request.userBytes       = (size_t)user;
        row.request.assistantBytes  = (size_t)asst;
        row.request.toolResultBytes = (size_t)res;
        row.request.imageBytes      = (size_t)img;
        row.request.replayBytes     = (size_t)replay;
        // Logs written before the image_count column keep only the
        // bytes: one image or more, count unknown.
        row.request.imageCount      = imgCount >= 0 ? (int)imgCount : (img > 0 ? 1 : 0);
        row.request.imageCountKnown = imgCount >= 0 || img == 0;
        row.request.elidedCount     = (int)elided;
        row.request.argsElidedCount = (int)argsElided;
        row.request.historyBytes    = (size_t)histBytes;
        row.request.model           = row.model;
        const size_t textBytes = row.request.TextBytes() + row.request.replayBytes;
        if (img == 0 && textBytes > 0) {
            const double ratio = (double)textBytes / (double)prompt;
            bool found = false;
            for (auto& e : textBpt)
                if (e.first == row.model) { e.second = ratio; found = true; }
            if (!found) textBpt.push_back({ row.model, ratio });
        }
        last = row;
    }
    for (const auto& e : textBpt)
        if (last.ok && e.first == last.model) last.textBytesPerToken = e.second;
    return last;
}

// How the text parts of a request are priced in tokens.  With the
// exact prompt count and no image aboard, the count is spread over the
// text by byte share (exact in total).  With an image the image's cost
// is unknown, so the text is priced by the measured text bytes/token of
// an earlier image-free request (else ~3 bytes/token) -- but never above
// the whole prompt count: if that guess would exceed it, the text is
// re-priced to fill the count and the image is folded into it.
struct TextPricing
{
    double tokensPerByte = 1.0 / 3.0;
    bool   exact         = false;  // split of an exact count, no image aboard
    bool   imagesFolded  = false;  // image tokens could not be told apart
};

inline TextPricing PriceTextParts(const RequestBreakdown& r, long long promptTokens,
                                  double textBytesPerToken)
{
    TextPricing p;
    if (textBytesPerToken > 0) p.tokensPerByte = 1.0 / textBytesPerToken;
    const double textBytes = (double)(r.TextBytes() + r.replayBytes);
    if (promptTokens > 0 && textBytes > 0) {
        const double fit = (double)promptTokens / textBytes;
        if (r.imageCount == 0) {
            p.tokensPerByte = fit;
            p.exact = true;
        } else if (p.tokensPerByte >= fit) {
            p.tokensPerByte = fit;
            p.imagesFolded = true;
        }
    }
    return p;
}

// The meter's estimate when it has no live server count but does know
// an earlier request of this chat exactly (reopened chat, or the live
// anchor dropped for a same-model reload): that request's prompt count,
// plus the history added (or removed) since, priced like the text of
// that request.  historyBytesThen/Now come from the same measure
// (ChatHistory::EstimateHistoryBytes), so its blind spots -- reasoning,
// JSON escaping, trimmed tool results -- cancel instead of compounding.
inline long long AnchoredRequestTokens(long long promptTokens, double tokensPerByte,
                                       size_t historyBytesThen, size_t historyBytesNow)
{
    const double delta = (double)historyBytesNow - (double)historyBytesThen;
    const double est = (double)promptTokens + delta * tokensPerByte;
    return est > 0 ? (long long)(est + 0.5) : 0;
}

inline HudModel BuildContextHudModel(const HudInputs& in)
{
    HudModel m;
    const char* dot = " \xC2\xB7 ";

    // ── Context ────────────────────────────────────────────────
    {
        HudSection s;
        s.title = "Context";
        s.rightText = std::string("ctx ") + (in.ctxExact ? "" : "~") +
                      Compact(in.ctxUsed) + " / " + Compact(in.ctxWindow);
        const double frac = in.ctxWindow > 0 ? (double)in.ctxUsed / (double)in.ctxWindow : 0.0;
        s.headerBar = std::min(1.0, std::max(0.0, frac));
        s.headerMarker = in.elisionFraction;
        s.headerTone = frac >= 0.90 ? HudRow::Danger
                     : frac >= in.elisionFraction ? HudRow::Warn : HudRow::Good;

        s.rows.push_back({ "Used", Fixed(frac * 100.0, "%.1f%%") + " of the window", -1,
                           s.headerTone == HudRow::Good ? HudRow::Normal : s.headerTone });

        const RequestBreakdown& r = in.request;
        // With a request breakdown the draft is a segment of "Filled by"
        // below; a brand-new chat has none yet, so it is listed here.
        if (r.empty() && in.draftTokens > 0)
            s.rows.push_back({ "Draft (unsent)", "~" + Compact(in.draftTokens), -1, HudRow::Muted });

        if (in.ctxWindow > 0) {
            const long long trimAt = (long long)(in.ctxWindow * in.elisionFraction);
            std::string v = "~" + Compact(trimAt) + " (" +
                            Fixed(in.elisionFraction * 100.0, "%.0f%%") + ")";
            // Same signals as the ctx meter's "elided": trimmed tool results,
            // shortened old tool-call arguments, or (no exact count yet)
            // the estimate saying the next request will trim.
            std::string trimmed;
            if (r.elidedCount > 0)
                trimmed = std::to_string(r.elidedCount) +
                          (r.elidedCount == 1 ? " tool result" : " tool results");
            if (r.argsElidedCount > 0) {
                if (!trimmed.empty()) trimmed += ", ";
                trimmed += std::to_string(r.argsElidedCount) +
                           (r.argsElidedCount == 1 ? " tool call" : " tool calls");
            }
            const bool trimming = !trimmed.empty() || in.wouldElide;
            v += dot + (!trimmed.empty() ? trimmed + " trimmed now"
                        : in.wouldElide  ? std::string("next request will trim")
                                         : std::string("nothing trimmed"));
            s.rows.push_back({ "Trims old output at", v, -1,
                               trimming ? HudRow::Warn : HudRow::Muted });
        }

        std::string src = in.ctxExact     ? "exact (server count)"
                        : in.ctxBaseExact ? "server count + estimated draft"
                        : in.requestFromLog ? "estimate (chat reopened; exact after the next reply)"
                                          : "estimate (no server count yet)";
        if (in.requestPromptTokens > 0 && r.totalBytes > 0 && r.imageCount == 0)
            src += dot + Fixed((double)r.totalBytes / (double)in.requestPromptTokens, "%.1f") +
                   " bytes/token";
        s.rows.push_back({ "Source", src, -1, HudRow::Muted });
        m.sections.push_back(std::move(s));
    }

    // ── Filled by ──────────────────────────────────────────────
    // What the window is made of: the last request split by part, plus
    // what has been added since (the latest reply, an unsent draft).
    // Drawn as one full-width stacked bar with a legend row per part.
    if (!in.request.empty()) {
        const RequestBreakdown& r = in.request;
        struct Part { int slot; const char* label; double tok; std::string note; };
        std::vector<Part> parts;

        // Spread the request's exact prompt count across the parts by
        // byte share.  Replayed reasoning is opaque (encrypted), so its
        // share is as rough as the rest, but leaving it out silently
        // inflated every other part on Responses models.  With images
        // aboard their token cost is unknown (provider-specific): text
        // is priced by PriceTextParts and images get what is left of
        // the count, never less than nothing.
        const double textBytes = (double)(r.TextBytes() + r.replayBytes);
        const TextPricing price =
            PriceTextParts(r, in.requestPromptTokens, in.textBytesPerToken);
        const double tokPerByte = price.tokensPerByte;
        const bool   exactSplit = price.exact;
        auto add = [&](int slot, const char* label, size_t bytes) {
            if (bytes > 0) parts.push_back({ slot, label, (double)bytes * tokPerByte, "" });
        };
        add(HudSegment::System,      "System prompt",    r.systemBytes);
        add(HudSegment::Tools,       "Tool definitions", r.toolsBytes);
        add(HudSegment::User,        "Your messages",    r.userBytes);
        add(HudSegment::Assistant,   "Model replies",    r.assistantBytes);
        add(HudSegment::ToolResults, "Tool results",     r.toolResultBytes);
        add(HudSegment::Replay,      "Reasoning replay", r.replayBytes);
        if (r.imageCount > 0) {
            double rest = in.requestPromptTokens > 0 && !price.imagesFolded
                ? (double)in.requestPromptTokens - textBytes * tokPerByte : 0.0;
            if (rest < 0.5) rest = 0.0;
            // An older log kept image bytes, not how many images there were.
            std::string note = !r.imageCountKnown ? std::string("images")
                : std::to_string(r.imageCount) + (r.imageCount == 1 ? " image" : " images");
            // No number to show: say so instead of a bare swatch.
            if (rest <= 0) note = std::string("not counted separately") + dot + note;
            parts.push_back({ HudSegment::Images, "Images", rest, note });
        }
        // Since that request: the reply it produced now sits in the window
        // too.  Only known when the meter itself is a live server count.
        if (in.ctxBaseExact && in.requestPromptTokens > 0) {
            const long long latest = in.ctxUsed - in.draftTokens - in.requestPromptTokens;
            if (latest > 0)
                parts.push_back({ HudSegment::Latest, "Latest reply", (double)latest, "" });
        }
        if (in.draftTokens > 0)
            parts.push_back({ HudSegment::Draft, "Draft (unsent)", (double)in.draftTokens, "" });

        double total = 0;
        for (const Part& p : parts) total += p.tok;

        HudSection s;
        s.title = "Filled by";
        s.rightText = in.requestFromLog
                    ? (exactSplit ? "as of the last request"
                                  : std::string("as of the last request") + dot + "estimated")
                    : exactSplit ? "" : "estimated";
        // Right-align the token counts so the share column lines up in
        // the panel's monospace font.
        std::vector<std::string> counts;
        size_t countW = 0;
        for (const Part& p : parts) {
            counts.push_back(p.tok > 0 ? "~" + Compact((long long)(p.tok + 0.5)) : std::string());
            countW = std::max(countW, counts.back().size());
        }
        for (size_t i = 0; i < parts.size(); ++i) {
            const Part& p = parts[i];
            std::string v(countW - counts[i].size(), ' ');
            v += counts[i];
            if (p.tok > 0 && total > 0) {
                const double pct = p.tok * 100.0 / total;
                v += pct < 1.0 ? "   <1%" : Fixed(pct, "  %3.0f%%");
                s.segments.push_back({ p.slot, p.tok / total });
            }
            if (!p.note.empty()) v += (p.tok > 0 ? dot : "   ") + p.note;
            // A part with no share has no segment, so no swatch either.
            const bool shown = p.tok > 0 && total > 0;
            s.rows.push_back({ p.label, v, shown ? p.slot : -1,
                               p.slot == HudSegment::Draft || !shown ? HudRow::Muted
                                                                     : HudRow::Normal });
        }
        if (!s.rows.empty()) m.sections.push_back(std::move(s));
    }

    // ── Last reply ─────────────────────────────────────────────
    if (!in.last.empty()) {
        const TurnStats& t = in.last;
        HudSection s;
        s.title = "Last reply";
        s.rows.push_back({ "Model", ReplyModelLabel(t), -1, HudRow::Normal });

        if (t.promptTokens >= 0) {
            std::string v = Thousands(t.promptTokens) + " tok";
            if (t.cachedPromptTokens > 0)
                v += " (cached " + Thousands(t.cachedPromptTokens) + ")";
            else if (t.hasServerTimings && t.serverCacheN > 0)
                v += " (from cache " + Thousands(t.serverCacheN) + ", processed " +
                     Thousands(t.serverPromptN) + ")";
            s.rows.push_back({ "Prompt", v, -1, HudRow::Normal });
        }
        if (t.completionTokens >= 0) {
            std::string v = Thousands(t.completionTokens) + " tok";
            if (t.reasoningTokens > 0) v += " (reasoning " + Thousands(t.reasoningTokens) + ")";
            s.rows.push_back({ "Output", v, -1, HudRow::Normal });
        }
        if (t.firstTokenMs >= 0)
            s.rows.push_back({ "First token", TurnStats::FormatSeconds(t.firstTokenMs), -1, HudRow::Normal });
        const double gen = t.GenerationTokensPerSec();
        if (gen > 0)
            s.rows.push_back({ "Generation", Fixed(gen, "%.1f tok/s"), -1, HudRow::Good });
        const double pp = t.PromptTokensPerSec();
        if (pp > 0)
            s.rows.push_back({ "Prompt processing", Fixed(pp, "%.0f tok/s"), -1, HudRow::Normal });
        if (t.totalMs >= 0)
            s.rows.push_back({ "Total", TurnStats::FormatSeconds(t.totalMs), -1, HudRow::Normal });
        s.rows.push_back({ "Measured by",
            t.hasServerTimings ? "llama-server (no network time)"
                               : "LlamaBoss (includes network and provider time)",
            -1, HudRow::Muted });
        m.sections.push_back(std::move(s));
    }

    // ── This chat ──────────────────────────────────────────────
    if (in.history.size() >= 2) {
        HudSection s;
        s.title = "This chat";
        s.rightText = std::to_string(in.history.size()) + " replies";
        double genSum = 0, genMin = 0, genMax = 0, ftSum = 0;
        int genN = 0, ftN = 0;
        long long outSum = 0;
        for (const TurnStats& t : in.history) {
            const double g = t.GenerationTokensPerSec();
            if (g > 0) {
                genMin = genN ? std::min(genMin, g) : g;
                genMax = genN ? std::max(genMax, g) : g;
                genSum += g;
                ++genN;
            }
            if (t.firstTokenMs >= 0) { ftSum += t.firstTokenMs; ++ftN; }
            if (t.completionTokens > 0) outSum += t.completionTokens;
        }
        if (genN > 0) {
            std::string v = Fixed(genSum / genN, "avg %.1f tok/s");
            if (genN > 1) v += dot + Fixed(genMin, "%.1f") + "\xE2\x80\x93" + Fixed(genMax, "%.1f");
            s.rows.push_back({ "Generation", v, -1, HudRow::Normal });
        }
        if (ftN > 0)
            s.rows.push_back({ "First token", "avg " + TurnStats::FormatSeconds(ftSum / ftN), -1, HudRow::Normal });
        s.rows.push_back({ "Output total", Thousands(outSum) + " tok", -1, HudRow::Normal });
        m.sections.push_back(std::move(s));
    }

    // ── Plain text for Copy ────────────────────────────────────
    for (const HudSection& s : m.sections) {
        m.plainText += "## " + s.title;
        if (!s.rightText.empty()) m.plainText += "  (" + s.rightText + ")";
        m.plainText += "\n";
        for (const HudRow& r : s.rows) {
            if (r.label.empty()) m.plainText += "  " + r.value + "\n";
            else m.plainText += "  " + r.label + ": " + r.value + "\n";
        }
        m.plainText += "\n";
    }
    return m;
}

} // namespace context_stats
