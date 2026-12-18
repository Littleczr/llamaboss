// gguf_metadata.cpp
//
// Minimal GGUF v2/v3 metadata reader.  Walks the KV region of the
// header looking for `{arch}.nextn_predict_layers` and returns its
// integer value; GgufAnyTensorNameContains walks on into the tensor
// info table to match tensor names (across every part of a split
// model).  Everything else is skipped by type — including
// the tokenizer vocabulary arrays, which is why string arrays must
// be skipped element-by-element (each element carries its own u64
// length prefix; there is no aggregate byte count to seek past).
//
// GGUF layout (v2/v3, little-endian):
//   u32  magic 'GGUF' (0x46554747)
//   u32  version (2 or 3)
//   u64  tensor_count
//   u64  metadata_kv_count
//   then metadata_kv_count of:
//     string key            (u64 len + bytes)
//     u32    value_type
//     value                 (type-dependent)
//
// Value types:
//   0 u8   1 i8   2 u16   3 i16   4 u32   5 i32   6 f32
//   7 bool(1B)    8 string(u64+bytes)
//   9 array(u32 elem_type + u64 count + elems)
//   10 u64  11 i64  12 f64

#include "gguf_metadata.h"

#include "lb_windows.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>

#include "reasoning_policy.h"   // ParseTemplateEffortLevels

