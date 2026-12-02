// tool_protocol.h
//
// Per-model tool-call protocol detection.
//
// llama-server can serve OpenAI-style native function calling for
// models whose chat template carries tool markers (Hermes 2 Pro,
// Qwen 2.5, Llama 3.x, etc.) when started with --jinja.  For models
// whose templates lack those markers, we fall back to LlamaBoss's
// XML <tool_call> protocol.
//
// This module probes a freshly-loaded model and decides which path
// it supports.  The probe runs in three steps, each gating the next:
//
//   0. server --jinja   — if the running llama-server process was not
//                          launched with --jinja, native tool calling is
//                          unavailable for this session and we return XML
//                          without reading/writing the persistent cache.
//
//   1. GET /props        — fetch the chat templates the server has
//                          compiled from the active model.  If this
//                          fails, the server is gone or hung: use XML
//                          for this session and do NOT cache.
//
//   2. Heuristic scan    — search both chat_template strings for
//                          tool markers ("tool_call", "tool_calls",
//                          "<|python_tag|>", etc.).  Logged only: new
//                          template families use their own tokens, so
//                          a miss never decides the protocol.
//
//   3. Smoke test        — POST a real /v1/chat/completions request
//                          with a one-tool toolset (the no-side-
//                          effect `pwd` tool) and tool_choice
//                          required.  If the response contains a
//                          well-formed tool_calls array naming
//                          `pwd`, native is confirmed.  Any other
//                          answer (text-only response, HTTP error,
//                          wrong shape) => XML, cached.  No answer at
//                          all (connection refused/reset) or no answer
//                          within 60 s => XML for this session only,
//                          not cached.
//
// The result is cached per (model file, mmproj file, llama-server
// binary) -- each identified by path AND size AND modified time -- only
// for --jinja-enabled server sessions, and only when the server gave a
// real answer to the probe.  Replacing a .gguf in place (Manage Models
// "Replace") or updating the bundled llama.cpp therefore re-probes
// instead of reusing a verdict about different files.  Neither a probe
// that got no answer (server stopped mid-probe) nor one that timed out
// (a slow model, or a slot busy with another request) is cached: both
// say nothing about tool support.
//
// One probe per server launch: every window showing a conversation on
// this model calls KickOffToolProtocolDetection, but only the first
// starts a worker; the rest join it and receive the same result.  Before
// this, N windows fired N smoke tests at llama-server's single slot,
// where the later ones could time out waiting in line.
//
// The cache is written on the UI thread only (CommitProtocolCacheEntry,
// called from the frame's result handler): wxFileConfig is not safe to
// use from a worker while UI-thread code rewrites the same file.
//
#pragma once

#include <wx/event.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

// ─── Result enum ────────────────────────────────────────────────
enum class ToolProtocol {
    Unknown,    // Probe hasn't completed yet (or failed during probe)
    Xml,        // LlamaBoss's existing <tool_call>...</tool_call> path
    Native,     // OpenAI-style structured tool_calls via /v1/chat/completions
};

// String form for logging / display ("native" / "xml" / "unknown").
const char* ToolProtocolName(ToolProtocol p);

// ─── Result struct ──────────────────────────────────────────────
// Carried on the wxThreadEvent posted to the UI when the probe
// finishes.  `cacheHit == true` when no work was done because a
// fresh cache entry already covered this (model, mmproj, server).
struct ProtocolDetectionResult {
    ToolProtocol protocol = ToolProtocol::Unknown;
    bool         cacheHit = false;
    std::string  modelPath;   // echoed so the UI can ignore stale results
    std::string  reason;      // one-line diagnostic for the log

    // Cache write the UI thread should make (CommitProtocolCacheEntry).
    // Empty key = nothing to save (cache hit, no answer, timeout, ...).
    // Every window that receives the result carries the same pair;
    // cacheCommitted makes sure only the first one writes the file.
    std::string  cacheKey;
    std::string  cacheValue;
    std::shared_ptr<std::atomic<bool>> cacheCommitted;
};

// ─── Detection event ────────────────────────────────────────────
wxDECLARE_EVENT(wxEVT_TOOL_PROTOCOL_DETECTED, wxThreadEvent);

// ─── Cache (wxFileConfig-backed, persistent across launches) ───
//
// Section [ToolCapabilities] of the LlamaBoss config file.
// Key:   SHA-1 hex of a schema tag plus the normalized paths, sizes
//        and modified times of the model, the mmproj (may be absent)
//        and the llama-server binary that ran the probe.
// Value: "v5|<protocol>|<unix_seconds_when_detected>", <protocol> is
//        "native" or "xml".  Entries older than 30 days, or written
//        under an older schema, are misses and are pruned on the next
//        write.
//
// UI THREAD ONLY.  Saves the result's cache entry once (no-op when the
// result carries none or another window already saved it).
void CommitProtocolCacheEntry(const ProtocolDetectionResult& result);

// ─── Convenience: kick off detection ────────────────────────────
// Call from MyFrame::OnServerReady (UI thread).  Reads the cache first;
// if a fresh entry covers this (model, mmproj, server binary), posts an
// immediate cacheHit=true event without spawning a thread.  Otherwise
// joins the probe already running for this server launch, or starts
// one.  Returns true if a probe was started or joined, or a result was
// posted.
bool KickOffToolProtocolDetection(
    wxEvtHandler*                    handler,
    std::weak_ptr<std::atomic<bool>> aliveToken,
    const std::string&               baseUrl,
    const std::string&               modelPath,
    const std::string&               mmprojPath,
    bool                             serverJinjaEnabled,
    std::uint32_t                    serverLaunchGeneration,
    const std::string&               serverBinaryPath);
