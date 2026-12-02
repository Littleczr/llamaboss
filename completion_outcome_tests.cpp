// completion_outcome_tests.cpp -- standalone checks for completion_outcome.h.
// Build: cl /std:c++17 /EHsc completion_outcome_tests.cpp   (or g++ -std=c++17 -I .)
#include "completion_outcome.h"
#include <cstdio>

static int g_fail = 0;
static int g_pass = 0;
static void T(bool ok, const char* what)
{
    if (ok) { ++g_pass; return; }
    ++g_fail;
    std::printf("FAIL: %s\n", what);
}

int main()
{
    using namespace lb_completion;

    // ── finish_reason classification ─────────────────────────────
    T(ClassifyFinishReason("stop") == StopKind::Finished, "stop finishes");
    T(ClassifyFinishReason("tool_calls") == StopKind::Finished, "tool_calls finishes");
    T(ClassifyFinishReason("end_turn") == StopKind::Finished, "end_turn finishes");
    T(ClassifyFinishReason("") == StopKind::Finished, "empty reason finishes");
    T(ClassifyFinishReason("something_new") == StopKind::Finished, "unknown reason never blocks");
    T(ClassifyFinishReason("length") == StopKind::TokenLimit, "length is a token limit");
    T(ClassifyFinishReason("LENGTH") == StopKind::TokenLimit, "case-insensitive");
    T(ClassifyFinishReason("max_tokens") == StopKind::TokenLimit, "max_tokens is a token limit");
    T(ClassifyFinishReason("content_filter") == StopKind::ContentFilter, "content_filter");
    T(IsCutOff("length") && IsCutOff("content_filter"), "IsCutOff true for cut-offs");
    T(!IsCutOff("stop") && !IsCutOff("tool_calls") && !IsCutOff(""), "IsCutOff false otherwise");

    // ── visible answer vs reasoning ──────────────────────────────
    // The worker closes a reasoning-only reply with </think>.
    const std::string reasoningOnly = "<think>Reviewing the next step.</think>";
    T(HasAnyText(reasoningOnly), "reasoning-only has raw text");
    T(!HasVisibleAnswer(reasoningOnly), "reasoning-only has no visible answer");
    T(IsReasoningOnly(reasoningOnly), "reasoning-only classified");
    T(IsReasoningOnly("<think>a</think>\n\n  \r\n"), "trailing whitespace is not an answer");
    T(IsReasoningOnly("<think>unterminated reasoning"), "unterminated think is reasoning");
    T(IsReasoningOnly("leaked reasoning with no opener</think>\n"), "orphan closer is reasoning");

    const std::string withAnswer = "<think>Checked.</think>\nThe total is 42.";
    T(HasVisibleAnswer(withAnswer) && !IsReasoningOnly(withAnswer), "reasoning plus a sentence is an answer");

    const std::string withXmlCall =
        "<think>Need ls.</think>\n<tool_call>\n<name>ls</name>\n<args>.</args>\n</tool_call>";
    T(HasVisibleAnswer(withXmlCall), "reasoning plus an XML call is visible");

    T(!HasAnyText("") && !HasAnyText(" \n\t"), "blank is no text");
    T(!IsReasoningOnly(""), "blank is empty, not reasoning-only");
    T(HasVisibleAnswer("plain answer"), "plain answer is visible");
    // Prose ABOUT think tags (quoted) survives the stripper.
    T(HasVisibleAnswer("Close it with `</think>` at the end."), "quoted closer is an answer");

    // ── message text ─────────────────────────────────────────────
    const std::string a = AgentStopReason(StopKind::TokenLimit, "length");
    T(a.find("finish_reason \"length\"") != std::string::npos, "agent reason names the finish_reason");
    T(!a.empty() && a.back() != '.', "agent reason has no trailing period");
    T(a.find('\n') == std::string::npos, "agent reason is one line (ShortForm keeps line 1)");
    T(AgentStopReason(StopKind::ContentFilter, "content_filter").find("content filter") != std::string::npos,
      "content filter reason");
    T(ChatStopNotice(StopKind::TokenLimit, "length").find("incomplete") != std::string::npos,
      "chat notice says incomplete");

    std::printf("%s %d/%d\n", g_fail ? "FAILED" : "ALL TESTS PASSED", g_pass, g_pass + g_fail);
    return g_fail ? 1 : 0;
}
