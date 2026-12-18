// export_metrics_tests.cpp -- standalone checks for export_metrics.h.
// Build: cl /std:c++17 /EHsc export_metrics_tests.cpp   (or g++ -std=c++17)
//
// Rows below are shaped like the real logs: turn_stats.tsv in the
// turn_stats.h schema, ctx_calibration.tsv first in the older 8-column
// schema, then (same file) a repeated header with the request-makeup
// columns.  Numbers are from a real chat.
#include "export_metrics.h"
#include <cstdio>
#include <string>

using namespace lb_export_metrics;
static int fails = 0, passes = 0;
static void check(bool ok, const char* what)
{
    (ok ? passes : fails)++;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}
static bool Has(const std::string& s, const std::string& sub) { return s.find(sub) != std::string::npos; }

static const char* kTurnHeader =
    "time\tmodel\tprompt_tokens\tcompletion_tokens\tcached_tokens"
    "\treasoning_tokens\tfirst_byte_ms\tfirst_token_ms\ttotal_ms"
    "\tgen_tok_s\tprompt_tok_s\tserver_timings"
    "\tserver_prompt_n\tserver_cache_n\tserver_predicted_n"
    "\tserver_prompt_ms\tserver_predicted_ms\tmodel_remote\n";
static const char* kCalOld =
    "time\tmodel\treq_bytes\tprompt_tokens\test_tokens\tbytes_per_token\test_error_pct\telided\n";
static const char* kCalNew =
    "time\tmodel\treq_bytes\tprompt_tokens\test_tokens\tbytes_per_token\test_error_pct\telided"
    "\targs_elided\tsystem_bytes\ttools_bytes\tuser_bytes\tassistant_bytes\ttool_result_bytes"
    "\timage_bytes\treasoning_replay_bytes\n";

