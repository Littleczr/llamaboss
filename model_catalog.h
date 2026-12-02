#pragma once
// model_catalog.h
//
// The curated "Download Models" catalog: the entry struct, plus the parser
// and validator for the remote copy at https://llamaboss.com/catalog.json.
//
// Why a remote copy: the model list changes more often than the app does
// (a new Qwen, a renamed HuggingFace repo).  The app ships a built-in list
// (ModelDownloaderDialog::kModels) and, when the dialog opens, fetches the
// site's catalog in the background.  A valid catalog is cached in the data
// folder and replaces the built-in list; anything invalid is ignored and the
// last good list stays.
//
// Trust model -- the catalog only NAMES files, it never supplies URLs:
//   * the download URL is still built in the app:
//       https://huggingface.co/<author>/<repo>/resolve/main/<file>
//   * <author> must be on kAllowedAuthors (compiled in), so an edited
//     catalog cannot point users at an arbitrary uploader or website
//   * <repo> and <file> are plain names: [A-Za-z0-9._-], no "..", no
//     leading dot or dash, so they can't escape the URL path or the
//     models folder; files must end in .gguf
//   * an entry can require a minimum app version ("minAppVersion"), so a
//     model that needs a newer bundled llama.cpp is hidden from older apps
//
// Portable on purpose: std + Poco::JSON only (no wx, no Win32), so the Mac
// build and the standalone test (model_catalog_tests.cpp) use it as is.

#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <Poco/Dynamic/Var.h>
#include <Poco/Exception.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// ── Catalog entry ────────────────────────────────────────────────
struct DownloadableModel
{
    std::string displayName;   // "Gemma 3 12B"
    std::string tag;           // "Recommended" / "Fast" / etc.
    std::string description;   // one-line blurb shown under the name
    std::string author;        // HuggingFace author slug
    std::string repo;          // HuggingFace repo slug
    std::string filename;      // exact GGUF filename to download
    std::string sizeDisplay;   // "7.8 GB" (shown in UI)
    long long   sizeBytes;     // approximate, used for progress bar

    // ── Optional vision projector (mmproj) ───────────────────────
    // If the model is vision-capable, populate mmprojFilename with the
    // projector's .gguf filename in the same HF repo. When non-empty
    // and we're in casual mode, the downloader will pull the projector
    // immediately after the main weights and save both in the bundle
    // folder — so vision works out of the box with zero user knowledge
    // of what an mmproj is. Leave empty for text-only models.
    std::string mmprojFilename;
    std::string mmprojSizeDisplay;  // "0.8 GB" — shown in status text
    long long   mmprojSizeBytes = 0;

    // ── First-run starter flag ───────────────────────────────────
    // When true, this entry is the recommended starter model for
    // brand-new users. In first-run mode the downloader reorders it
    // to the top of the list and renders a "Start here" badge next
    // to its name. Exactly one catalog entry should carry this flag.
    bool firstRunStarter = false;
};

