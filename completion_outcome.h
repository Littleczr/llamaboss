// completion_outcome.h
//
// How a streamed model reply ended, and whether it carries anything the
// user (or the wire) would see.  One classifier for the worker thread,
// the frame and the agent controller, so the three can never disagree
// about whether a reply finished, was cut off, or held only reasoning.
//
// Two questions:
//
//   1. Did the provider finish the reply, or cut it off?
//      finish_reason "length" (token limit / full context) and
//      "content_filter" mean the text and any tool calls are unfinished.
//      Such a reply is shown and kept, but never acted on: no native or
//      XML tool call from it runs, and an agent loop ends with a visible
//      reason.  The repetition guard (repetition_guard.h) is the third
//      way a reply is interrupted; it has its own flag in TurnStats.
//
//   2. Is there a visible answer?
//      Reasoning is display/storage-only and never goes back on the wire
//      (think_blocks.h).  A reply whose text is ONLY reasoning has no
//      answer: in an agent loop it is an empty completion and gets the
//      bounded empty-answer recovery, not a normal end of the loop.
//      "Visible" uses the wire's own stripper, so a reply counts as an
//      answer exactly when something of it would be sent back.
//
// Pure std only (testable without Poco or wx: completion_outcome_tests.cpp).

#pragma once

#include <string>

#include "think_blocks.h"

namespace lb_completion {

enum class StopKind {
    Finished,       // stop, tool_calls, end_turn, unknown, or none reported
    TokenLimit,     // length / max_tokens: output limit or full context
    ContentFilter,  // the provider's content filter ended the reply
};

inline std::string LowerAsciiCopy(const std::string& s)
{
    std::string out = s;
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return out;
}

// Unknown or empty reasons count as Finished: only reasons that are
// documented to mean "unfinished" stop dispatch, so an unusual server
// can never lose a good tool call to this check.
inline StopKind ClassifyFinishReason(const std::string& finishReason)
{
    const std::string r = LowerAsciiCopy(finishReason);
    if (r == "length" || r == "max_tokens" || r == "max_output_tokens")
        return StopKind::TokenLimit;
    if (r == "content_filter")
        return StopKind::ContentFilter;
    return StopKind::Finished;
}

inline bool IsCutOff(const std::string& finishReason)
{
    return ClassifyFinishReason(finishReason) != StopKind::Finished;
}

// Reason text for the agent status card.  AgentController prints it as
// "The model request failed: <this>. No tool from the failed reply ran.
// Send `continue` ..."; keep it one line with no trailing period.
inline std::string AgentStopReason(StopKind kind, const std::string& finishReason)
{
    const std::string shown = finishReason.empty() ? std::string("length") : finishReason;
    if (kind == StopKind::ContentFilter)
        return "the provider's content filter stopped the reply before it "
               "finished (finish_reason \"" + shown + "\")";
    return "the reply was cut off at the model's output limit before it "
           "finished (finish_reason \"" + shown + "\"). If the context meter "
           "is nearly full, start a new chat or raise the context length";
}

// Notice for an interrupted reply outside an agent loop.
inline std::string ChatStopNotice(StopKind kind, const std::string& finishReason)
{
    const std::string shown = finishReason.empty() ? std::string("length") : finishReason;
    if (kind == StopKind::ContentFilter)
        return "Stopped this reply: the provider's content filter ended it "
               "before it finished (finish_reason \"" + shown + "\"), so the "
               "text above is incomplete.";
    return "Stopped this reply: the model reached its output limit before it "
           "finished (finish_reason \"" + shown + "\"), so the text above is "
           "incomplete. If the context meter is nearly full, start a new chat "
           "or raise the context length; otherwise ask it to continue.";
}

// Notice for a hidden Skill-draft turn that was cut off.
inline std::string SkillDraftStopNotice(StopKind kind)
{
    return kind == StopKind::ContentFilter
        ? "Stopped this reply: the provider's content filter ended it early. "
          "The interrupted Skill draft was not saved."
        : "Stopped this reply: the model reached its output limit before the "
          "Skill draft was finished. The interrupted Skill draft was not saved.";
}

// Any non-whitespace byte at all, reasoning included.
inline bool HasAnyText(const std::string& reply)
{
    return reply.find_first_not_of(" \t\r\n") != std::string::npos;
}

// Text outside reasoning, judged by the same stripper the request
// builder applies, so "visible" here means "would reach the wire".
inline bool HasVisibleAnswer(const std::string& reply)
{
    if (!HasAnyText(reply)) return false;
    return HasAnyText(lb_think::StripThinkBlocks(reply));
}

// Reasoning and nothing else: text exists, none of it is an answer.
inline bool IsReasoningOnly(const std::string& reply)
{
    return HasAnyText(reply) && !HasVisibleAnswer(reply);
}

}  // namespace lb_completion