int main()
{
    // ── Parsing ──
    {
        auto rows = ParseTsv(std::string(kCalOld) +
                             "2026-10-05 09:34:38\tm\t237344\t170297\t79114\t1.394\t-53.5\t0\r\n\n" +
                             kCalNew +
                             "2026-10-05 09:36:22\tm\t285473\t197732\t95157\t1.444\t-51.9\t0\t2\t30000\t40000\t5000\t60000\t140000\t0\t9000\n");
        check(rows.size() == 2, "old + repeated new header: 2 rows");
        check(L(rows[0], "system_bytes") == -1 && L(rows[0], "elided") == 0, "old row: makeup columns absent, elided read");
        check(L(rows[1], "reasoning_replay_bytes") == 9000 && L(rows[1], "args_elided") == 2, "new row: makeup columns read");
        check(ParseTsv("garbage\nmore\n").empty(), "no header -> nothing");
        check(ParseTsv("").empty(), "empty -> nothing");
    }

    // ── Merge ──
    {
        const std::string turns = std::string(kTurnHeader) +
            "2026-10-05 09:30:45\topenai/gpt-6-luna-pro\t159801\t258\t71860\t161\t3900\t4069\t4194\t\t\t0\t\t\t\t\t\t1\n"
            "2026-10-05 09:30:50\topenai/gpt-6-luna-pro\t164725\t594\t111670\t209\t6800\t6906\t7005\t\t\t0\t\t\t\t\t\t1\n"
            "2026-10-05 09:31:00\topenai/gpt-6-luna-pro\t\t\t\t\t\t\t500\t\t\t0\t\t\t\t\t\t1\n";   // no usage
        const std::string cal = std::string(kCalOld) +
            "2026-10-05 09:30:45\topenai/gpt-6-luna-pro\t228000\t159801\t76000\t1.427\t-52.4\t0\n"
            "2026-10-05 09:30:50\topenai/gpt-6-luna-pro\t236000\t164725\t78666\t1.433\t-52.2\t0\n"
            "2026-10-05 09:31:30\topenai/gpt-6-luna-pro\t240000\t170000\t80000\t1.411\t-52.9\t0\n";   // only here
        int unpaired = -1;
        auto r = MergeLogs(ParseTsv(turns), ParseTsv(cal), &unpaired);
        check(r.size() == 4, "3 replies + 1 calibration-only row");
        check(unpaired == 1, "one unpaired calibration row counted");
        check(r[0].reqBytes == 228000 && r[1].reqBytes == 236000, "pairs by order + prompt_tokens");
        check(r[2].prompt == -1 && r[2].reqBytes == -1, "reply without usage stays unpaired");
        check(r[3].prompt == 170000 && r[3].totalMs < 0, "calibration-only row kept, in time order");
        auto onlyCal = MergeLogs({}, ParseTsv(cal));
        check(onlyCal.size() == 3 && onlyCal[0].reqBytes == 228000, "calibration log alone still reports");
    }

    // ── Markdown ──
    {
        const std::string turns = std::string(kTurnHeader) +
            "2026-10-05 09:22:11\topenai/gpt-6-luna-pro\t308018\t1555\t119355\t289\t11500\t11736\t12970\t\t\t0\t\t\t\t\t\t1\n"
            "2026-10-05 09:23:00\topenai/gpt-6-luna-pro\t43877\t354\t16610\t283\t5000\t5102\t5167\t\t\t0\t\t\t\t\t\t1\n";
        const std::string cal = std::string(kCalNew) +
            "2026-10-05 09:22:11\topenai/gpt-6-luna-pro\t389520\t308018\t129840\t1.265\t-57.8\t0\t0\t30000\t40000\t20000\t90000\t200000\t0\t0\n"
            "2026-10-05 09:23:00\topenai/gpt-6-luna-pro\t70000\t43877\t23333\t1.595\t-46.8\t3\t1\t30000\t40000\t0\t0\t0\t0\t0\n";
        const std::string md = BuildMetricsMarkdown(turns, cal);
        check(Has(md, "## Metrics") && Has(md, "### Summary") && Has(md, "### Requests"), "sections present");
        check(Has(md, "| Largest prompt | 308,018 tokens, 380.4 KB sent"), "largest prompt with thousands + KB");
        check(Has(md, "351,895 (135,965 cached, 39%)"), "prompt total + cached share");
        check(Has(md, "**low:"), "low bytes/token warning for luna-pro");
        check(Has(md, "### Largest request makeup") && Has(md, "| Tool results | 195.3 | 51% |"), "makeup table");
        check(Has(md, "| JSON structure and other |"), "remainder row");
        check(!Has(md, "| Reasoning replay |"), "zero replay omitted from makeup");
        check(Has(md, "| 1 | 09:22:11 |"), "single-day times show clock only");
        check(Has(md, "| 3 +1 args |"), "elided results + args");
        check(!Has(md, " Model |"), "single model: no model column");
        check(Has(md, "Replay KB"), "breakdown columns present");
        check(Has(md, "| Requests with elision | 1 (up to 4 items"), "elision summary");
    }
    {
        // Old logs only: no makeup, explanatory note, no breakdown columns.
        const std::string cal = std::string(kCalOld) +
            "2026-10-04 10:00:00\tgpt-6-luna\t500000\t80000\t166666\t6.250\t+108.3\t0\n"
            "2026-10-05 10:00:00\tanthropic/claude|x\t300000\t110000\t100000\t2.727\t-9.1\t0\n";
        const std::string md = BuildMetricsMarkdown("", cal);
        check(Has(md, "predate it"), "old logs: makeup note");
        check(!Has(md, "Replay KB"), "old logs: no breakdown columns");
        check(Has(md, " Model |") && Has(md, "anthropic/claude/x"), "multi-model column, pipe escaped");
        check(Has(md, "| 2026-10-04 10:00:00 |"), "multi-day keeps full timestamp");
        check(!Has(md, "**low:"), "2.7 B/tok is not flagged");
    }
    {
        const std::string md = BuildMetricsMarkdown("", "");
        check(Has(md, "No per-request metrics"), "no logs -> explicit note");
    }
    {
        // 2026-10-11 schema: turn_stats gains cache writes, cost, finish
        // reason and reply shape; calibration gains prefix_hash and
        // cache_control.  Shaped like the Haiku/Qwen Test 1 runs.
        const std::string th = std::string(kTurnHeader).substr(0, std::string(kTurnHeader).size() - 1) +
            "\tcache_write_tokens\tcost_usd\tfinish_reason\tthink_bytes\treply_bytes\ttool_calls\n";
        const std::string turns = th +
            "2026-10-11 20:34:00\tanthropic/claude-haiku-5.5\t29771\t88\t0\t36\t1900\t2000\t2000\t\t\t0\t\t\t\t\t\t1\t29500\t0.037500\ttool_calls\t120\t0\t1\n"
            "2026-10-11 20:34:02\tanthropic/claude-haiku-5.5\t29947\t90\t29500\t0\t1100\t1200\t1400\t\t\t0\t\t\t\t\t\t1\t400\t0.003500\ttool_calls\t0\t0\t1\n"
            "2026-10-11 20:34:21\tanthropic/claude-haiku-5.5\t32204\t568\t31800\t0\t1300\t1400\t3400\t\t\t0\t\t\t\t\t\t1\t0\t0.005000\tstop\t0\t1890\t0\n";
        const std::string ch = std::string(kCalNew).substr(0, std::string(kCalNew).size() - 1) +
            "\tprefix_hash\tcache_control\n";
        const std::string cal = ch +
            "2026-10-11 20:34:00\tanthropic/claude-haiku-5.5\t85500\t29771\t20000\t2.872\t-30\t0\t0\t41984\t41984\t900\t0\t0\t0\t0\t1a2b3c4d\t1\n"
            "2026-10-11 20:34:02\tanthropic/claude-haiku-5.5\t85900\t29947\t20000\t2.868\t-30\t0\t0\t41984\t41984\t900\t100\t200\t0\t0\t1a2b3c4d\t1\n"
            "2026-10-11 20:34:21\tanthropic/claude-haiku-5.5\t91300\t32204\t21000\t2.835\t-30\t0\t0\t41984\t41984\t900\t1500\t3000\t0\t0\tdeadbeef\t1\n";
        const std::string md = BuildMetricsMarkdown(turns, cal);
        check(Has(md, "| Uncached prompt tokens | 30,622 ("), "uncached prompt tokens");
        check(Has(md, "| Cache writes | 29,900 tokens"), "cache writes summed");
        check(Has(md, "| Anthropic cache_control | sent on 3 of 3 requests |"), "cache_control tally");
        check(Has(md, "| Cost, provider-reported | $0.0460 total"), "cost total");
        check(Has(md, "2 versions **changed mid-chat"), "prefix change flagged");
        check(Has(md, "| Finish reasons | stop 1, tool_calls 2 |"), "finish tally");
        check(Has(md, " Cache write |") && Has(md, " Finish |") && Has(md, " Calls | Think KB | Reply KB |") &&
              Has(md, " Cost $ |") && Has(md, " Prefix |"), "new conditional columns");
        check(Has(md, "| stop | 0 | 0.0 | 1.8 | 0.00500 | deadbeef |"), "row carries finish/shape/cost/prefix");
        check(Has(md, "| 29,771 | 0 | 29,500 | 88 |"), "cache write sits after cached");
        const std::string oldMd = BuildMetricsMarkdown("", std::string(kCalOld) +
            "2026-10-04 10:00:00\tm\t500000\t80000\t166666\t6.250\t+108.3\t0\n");
        check(!Has(oldMd, " Finish |") && !Has(oldMd, " Prefix |") && !Has(oldMd, "Uncached"),
              "old logs: no new columns or rows");
    }
    {
        // 2026-10-25 schema: stopped_by.  First case is the real chat that
        // prompted it: one Qwen reply cut off by the repetition guard after
        // 42 s of thinking -- no usage, no finish_reason, no calibration row.
        const std::string th = std::string(kTurnHeader).substr(0, std::string(kTurnHeader).size() - 1) +
            "\tcache_write_tokens\tcost_usd\tfinish_reason\tthink_bytes\treply_bytes\ttool_calls\tstopped_by\n";
        const std::string stopped =
            "2026-10-25 08:07:17\tC:\\m\\qwen.gguf\t\t\t\t\t1000\t1100\t42200\t\t\t0\t\t\t\t\t\t0\t\t\t\t17900\t0\t0\trepetition\n";
        const std::string md = BuildMetricsMarkdown(th + stopped, "");
        check(!Has(md, "predate it"), "repetition stop: no old-build note");
        check(Has(md, "_No request makeup: LlamaBoss logs it only for replies that end with the "
                      "server's token-usage report, and no reply in this chat had one (1 stopped by "
                      "LlamaBoss because the model kept repeating itself)._"), "repetition stop: makeup note says why");
        check(Has(md, "| Stopped by LlamaBoss | 1 (the model kept repeating"), "repetition stop: summary row");
        check(Has(md, "| Finish reasons | repetition stop 1 |"), "repetition stop: finish tally");
        check(Has(md, " Finish |") && Has(md, "| 42.2 | repetition stop | 0 | 17.5 | 0.0 |"),
              "repetition stop: row shows it in the Finish column");
        check(Has(md, "| Requests logged | 1 (0 with token usage) |"), "repetition stop: usage count kept");

        // Mixed chat: a normal reply with usage + makeup, then a stopped one.
        const std::string ch = std::string(kCalNew).substr(0, std::string(kCalNew).size() - 1) +
            "\tprefix_hash\tcache_control\n";
        const std::string turns = th +
            "2026-10-25 08:05:00\tC:\\m\\qwen.gguf\t18096\t10833\t15817\t\t900\t1100\t88900\t\t\t0\t\t\t\t\t\t0\t\t\tstop\t32900\t10500\t0\t\n" +
            stopped;
        const std::string cal = ch +
            "2026-10-25 08:05:00\tC:\\m\\qwen.gguf\t78336\t18096\t18000\t4.33\t0\t0\t0\t35123\t42189\t410\t0\t0\t0\t0\tf5bd6b4c\t0\n";
        const std::string mixed = BuildMetricsMarkdown(turns, cal);
        check(Has(mixed, "### Largest request makeup"), "mixed: makeup from the normal reply");
        check(!Has(mixed, "predate it") && !Has(mixed, "_No request makeup"), "mixed: no misleading makeup note");
        check(Has(mixed, "| Finish reasons | repetition stop 1, stop 1 |"), "mixed: both finishes tallied");
        check(Has(mixed, "_1 request(s) have no token counts or request makeup: the server sent no usage "
                         "report (1 stopped by LlamaBoss because the model kept repeating itself)._"),
              "mixed: footnote explains the blank row");

        // A reply with no usage that was NOT stopped (e.g. a provider that
        // never reports usage): explained without blaming repetition.
        const std::string plain =
            "2026-10-25 09:00:00\tsome/remote\t\t\t\t\t500\t600\t3000\t\t\t0\t\t\t\t\t\t1\t\t\tstop\t0\t800\t0\t\n";
        const std::string pmd = BuildMetricsMarkdown(th + plain, "");
        check(Has(pmd, "and no reply in this chat had one._") && !Has(pmd, "Stopped by LlamaBoss") &&
              !Has(pmd, "repetition"), "no usage, not stopped: neutral note");
        check(Has(pmd, "| Finish reasons | stop 1 |"), "no usage, not stopped: real finish kept");
    }

    {
        // Cost averages only over requests that reported one: a chat mixing
        // an OpenRouter reply (cost) with local replies (none).
        const std::string turns =
            "time\tmodel\tprompt_tokens\tcost_usd\n"
            "2026-11-12 10:00:00\tremote/a\t100\t0.01\n"
            "2026-11-12 10:01:00\tlocal-b\t200\t\n"
            "2026-11-12 10:02:00\tlocal-b\t300\t\n"
            "2026-11-12 10:03:00\tlocal-b\t400\t\n";
        const std::string md = BuildMetricsMarkdown(turns, "");
        check(Has(md, "| Cost, provider-reported | $0.0100 total, $0.0100 per request "
                      "(1 of 4 requests reported a cost) |"), "cost per request ignores uncosted rows");
    }

    {
        // 2026-12-07 schema: reasoning_sent.  An older row (no column) in
        // the same file prints "-"; newer rows show what was on the wire.
        const std::string turns =
            "time\tmodel\tprompt_tokens\tfinish_reason\n"
            "2026-12-07 10:00:00\tbasalt-qwen4\t100\tstop\n"
            "time\tmodel\tprompt_tokens\tfinish_reason\treasoning_sent\n"
            "2026-12-07 10:01:00\tbasalt-qwen4\t200\ttool_calls\treasoning.effort=xhigh\n"
            "2026-12-07 10:02:00\tbasalt-qwen4\t300\tstop\treasoning.effort=xhigh\n"
            "2026-12-07 10:03:00\tgpt-6.1-terra\t400\tstop\tdefault\n";
        const std::string md = BuildMetricsMarkdown(turns, "");
        check(Has(md, "| Thinking sent | default 1, reasoning.effort=xhigh 2 |"),
              "reasoning_sent: summary tallies what was sent");
        check(Has(md, " Thinking sent |") && Has(md, "| reasoning.effort=xhigh |") && Has(md, "| - |"),
              "reasoning_sent: per-request column, older row shows -");

        const std::string old = BuildMetricsMarkdown(
            "time\tmodel\tprompt_tokens\n2026-12-07 10:00:00\tm\t100\n", "");
        check(!Has(old, "Thinking sent"), "reasoning_sent: absent from older logs");
    }

    {
        // 2026-12-17 schema: provider (OpenRouter upstream).  An older row
        // in the same file prints "-"; a provider switch shows in the tally.
        const std::string turns =
            "time\tmodel\tprompt_tokens\tcached_tokens\n"
            "2026-12-17 19:00:00\tgoogle/gemini-4-neon\t18750\t0\n"
            "time\tmodel\tprompt_tokens\tcached_tokens\treasoning_sent\tprovider\n"
            "2026-12-17 19:01:00\tgoogle/gemini-4-neon\t20840\t18751\tdefault\tGoogle AI Studio\n"
            "2026-12-17 19:05:00\tgoogle/gemini-4-neon\t27373\t16693\tdefault\tGoogle\n"
            "2026-12-17 19:06:00\tgoogle/gemini-4-neon\t28090\t25324\tdefault\tGoogle\n";
        const std::string md = BuildMetricsMarkdown(turns, "");
        check(Has(md, "| Providers | Google 2, Google AI Studio 1 |"),
              "provider: summary tallies upstream providers");
        check(Has(md, " Provider |") && Has(md, "| Google AI Studio |") && Has(md, "| - |"),
              "provider: per-request column, older row shows -");

        const std::string old = BuildMetricsMarkdown(
            "time\tmodel\tprompt_tokens\n2026-12-17 10:00:00\tm\t100\n", "");
        check(!Has(old, "Providers") && !Has(old, " Provider |"),
              "provider: absent from older logs");
    }

    std::printf("\n%d/%d passed\n", passes, passes + fails);
    return fails ? 1 : 0;
}