namespace lb_model_catalog {

// Where the remote catalog lives.  Astro serves public/ at the site root,
// so the site's public/catalog.json is published here (next to version.json).
inline const char* kHost = "llamaboss.com";
inline const char* kPath = "/catalog.json";

// Highest catalog format this build understands.  Adding optional fields
// does NOT need a bump (unknown fields are ignored); bump only for a change
// an older app would misread, and keep publishing a schema-1 file until
// old apps no longer matter.
constexpr int kSchemaVersion = 1;

constexpr std::size_t kMaxBodyBytes  = 512 * 1024;
constexpr std::size_t kMaxEntries    = 40;
constexpr long long   kMaxModelBytes = 2'000'000'000'000LL;   // 2 TB sanity cap

// HuggingFace uploaders the catalog may name.  Adding one needs an app
// release on purpose: this list is what stops an edited catalog from
// sending users to an arbitrary uploader.
inline const std::vector<std::string>& AllowedAuthors()
{
    static const std::vector<std::string> k = {
        "bartowski", "ggml-org", "unsloth",
    };
    return k;
}

// ── Running app version (for minAppVersion) ──────────────────────
// Set once at startup (MyFrame ctor).  Empty = unknown, in which case
// entries that carry a minAppVersion are hidden (fail closed).
inline std::mutex& VersionMutex() { static std::mutex m; return m; }
inline std::string& VersionSlot() { static std::string v; return v; }

inline void SetAppVersion(const std::string& v)
{
    std::lock_guard<std::mutex> lock(VersionMutex());
    VersionSlot() = v;
}

inline std::string GetAppVersion()
{
    std::lock_guard<std::mutex> lock(VersionMutex());
    return VersionSlot();
}

// ── Helpers ──────────────────────────────────────────────────────

// Numeric core of a version ("v0.1.30-beta+x" -> {0,1,30}).
inline std::vector<long> VersionParts(std::string v)
{
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    const std::size_t cut = v.find_first_of("-+");
    if (cut != std::string::npos) v.erase(cut);
    std::vector<long> parts;
    std::string cur;
    for (std::size_t i = 0; i <= v.size(); ++i) {
        if (i == v.size() || v[i] == '.') {
            parts.push_back(cur.empty() ? 0 : std::atol(cur.c_str()));
            cur.clear();
        } else if (v[i] >= '0' && v[i] <= '9') {
            if (cur.size() < 9) cur.push_back(v[i]);
        }
    }
    return parts;
}

// <0: a older, 0: same, >0: a newer.  Missing parts count as 0.
inline int CompareVersions(const std::string& a, const std::string& b)
{
    const auto pa = VersionParts(a), pb = VersionParts(b);
    const std::size_t n = pa.size() > pb.size() ? pa.size() : pb.size();
    for (std::size_t i = 0; i < n; ++i) {
        const long x = i < pa.size() ? pa[i] : 0;
        const long y = i < pb.size() ? pb[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

inline bool LooksLikeVersion(const std::string& v)
{
    if (v.empty() || v.size() > 32) return false;
    bool digit = false;
    for (char c : v) {
        if (c >= '0' && c <= '9') { digit = true; continue; }
        if (c == '.' || c == 'v' || c == 'V' || c == '-' || c == '+' ||
            std::isalpha(static_cast<unsigned char>(c)))
            continue;
        return false;
    }
    return digit;
}

// Plain path-safe name: [A-Za-z0-9._-], 1..200 chars, no "..", no leading
// '.' or '-'.  Used for repo and file names.
inline bool IsSafeName(const std::string& s)
{
    if (s.empty() || s.size() > 200) return false;
    if (s[0] == '.' || s[0] == '-') return false;
    if (s.find("..") != std::string::npos) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

inline std::string Lower(std::string s)
{
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline bool IsGgufName(const std::string& s)
{
    if (!IsSafeName(s) || s.size() <= 5) return false;
    return Lower(s.substr(s.size() - 5)) == ".gguf";
}

inline bool IsAllowedAuthor(const std::string& a)
{
    for (const auto& x : AllowedAuthors())
        if (x == a) return true;
    return false;
}

// Display text: valid-looking UTF-8 without control characters, 1..max bytes.
inline bool IsCleanText(const std::string& s, std::size_t maxBytes)
{
    if (s.empty() || s.size() > maxBytes) return false;
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7f) return false;
    return true;
}

// Decimal GB with one decimal, matching the built-in list ("17.4 GB").
// Under 0.1 GB shows whole MB.
inline std::string FormatSize(long long bytes)
{
    char buf[32];
    if (bytes < 50'000'000LL) {
        std::snprintf(buf, sizeof(buf), "%lld MB",
                      (bytes + 500'000LL) / 1'000'000LL);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f GB",
                      static_cast<double>(bytes) / 1e9);
    }
    return buf;
}

// ── Parsing ──────────────────────────────────────────────────────

struct ParseResult
{
    bool                           ok = false;
    std::string                    error;      // set when !ok
    std::vector<DownloadableModel> models;     // usable entries, catalog order
    std::vector<std::string>       warnings;   // skipped entries and why
    int                            hiddenForVersion = 0;
};

namespace detail {

inline bool GetString(const Poco::JSON::Object::Ptr& o, const char* key,
                      std::string& out, bool required)
{
    if (!o->has(key)) return !required;
    const Poco::Dynamic::Var v = o->get(key);
    if (v.isEmpty()) return !required;
    if (!v.isString()) return false;
    out = v.convert<std::string>();
    return true;
}

// Whole-number byte count; accepts JSON integers and integral doubles.
inline bool GetBytes(const Poco::JSON::Object::Ptr& o, const char* key,
                     long long& out, bool required)
{
    if (!o->has(key)) return !required;
    const Poco::Dynamic::Var v = o->get(key);
    if (v.isEmpty()) return !required;
    try {
        if (v.isInteger()) {
            out = v.convert<long long>();
        } else if (v.isNumeric()) {
            const double d = v.convert<double>();
            if (d != static_cast<double>(static_cast<long long>(d))) return false;
            out = static_cast<long long>(d);
        } else {
            return false;
        }
    } catch (const Poco::Exception&) {
        return false;
    }
    return out > 0 && out <= kMaxModelBytes;
}

} // namespace detail

// Parse and validate a catalog document.  `appVersion` gates minAppVersion
// (empty = unknown -> such entries are hidden).  Bad entries are skipped
// with a warning; the catalog as a whole fails only when the document is
// unusable (not JSON, wrong shape, newer schema, or no usable entries).
inline ParseResult Parse(const std::string& json, const std::string& appVersion)
{
    ParseResult r;
    if (json.empty())                 { r.error = "empty document"; return r; }
    if (json.size() > kMaxBodyBytes)  { r.error = "document too large"; return r; }

    Poco::JSON::Object::Ptr root;
    try {
        Poco::JSON::Parser parser;
        const Poco::Dynamic::Var v = parser.parse(json);
        if (v.type() != typeid(Poco::JSON::Object::Ptr)) {
            r.error = "top level is not an object";
            return r;
        }
        root = v.extract<Poco::JSON::Object::Ptr>();
    } catch (const Poco::Exception& ex) {
        r.error = "not valid JSON: " + ex.displayText();
        return r;
    } catch (const std::exception& ex) {
        r.error = std::string("not valid JSON: ") + ex.what();
        return r;
    }
    if (!root) { r.error = "top level is not an object"; return r; }

    long long schema = 0;
    try {
        if (!root->has("schema") || !root->get("schema").isInteger()) {
            r.error = "missing integer \"schema\"";
            return r;
        }
        schema = root->get("schema").convert<long long>();
    } catch (const Poco::Exception&) {
        r.error = "bad \"schema\"";
        return r;
    }
    if (schema < 1 || schema > kSchemaVersion) {
        r.error = "unsupported schema " + std::to_string(schema);
        return r;
    }

    Poco::JSON::Array::Ptr arr = root->getArray("models");
    if (!arr) { r.error = "missing \"models\" array"; return r; }
    if (arr->size() > kMaxEntries) {
        r.error = "too many entries (" + std::to_string(arr->size()) + ")";
        return r;
    }

    std::set<std::string> seenFiles;
    bool starterTaken = false;

    for (std::size_t i = 0; i < arr->size(); ++i) {
        const std::string where = "entry " + std::to_string(i + 1);
        Poco::JSON::Object::Ptr o = arr->getObject(static_cast<unsigned>(i));
        if (!o) { r.warnings.push_back(where + ": not an object"); continue; }

        DownloadableModel m;
        std::string minApp;
        bool starter = false;

        try {
            if (!detail::GetString(o, "name", m.displayName, true) ||
                !IsCleanText(m.displayName, 60)) {
                r.warnings.push_back(where + ": bad \"name\""); continue;
            }
            const std::string label = where + " (" + m.displayName + ")";
            if (!detail::GetString(o, "tag", m.tag, true) || !IsCleanText(m.tag, 40)) {
                r.warnings.push_back(label + ": bad \"tag\""); continue;
            }
            if (!detail::GetString(o, "description", m.description, true) ||
                !IsCleanText(m.description, 200)) {
                r.warnings.push_back(label + ": bad \"description\""); continue;
            }
            if (!detail::GetString(o, "author", m.author, true) ||
                !IsAllowedAuthor(m.author)) {
                r.warnings.push_back(label + ": \"author\" is not on the app's allowed list"); continue;
            }
            if (!detail::GetString(o, "repo", m.repo, true) || !IsSafeName(m.repo)) {
                r.warnings.push_back(label + ": bad \"repo\""); continue;
            }
            if (!detail::GetString(o, "file", m.filename, true) || !IsGgufName(m.filename)) {
                r.warnings.push_back(label + ": \"file\" must be a plain .gguf name"); continue;
            }
            if (!detail::GetBytes(o, "sizeBytes", m.sizeBytes, true)) {
                r.warnings.push_back(label + ": bad \"sizeBytes\""); continue;
            }
            if (!detail::GetString(o, "mmproj", m.mmprojFilename, false)) {
                r.warnings.push_back(label + ": bad \"mmproj\""); continue;
            }
            if (!m.mmprojFilename.empty()) {
                if (!IsGgufName(m.mmprojFilename) ||
                    Lower(m.mmprojFilename) == Lower(m.filename)) {
                    r.warnings.push_back(label + ": \"mmproj\" must be a different plain .gguf name"); continue;
                }
                if (!detail::GetBytes(o, "mmprojSizeBytes", m.mmprojSizeBytes, true)) {
                    r.warnings.push_back(label + ": \"mmproj\" needs a valid \"mmprojSizeBytes\""); continue;
                }
            } else if (o->has("mmprojSizeBytes")) {
                r.warnings.push_back(label + ": \"mmprojSizeBytes\" without \"mmproj\""); continue;
            }
            if (o->has("starter")) {
                const Poco::Dynamic::Var sv = o->get("starter");
                if (!sv.isBoolean()) {
                    r.warnings.push_back(label + ": \"starter\" must be true or false"); continue;
                }
                starter = sv.convert<bool>();
            }
            if (!detail::GetString(o, "minAppVersion", minApp, false) ||
                (!minApp.empty() && !LooksLikeVersion(minApp))) {
                r.warnings.push_back(label + ": bad \"minAppVersion\""); continue;
            }

            const std::string key = Lower(m.filename);
            if (seenFiles.count(key)) {
                r.warnings.push_back(label + ": duplicate \"file\""); continue;
            }

            if (!minApp.empty() &&
                (appVersion.empty() || CompareVersions(appVersion, minApp) < 0)) {
                ++r.hiddenForVersion;
                continue;   // valid, just not for this app version
            }
            seenFiles.insert(key);
        } catch (const Poco::Exception& ex) {
            r.warnings.push_back(where + ": " + ex.displayText());
            continue;
        }

        m.sizeDisplay = FormatSize(m.sizeBytes);
        if (!m.mmprojFilename.empty())
            m.mmprojSizeDisplay = FormatSize(m.mmprojSizeBytes);
        // Only the first starter counts; the dialog expects at most one.
        m.firstRunStarter = starter && !starterTaken;
        if (m.firstRunStarter) starterTaken = true;
        r.models.push_back(std::move(m));
    }

    if (r.models.empty()) {
        r.error = "no usable entries";
        return r;
    }
    r.ok = true;
    return r;
}

// Same list for display purposes (order and every field the UI or the
// download uses).  Lets the dialog skip a needless rebuild.
inline bool SameList(const std::vector<DownloadableModel>& a,
                     const std::vector<DownloadableModel>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto& x = a[i];
        const auto& y = b[i];
        if (x.displayName != y.displayName || x.tag != y.tag ||
            x.description != y.description || x.author != y.author ||
            x.repo != y.repo || x.filename != y.filename ||
            x.sizeDisplay != y.sizeDisplay || x.sizeBytes != y.sizeBytes ||
            x.mmprojFilename != y.mmprojFilename ||
            x.mmprojSizeDisplay != y.mmprojSizeDisplay ||
            x.mmprojSizeBytes != y.mmprojSizeBytes ||
            x.firstRunStarter != y.firstRunStarter)
            return false;
    }
    return true;
}

} // namespace lb_model_catalog
