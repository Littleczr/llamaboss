// gguf_metadata.h
#pragma once

#include <string>
#include <vector>
#include <cstdint>

// ── Minimal GGUF metadata sniffer ───────────────────────────────
// Reads only the header region of a GGUF file (KV pairs and, for
// tensor-name checks, the tensor info table — never tensor data).
// Purpose-built for launch-time feature detection, not general
// metadata access.
//
// Failure philosophy: this runs on the server-launch hot path, so
// every failure mode (missing file, truncated header, unknown GGUF
// version, corrupt lengths) degrades to "feature not detected" —
// never an exception, never a blocked launch.

// Returns the value of `{arch}.nextn_predict_layers` from the GGUF
// metadata, or 0 if the key is absent, the file is unreadable, or
// the header is malformed.  A value > 0 means the metadata advertises
// embedded multi-token-prediction (MTP) layers.  This makes the model
// a candidate for `--spec-type draft-mtp`; successful llama-server
// startup remains the final compatibility check.
//
// `ggufPathUtf8` is a UTF-8 path (pass wxString::ToUTF8().data());
// on Windows it is widened internally so non-ASCII model folders
// work, matching the CreateProcessW conventions elsewhere.
int GgufNextnPredictLayers(const std::string& ggufPathUtf8);

// ── Split models (llama.cpp gguf-split naming) ──────────────────
// "<prefix>-00001-of-00002.gguf".  Works on a bare filename or a full
// path (the prefix then carries the folder).  Case-insensitive on the
// ".gguf" and "-of-" parts, as Windows filenames are.
struct GgufSplitName {
    bool        isSplit = false;
    int         index   = 0;    // 1-based part number
    int         count   = 0;    // total parts
    std::string prefix;         // everything before "-NNNNN-of-MMMMM"
    std::string tail;           // "-of-MMMMM" exactly as written
    std::string ext;            // ".gguf" exactly as written
};
GgufSplitName ParseGgufSplitName(const std::string& nameUtf8);

// Every part path of the split set `pathUtf8` belongs to, part 1
// first.  A non-split path returns just itself.  Does not check
// which parts exist on disk.
std::vector<std::string> GgufSplitPartPaths(const std::string& pathUtf8);

// True when any tensor name in the model contains `needle`.  For a
// split model, pass any part; every part's tensor table is checked
// (a missing or unreadable part is skipped, not an error).  Same
// failure philosophy as above: any parse problem reads as "absent".
//
// Used to detect Qwen4-class per-layer n-gram embedding tables
// ("per_layer_token_embd"), which must stay off the GPU.
bool GgufAnyTensorNameContains(const std::string& ggufPathUtf8,
                               const std::string& needle);

// The model's built-in chat template (`tokenizer.chat_template`), or ""
// when absent or unreadable.  For a split model pass part 1, which
// carries the metadata.  Same failure philosophy as above.
std::string GgufChatTemplate(const std::string& ggufPathUtf8);

// reasoning_effort values the model's chat template accepts, parsed by
// lb_reasoning::ParseTemplateEffortLevels (Qwen4: xhigh, high, low,
// off).  Empty when the template declares none.  Read once per path and
// size, then cached for the process: the request builder calls this on
// every local send.  Thread-safe.
std::vector<std::string> GgufTemplateEffortLevels(const std::string& ggufPathUtf8);