namespace {

// ── Sanity caps ─────────────────────────────────────────────────
// A corrupt or truncated file must not turn into a multi-gigabyte
// read loop on the launch path.  Real models sit far below all of
// these (typical kv_count is 25-60; the largest strings are chat
// templates at a few tens of KB; vocab arrays run to ~150k-300k
// elements).
constexpr uint64_t kMaxKvCount            = 4096;
constexpr uint64_t kMaxKeyLen             = 65535;             // GGUF spec limit
constexpr uint64_t kMaxStringLen          = 64ull * 1024 * 1024; // 64 MB
constexpr uint64_t kMaxFixedArrayCount    = 64ull * 1024 * 1024; // seek-only
constexpr uint64_t kMaxVariableArrayCount = 2ull * 1024 * 1024;  // walked entries
constexpr int      kMaxArrayDepth         = 4;                    // spec allows nesting

enum GgufType : uint32_t {
    GGUF_U8 = 0, GGUF_I8, GGUF_U16, GGUF_I16, GGUF_U32, GGUF_I32,
    GGUF_F32, GGUF_BOOL, GGUF_STRING, GGUF_ARRAY,
    GGUF_U64, GGUF_I64, GGUF_F64,
};

// Fixed on-disk size for scalar types; 0 = variable (string/array).
int ScalarSize(uint32_t t)
{
    switch (t) {
        case GGUF_U8: case GGUF_I8: case GGUF_BOOL:   return 1;
        case GGUF_U16: case GGUF_I16:                 return 2;
        case GGUF_U32: case GGUF_I32: case GGUF_F32:  return 4;
        case GGUF_U64: case GGUF_I64: case GGUF_F64:  return 8;
        default:                                      return 0;
    }
}

bool ReadRaw(std::ifstream& f, void* dst, size_t n)
{
    f.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
    return f.good();
}

bool ReadU32(std::ifstream& f, uint32_t& v) { return ReadRaw(f, &v, 4); }
bool ReadU64(std::ifstream& f, uint64_t& v) { return ReadRaw(f, &v, 8); }

bool SkipBytes(std::ifstream& f, uint64_t n)
{
    f.seekg(static_cast<std::streamoff>(n), std::ios::cur);
    // seekg past EOF doesn't fail until the next read, so probe.
    return f.good() && f.peek() != std::char_traits<char>::eof();
}

// Skip one value of the given type.  `depth` guards nested arrays.
bool SkipValue(std::ifstream& f, uint32_t type, int depth)
{
    if (int sz = ScalarSize(type); sz > 0)
        return SkipBytes(f, static_cast<uint64_t>(sz));

    if (type == GGUF_STRING) {
        uint64_t len = 0;
        if (!ReadU64(f, len) || len > kMaxStringLen) return false;
        return len == 0 || SkipBytes(f, len);
    }

    if (type == GGUF_ARRAY) {
        if (depth >= kMaxArrayDepth) return false;
        uint32_t elemType = 0;
        uint64_t count    = 0;
        if (!ReadU32(f, elemType) || !ReadU64(f, count)) return false;

        if (int sz = ScalarSize(elemType); sz > 0) {
            if (count > kMaxFixedArrayCount) return false;
            return count == 0 ||
                   SkipBytes(f, count * static_cast<uint64_t>(sz));
        }

        // Variable-size elements (strings, nested arrays): no
        // aggregate length exists — walk them one by one.  Keep a
        // much tighter cap than fixed arrays so a corrupt file cannot
        // force millions of per-element reads on the launch thread.
        if (elemType != GGUF_STRING && elemType != GGUF_ARRAY) return false;
        if (count > kMaxVariableArrayCount) return false;
        for (uint64_t i = 0; i < count; ++i)
            if (!SkipValue(f, elemType, depth + 1)) return false;
        return true;
    }

    return false;   // unknown type → treat file as unparseable
}

// Read an integer-typed value into `out`.  Returns false for
// non-integer types (the caller then falls back to SkipValue).
bool ReadIntValue(std::ifstream& f, uint32_t type, int64_t& out)
{
    switch (type) {
        case GGUF_U8:  { uint8_t  v; if (!ReadRaw(f, &v, 1)) return false; out = v; return true; }
        case GGUF_I8:  { int8_t   v; if (!ReadRaw(f, &v, 1)) return false; out = v; return true; }
        case GGUF_U16: { uint16_t v; if (!ReadRaw(f, &v, 2)) return false; out = v; return true; }
        case GGUF_I16: { int16_t  v; if (!ReadRaw(f, &v, 2)) return false; out = v; return true; }
        case GGUF_U32: { uint32_t v; if (!ReadRaw(f, &v, 4)) return false; out = v; return true; }
        case GGUF_I32: { int32_t  v; if (!ReadRaw(f, &v, 4)) return false; out = v; return true; }
        case GGUF_U64: { uint64_t v; if (!ReadRaw(f, &v, 8)) return false; out = static_cast<int64_t>(v); return true; }
        case GGUF_I64: { int64_t  v; if (!ReadRaw(f, &v, 8)) return false; out = v; return true; }
        default: return false;
    }
}

bool EndsWith(const std::string& s, const char* suffix)
{
    const size_t n = std::strlen(suffix);
    return s.size() >= n &&
           std::memcmp(s.data() + s.size() - n, suffix, n) == 0;
}

std::ifstream OpenBinary(const std::string& pathUtf8)
{
#ifdef _WIN32
    // Widen so non-ASCII model folders open correctly — the narrow
    // CRT open would route UTF-8 bytes through the ANSI code page.
    int wlen = MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1,
                                   nullptr, 0);
    if (wlen <= 0) return std::ifstream();
    std::wstring wpath(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1,
                        wpath.data(), wlen);
    wpath.resize(static_cast<size_t>(wlen) - 1);   // drop NUL
    return std::ifstream(wpath.c_str(), std::ios::binary);
#else
    return std::ifstream(pathUtf8.c_str(), std::ios::binary);
#endif
}

// Magic, version, tensor count, KV count.  False on anything off.
bool ReadHeader(std::ifstream& f, uint64_t& tensorCount, uint64_t& kvCount)
{
    uint32_t magic = 0, version = 0;
    if (!ReadU32(f, magic) || magic != 0x46554747u) return false;   // 'GGUF'
    if (!ReadU32(f, version) || version < 2 || version > 3) return false;
    if (!ReadU64(f, tensorCount) || !ReadU64(f, kvCount)) return false;
    return kvCount <= kMaxKvCount;
}

// Tensor info table (follows the KV region):
//   string name        (u64 len + bytes)
//   u32    n_dims
//   u64    dims[n_dims]
//   u32    ggml_type
//   u64    data offset
constexpr uint64_t kMaxTensorCount   = 1ull << 20;
constexpr uint64_t kMaxTensorNameLen = 4096;   // ggml caps names at 64
constexpr uint32_t kMaxTensorDims    = 8;      // ggml uses 4

