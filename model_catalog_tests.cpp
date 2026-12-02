// model_catalog_tests.cpp -- standalone checks for model_catalog.h.
// Build (Windows): cl /std:c++17 /EHsc model_catalog_tests.cpp PocoJSON.lib PocoFoundation.lib
// Build (g++):     g++ -std=c++17 -I . model_catalog_tests.cpp -lPocoJSON -lPocoFoundation
#include "model_catalog.h"
#include <cstdio>

static int g_fail = 0;
static int g_pass = 0;
static void T(bool ok, const char* what)
{
    if (ok) { ++g_pass; return; }
    ++g_fail;
    std::printf("FAIL: %s\n", what);
}

static std::string Doc(const std::string& entries, int schema = 1)
{
    return "{\"schema\":" + std::to_string(schema) + ",\"models\":[" + entries + "]}";
}

static const std::string kGood =
    "{\"name\":\"Qwen 3.8 27B\",\"tag\":\"Top All-Rounder\","
    "\"description\":\"Alibaba's latest.\",\"author\":\"bartowski\","
    "\"repo\":\"Qwen3.8-27B-GGUF\",\"file\":\"Qwen3.8-27B-Q4_K_M.gguf\","
    "\"sizeBytes\":17400000000,\"mmproj\":\"mmproj-Qwen3.8-27B-f16.gguf\","
    "\"mmprojSizeBytes\":928000000}";

static std::string With(const std::string& key, const std::string& value)
{
    // Replace or add one field of kGood.
    std::string e = kGood;
    const std::string k = "\"" + key + "\":";
    size_t p = e.find(k);
    if (p == std::string::npos) {
        e.insert(e.size() - 1, "," + k + value);
        return e;
    }
    size_t v = p + k.size();
    size_t end = v;
    if (e[v] == '"') end = e.find('"', v + 1) + 1;
    else while (end < e.size() && e[end] != ',' && e[end] != '}') ++end;
    e.replace(v, end - v, value);
    return e;
}

static std::string Without(const std::string& key)
{
    std::string e = kGood;
    const std::string k = ",\"" + key + "\":";
    size_t p = e.find(k);
    if (p == std::string::npos) return e;
    size_t v = p + k.size();
    size_t end = v;
    if (e[v] == '"') end = e.find('"', v + 1) + 1;
    else while (end < e.size() && e[end] != ',' && e[end] != '}') ++end;
    e.erase(p, end - p);
    return e;
}

static bool Accepts(const std::string& entry, const std::string& ver = "0.1.30")
{
    auto r = lb_model_catalog::Parse(Doc(entry), ver);
    return r.ok && r.models.size() == 1;
}