// One file: true only if a tensor name containing `needle` was read.
bool FileHasTensorNameContaining(const std::string& pathUtf8,
                                 const std::string& needle)
{
    std::ifstream f = OpenBinary(pathUtf8);
    if (!f.is_open()) return false;

    uint64_t tensorCount = 0, kvCount = 0;
    if (!ReadHeader(f, tensorCount, kvCount)) return false;
    if (tensorCount > kMaxTensorCount) return false;

    std::string key;
    for (uint64_t i = 0; i < kvCount; ++i) {
        uint64_t keyLen = 0;
        if (!ReadU64(f, keyLen) || keyLen == 0 || keyLen > kMaxKeyLen) return false;
        key.resize(static_cast<size_t>(keyLen));
        if (!ReadRaw(f, key.data(), static_cast<size_t>(keyLen))) return false;
        uint32_t type = 0;
        if (!ReadU32(f, type)) return false;
        if (!SkipValue(f, type, 0)) return false;
    }

    std::string name;
    for (uint64_t i = 0; i < tensorCount; ++i) {
        uint64_t nameLen = 0;
        if (!ReadU64(f, nameLen) || nameLen == 0 || nameLen > kMaxTensorNameLen)
            return false;
        name.resize(static_cast<size_t>(nameLen));
        if (!ReadRaw(f, name.data(), static_cast<size_t>(nameLen))) return false;
        if (name.find(needle) != std::string::npos) return true;

        uint32_t nDims = 0;
        if (!ReadU32(f, nDims) || nDims > kMaxTensorDims) return false;
        // dims (u64 each) + ggml_type (u32) + offset (u64)
        if (!SkipBytes(f, static_cast<uint64_t>(nDims) * 8 + 4 + 8)) return false;
    }
    return false;
}

bool AllDigits(const std::string& s, size_t pos, size_t n)
{
    for (size_t i = pos; i < pos + n; ++i)
        if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

bool EqualsNoCaseAscii(const std::string& s, size_t pos, const char* lit)
{
    const size_t n = std::strlen(lit);
    if (pos + n > s.size()) return false;
    for (size_t i = 0; i < n; ++i) {
        char c = s[pos + i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != lit[i]) return false;
    }
    return true;
}

} // namespace

GgufSplitName ParseGgufSplitName(const std::string& name)
{
    // "<prefix>-NNNNN-of-MMMMM.gguf": 15-char marker + 5-char extension.
    GgufSplitName r;
    constexpr size_t kMarker = 15, kExt = 5;
    if (name.size() <= kMarker + kExt) return r;   // needs a non-empty prefix

    const size_t extPos = name.size() - kExt;
    const size_t m      = extPos - kMarker;        // start of "-NNNNN-of-MMMMM"
    if (!EqualsNoCaseAscii(name, extPos, ".gguf")) return r;
    if (name[m] != '-' || !EqualsNoCaseAscii(name, m + 6, "-of-")) return r;
    if (!AllDigits(name, m + 1, 5) || !AllDigits(name, m + 10, 5)) return r;

    const int index = std::stoi(name.substr(m + 1, 5));
    const int count = std::stoi(name.substr(m + 10, 5));
    if (index < 1 || count < 1 || index > count) return r;

    r.isSplit = true;
    r.index   = index;
    r.count   = count;
    r.prefix  = name.substr(0, m);
    r.tail    = name.substr(m + 6, 9);
    r.ext     = name.substr(extPos);
    return r;
}

std::vector<std::string> GgufSplitPartPaths(const std::string& pathUtf8)
{
    const GgufSplitName s = ParseGgufSplitName(pathUtf8);
    if (!s.isSplit) return { pathUtf8 };

    std::vector<std::string> parts;
    parts.reserve(static_cast<size_t>(s.count));
    for (int i = 1; i <= s.count; ++i) {
        char num[16];
        std::snprintf(num, sizeof(num), "%05d", i);
        parts.push_back(s.prefix + "-" + num + s.tail + s.ext);
    }
    return parts;
}

bool GgufAnyTensorNameContains(const std::string& ggufPathUtf8,
                               const std::string& needle)
{
    if (needle.empty()) return false;
    for (const std::string& part : GgufSplitPartPaths(ggufPathUtf8))
        if (FileHasTensorNameContaining(part, needle)) return true;
    return false;
}

std::string GgufChatTemplate(const std::string& ggufPathUtf8)
{
    std::ifstream f = OpenBinary(ggufPathUtf8);
    if (!f.is_open()) return std::string();

    uint64_t tensorCount = 0, kvCount = 0;
    if (!ReadHeader(f, tensorCount, kvCount)) return std::string();

    std::string key;
    for (uint64_t i = 0; i < kvCount; ++i) {
        uint64_t keyLen = 0;
        if (!ReadU64(f, keyLen) || keyLen == 0 || keyLen > kMaxKeyLen) return std::string();
        key.resize(static_cast<size_t>(keyLen));
        if (!ReadRaw(f, key.data(), static_cast<size_t>(keyLen))) return std::string();

        uint32_t type = 0;
        if (!ReadU32(f, type)) return std::string();

        if (type == GGUF_STRING && key == "tokenizer.chat_template") {
            uint64_t len = 0;
            if (!ReadU64(f, len) || len > kMaxStringLen) return std::string();
            std::string value(static_cast<size_t>(len), '\0');
            if (len > 0 && !ReadRaw(f, value.data(), static_cast<size_t>(len)))
                return std::string();
            return value;
        }

        if (!SkipValue(f, type, 0)) return std::string();
    }
    return std::string();   // no built-in template
}

std::vector<std::string> GgufTemplateEffortLevels(const std::string& ggufPathUtf8)
{
    // Keyed by path + file size, so a re-downloaded model at the same
    // path is read again.  Failures are cached too (as empty): a missing
    // or odd file must not be re-walked on every send.
    struct Entry { uint64_t size = 0; std::vector<std::string> levels; };
    static std::mutex mu;
    static std::map<std::string, Entry> cache;

    uint64_t size = 0;
    {
        std::ifstream f = OpenBinary(ggufPathUtf8);
        if (f.is_open()) {
            f.seekg(0, std::ios::end);
            const std::streamoff end = f.tellg();
            if (end > 0) size = static_cast<uint64_t>(end);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mu);
        auto it = cache.find(ggufPathUtf8);
        if (it != cache.end() && it->second.size == size) return it->second.levels;
    }
    Entry e;
    e.size = size;
    if (size > 0)
        e.levels = lb_reasoning::ParseTemplateEffortLevels(GgufChatTemplate(ggufPathUtf8));
    std::lock_guard<std::mutex> lock(mu);
    cache[ggufPathUtf8] = e;
    return e.levels;
}

int GgufNextnPredictLayers(const std::string& ggufPathUtf8)
{
    std::ifstream f = OpenBinary(ggufPathUtf8);
    if (!f.is_open()) return 0;

    uint64_t tensorCount = 0, kvCount = 0;
    if (!ReadHeader(f, tensorCount, kvCount)) return 0;

    std::string key;
    for (uint64_t i = 0; i < kvCount; ++i) {
        uint64_t keyLen = 0;
        if (!ReadU64(f, keyLen) || keyLen == 0 || keyLen > kMaxKeyLen) return 0;

        key.resize(static_cast<size_t>(keyLen));
        if (!ReadRaw(f, key.data(), static_cast<size_t>(keyLen))) return 0;

        uint32_t type = 0;
        if (!ReadU32(f, type)) return 0;

        if (EndsWith(key, ".nextn_predict_layers")) {
            int64_t v = 0;
            if (!ReadIntValue(f, type, v)) return 0;
            if (v < 0)  return 0;
            if (v > 64) return 0;   // implausible → distrust the file
            return static_cast<int>(v);
        }

        if (!SkipValue(f, type, 0)) return 0;
    }

    return 0;   // key absent — not an MTP model
}