int main()
{
    using namespace lb_model_catalog;

    // ── Versions ────────────────────────────────────────────────
    T(CompareVersions("0.1.30", "0.1.29") > 0, "0.1.30 > 0.1.29");
    T(CompareVersions("0.1.9", "0.1.10") < 0, "numeric not lexical");
    T(CompareVersions("v0.1.30", "0.1.30") == 0, "leading v ignored");
    T(CompareVersions("0.2", "0.2.0") == 0, "missing parts are zero");
    T(CompareVersions("1.0.0-beta", "1.0.0") == 0, "pre-release tag ignored");

    // ── Names ───────────────────────────────────────────────────
    T(IsSafeName("Qwen3.8-27B-GGUF"), "normal repo name");
    T(!IsSafeName("../evil"), "dot-dot rejected");
    T(!IsSafeName("a/b"), "slash rejected");
    T(!IsSafeName("a\\b"), "backslash rejected");
    T(!IsSafeName(".hidden"), "leading dot rejected");
    T(!IsSafeName("-x"), "leading dash rejected");
    T(!IsSafeName("a?b=c"), "query chars rejected");
    T(!IsSafeName("a%2Fb"), "percent rejected");
    T(!IsSafeName(""), "empty rejected");
    T(IsGgufName("x.GGUF"), "case-insensitive .gguf");
    T(!IsGgufName(".gguf"), "bare .gguf rejected");
    T(!IsGgufName("model.exe"), "non-gguf rejected");
    T(!IsGgufName("model.gguf.exe"), "gguf in middle rejected");

    // ── Sizes ───────────────────────────────────────────────────
    T(FormatSize(17400000000LL) == "17.4 GB", "17.4 GB");
    T(FormatSize(800000000LL) == "0.8 GB", "0.8 GB");
    T(FormatSize(3460000000LL) == "3.5 GB", "3.46 rounds to 3.5");
    T(FormatSize(122000000LL) == "0.1 GB", "projector 0.1 GB");
    T(FormatSize(40000000LL) == "40 MB", "small file in MB");

    // ── Whole documents ─────────────────────────────────────────
    {
        auto r = Parse(Doc(kGood), "0.1.30");
        T(r.ok && r.models.size() == 1, "good entry parses");
        if (r.ok) {
            const auto& m = r.models[0];
            T(m.displayName == "Qwen 3.8 27B" && m.repo == "Qwen3.8-27B-GGUF", "fields copied");
            T(m.sizeDisplay == "17.4 GB" && m.mmprojSizeDisplay == "0.9 GB", "sizes formatted");
            T(!m.firstRunStarter, "starter defaults false");
        }
    }
    T(!Parse("", "0.1.30").ok, "empty document");
    T(!Parse("not json", "0.1.30").ok, "garbage");
    T(!Parse("[1,2]", "0.1.30").ok, "array top level");
    T(!Parse("{\"models\":[" + kGood + "]}", "0.1.30").ok, "missing schema");
    T(!Parse(Doc(kGood, 2), "0.1.30").ok, "newer schema refused");
    T(!Parse(Doc(kGood, 0), "0.1.30").ok, "schema 0 refused");
    T(!Parse("{\"schema\":1}", "0.1.30").ok, "missing models");
    T(!Parse(Doc(""), "0.1.30").ok, "empty models array");
    T(!Parse(Doc("{\"name\":\"x\"}"), "0.1.30").ok, "only bad entries -> not ok");
    T(!Parse(std::string(lb_model_catalog::kMaxBodyBytes + 1, ' '), "0.1.30").ok, "oversize body");
    {
        std::string many;
        for (int i = 0; i < 41; ++i) {
            if (i) many += ",";
            many += With("file", "\"m" + std::to_string(i) + ".gguf\"");
        }
        T(!Parse(Doc(many), "0.1.30").ok, "more than 40 entries refused");
    }

    // ── Per-field validation ────────────────────────────────────
    T(!Accepts(With("author", "\"someone-else\"")), "author not allowed");
    T(Accepts(With("author", "\"ggml-org\"")), "ggml-org allowed");
    T(!Accepts(With("repo", "\"../../x\"")), "repo traversal");
    T(!Accepts(With("repo", "\"a/b\"")), "repo slash");
    T(!Accepts(With("file", "\"evil.exe\"")), "file not gguf");
    T(!Accepts(With("file", "\"../x.gguf\"")), "file traversal");
    T(!Accepts(With("file", "\"sub/x.gguf\"")), "file subfolder");
    T(!Accepts(With("sizeBytes", "0")), "zero size");
    T(!Accepts(With("sizeBytes", "-5")), "negative size");
    T(!Accepts(With("sizeBytes", "\"17\"")), "string size");
    T(!Accepts(With("sizeBytes", "1.5")), "fractional size");
    T(Accepts(With("sizeBytes", "1.74e10")), "integral double size ok");
    T(!Accepts(With("sizeBytes", "9000000000000")), "absurd size");
    T(!Accepts(With("name", "\"\"")), "empty name");
    T(!Accepts(With("name", "\"a\\nb\"")), "control char in name");
    T(!Accepts(With("name", "\"" + std::string(61, 'x') + "\"")), "name too long");
    T(Accepts(With("tag", "\"Fast & Powerful\"")), "ampersand tag ok");
    T(Accepts(With("description", "\"Multimodal \xe2\x80\x94 vision\"")), "UTF-8 dash ok");
    T(!Accepts(Without("tag")), "missing tag");
    T(!Accepts(With("mmproj", "\"Qwen3.8-27B-Q4_K_M.gguf\"")), "mmproj same as file");
    T(!Accepts(Without("mmprojSizeBytes")), "mmproj without size");
    {
        std::string textOnly = Without("mmproj");
        T(!Accepts(textOnly), "size without mmproj");   // mmprojSizeBytes still present
    }
    {
        std::string e = kGood;
        e = e.substr(0, e.find(",\"mmproj\"")) + "}";
        T(Accepts(e), "text-only entry ok");
    }
    T(!Accepts(With("starter", "\"yes\"")), "starter must be bool");
    T(Accepts(With("starter", "true")), "starter true ok");

    // ── minAppVersion ───────────────────────────────────────────
    {
        auto r = Parse(Doc(With("minAppVersion", "\"0.1.31\"")), "0.1.30");
        T(!r.ok && r.hiddenForVersion == 1, "newer minApp hidden");
        auto r2 = Parse(Doc(With("minAppVersion", "\"0.1.30\"") + "," +
                            With("file", "\"other.gguf\"")), "0.1.30");
        T(r2.ok && r2.models.size() == 2, "equal minApp shown");
        auto r3 = Parse(Doc(kGood + "," +
                            With("file", "\"b.gguf\"").insert(1, "\"minAppVersion\":\"0.1.1\",")), "");
        T(r3.ok && r3.models.size() == 1 && r3.hiddenForVersion == 1,
          "unknown app version hides minApp entries");
        T(!Accepts(With("minAppVersion", "\"latest; rm\"")), "junk minApp refused");
    }

    // ── Mixed list: bad entries skipped, good kept ──────────────
    {
        auto r = Parse(Doc(kGood + "," + With("author", "\"evil\"") + "," +
                           With("file", "\"second.gguf\"")), "0.1.30");
        T(r.ok && r.models.size() == 2 && r.warnings.size() == 1, "bad entry skipped, rest kept");
    }
    {
        auto r = Parse(Doc(kGood + "," + kGood), "0.1.30");
        T(r.ok && r.models.size() == 1 && r.warnings.size() == 1, "duplicate file skipped");
    }
    {
        auto r = Parse(Doc(With("starter", "true") + "," +
                           With("file", "\"b.gguf\"").insert(1, "\"starter\":true,")), "0.1.30");
        T(r.ok && r.models.size() == 2 && r.models[0].firstRunStarter &&
          !r.models[1].firstRunStarter, "only first starter kept");
    }
    {
        auto r = Parse(Doc(With("extra", "{\"x\":1}")), "0.1.30");
        T(r.ok, "unknown fields ignored");
        auto r2 = Parse("{\"schema\":1,\"updated\":\"2026-12-02\",\"models\":[" + kGood + "]}", "0.1.30");
        T(r2.ok, "unknown top-level fields ignored");
    }

    // ── SameList ────────────────────────────────────────────────
    {
        auto a = Parse(Doc(kGood), "0.1.30").models;
        auto b = a;
        T(SameList(a, b), "same list");
        b[0].tag = "Other";
        T(!SameList(a, b), "different tag");
    }

    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
