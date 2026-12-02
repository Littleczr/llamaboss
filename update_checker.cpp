//
// update_checker.cpp — see update_checker.h.
//
// Transport: WinHTTP (link winhttp.lib; pragma below handles MSVC).
// Parse:     Poco::JSON (already linked by the app).
//
#include "update_checker.h"

#include "lb_windows.h"
#ifdef _WIN32
#include <winhttp.h>

#pragma comment(lib, "winhttp.lib")
#else
#include "lb_ssl.h"
#include <Poco/Net/HTTPSClientSession.h>
#include <Poco/Net/HTTPRequest.h>
#include <Poco/Net/HTTPResponse.h>
#endif

namespace {

// ── Update manifest location ─────────────────────────────────────────
// Astro serves files in /public at the site root, so dropping
// version.json into the site's public/ folder publishes it here.
#ifdef _WIN32
const wchar_t* kHost = L"llamaboss.com";
const wchar_t* kPath = L"/version.json";
const wchar_t* kUserAgent = L"LlamaBoss-UpdateCheck";
#else
const char* kHost = "llamaboss.com";
const char* kPath = "/version.json";
const char* kUserAgent = "LlamaBoss-UpdateCheck";
#endif

// Network timeouts (ms): resolve / connect / send / receive.
const int kTimeoutMs = 8000;

// Split a version string into its numeric core components. Strips a leading
// 'v' and everything from the first '-' or '+' (pre-release / build metadata).
// IsNewer() compares this core first, then the pre-release identifiers
// (PrereleaseIds / ComparePrerelease) using Semantic Versioning precedence.
std::vector<int> CoreParts(std::string v)
{
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V'))
        v.erase(0, 1);

    const size_t cut = v.find_first_of("-+");
    if (cut != std::string::npos)
        v = v.substr(0, cut);

    std::vector<int> parts;
    std::string cur;
    for (char c : v) {
        if (c == '.') {
            parts.push_back(cur.empty() ? 0 : std::atoi(cur.c_str()));
            cur.clear();
        } else if (c >= '0' && c <= '9') {
            cur.push_back(c);
        }
        // stray characters are ignored
    }
    parts.push_back(cur.empty() ? 0 : std::atoi(cur.c_str()));
    return parts;
}

// Pre-release identifiers of a version string: "1.2.3-beta.2+win-x64" ->
// {"beta", "2"}.  Build metadata (from the first '+') is discarded FIRST,
// so a hyphen inside it ("+win-x64") is never mistaken for a pre-release.
// Empty for a normal release.
std::vector<std::string> PrereleaseIds(std::string v)
{
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V'))
        v.erase(0, 1);
    const size_t plus = v.find('+');
    if (plus != std::string::npos)
        v.erase(plus);
    std::vector<std::string> ids;
    const size_t dash = v.find('-');
    if (dash == std::string::npos)
        return ids;
    std::string cur;
    for (size_t i = dash + 1; i <= v.size(); ++i) {
        if (i == v.size() || v[i] == '.') {
            ids.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(v[i]);
        }
    }
    return ids;
}

bool AllDigits(const std::string& s)
{
    if (s.empty()) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    return true;
}

// Semantic Versioning precedence for two pre-release lists with the same
// numeric core.  <0: a is older, 0: same, >0: a is newer.
//   * no pre-release (a final release) beats any pre-release
//   * identifiers compare left to right: numeric ones numerically,
//     alphanumeric ones in ASCII order, numeric below alphanumeric
//   * if all shared identifiers are equal, the longer list is newer
int ComparePrerelease(const std::vector<std::string>& a,
                      const std::vector<std::string>& b)
{
    if (a.empty() || b.empty()) {
        if (a.empty() && b.empty()) return 0;
        return a.empty() ? 1 : -1;
    }
    const size_t n = a.size() < b.size() ? a.size() : b.size();
    for (size_t i = 0; i < n; ++i) {
        const bool an = AllDigits(a[i]);
        const bool bn = AllDigits(b[i]);
        if (an && bn) {
            // Compare digit strings without overflow: strip leading zeros,
            // then longer is larger, then lexical.
            const size_t az = a[i].find_first_not_of('0');
            const size_t bz = b[i].find_first_not_of('0');
            const std::string as = az == std::string::npos ? "0" : a[i].substr(az);
            const std::string bs = bz == std::string::npos ? "0" : b[i].substr(bz);
            if (as.size() != bs.size()) return as.size() < bs.size() ? -1 : 1;
            const int c = as.compare(bs);
            if (c != 0) return c < 0 ? -1 : 1;
        } else if (an != bn) {
            return an ? -1 : 1;
        } else {
            const int c = a[i].compare(b[i]);
            if (c != 0) return c < 0 ? -1 : 1;
        }
    }
    if (a.size() == b.size()) return 0;
    return a.size() < b.size() ? -1 : 1;
}

#ifdef _WIN32
// Blocking HTTPS GET via WinHTTP. Returns true on HTTP 200, filling 'body'.
// On failure returns false and fills 'error'.
bool HttpsGet(const wchar_t* host, const wchar_t* path,
              std::string& body, std::string& error)
{
    body.clear();
    error.clear();

    HINTERNET hSession = WinHttpOpen(
        kUserAgent,
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { error = "Could not initialize networking."; return false; }

    WinHttpSetTimeouts(hSession, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);

    HINTERNET hConnect = WinHttpConnect(
        hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        error = "Could not connect to llamaboss.com.";
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"GET", path,
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        error = "Could not build the update request.";
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    bool ok = false;
    do {
        if (!WinHttpSendRequest(hRequest,
                WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
            error = "Could not reach llamaboss.com (no connection?).";
            break;
        }
        if (!WinHttpReceiveResponse(hRequest, nullptr)) {
            error = "No response from llamaboss.com.";
            break;
        }

        // Status code.  If the status query itself fails, do not fall
        // through and parse the body as a successful manifest.
        DWORD status = 0, statusSize = sizeof(status);
        if (!WinHttpQueryHeaders(hRequest,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                WINHTTP_NO_HEADER_INDEX)) {
            error = "Could not read the update response status.";
            break;
        }
        if (status != 200) {
            error = "Update manifest returned HTTP " +
                    std::to_string(static_cast<int>(status)) + ".";
            break;
        }

        // Body.
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
                error = "Failed while reading the update manifest.";
                break;
            }
            if (avail == 0) { ok = true; break; }

            std::vector<char> buf(avail);
            DWORD read = 0;
            if (!WinHttpReadData(hRequest, buf.data(), avail, &read)) {
                error = "Failed while reading the update manifest.";
                break;
            }
            body.append(buf.data(), read);

            // Cap the manifest size defensively (~256 KB).
            if (body.size() > 256u * 1024u) {
                error = "Update manifest is unexpectedly large.";
                ok = false;
                break;
            }
        }
    } while (false);

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

#else
// Blocking HTTPS GET via Poco (shared TLS setup in lb_ssl). Returns true on
// HTTP 200, filling 'body'. On failure returns false and fills 'error'.
bool HttpsGet(const char* host, const char* path,
              std::string& body, std::string& error)
{
    body.clear();
    error.clear();
    try {
        lb::EnsureSSLInitialized();
        Poco::Net::HTTPSClientSession session(host, 443);
        session.setTimeout(Poco::Timespan(0, kTimeoutMs * 1000));
        Poco::Net::HTTPRequest req(Poco::Net::HTTPRequest::HTTP_GET, path,
                                   Poco::Net::HTTPMessage::HTTP_1_1);
        req.set("User-Agent", kUserAgent);
        session.sendRequest(req);
        Poco::Net::HTTPResponse resp;
        std::istream& in = session.receiveResponse(resp);
        if (resp.getStatus() != Poco::Net::HTTPResponse::HTTP_OK) {
            error = "Update server returned HTTP " +
                    std::to_string(static_cast<int>(resp.getStatus())) + ".";
            return false;
        }
        char buf[8192];
        while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
            body.append(buf, static_cast<size_t>(in.gcount()));
            // Cap the manifest size defensively (~256 KB).
            if (body.size() > 256u * 1024u) {
                error = "Update manifest is unexpectedly large.";
                return false;
            }
        }
        return true;
    } catch (const Poco::Exception& e) {
        error = "Could not reach the update server (" + e.displayText() + ").";
    } catch (const std::exception& e) {
        error = std::string("Could not reach the update server (") + e.what() + ").";
    }
    return false;
}
#endif

std::string JsonStringOrEmpty(const Poco::JSON::Object::Ptr& obj,
                              const std::string& key)
{
    if (obj->has(key)) {
        try { return obj->getValue<std::string>(key); }
        catch (...) {}
    }
    return std::string();
}

#ifndef _WIN32
// Fills 'info' from the Mac fields of the manifest.  Returns true when the
// result is final (no Mac release listed); false to continue with the
// shared checks on the Mac values.
bool MacManifestFields(const Poco::JSON::Object::Ptr& obj,
                       const std::string& currentVersion,
                       UpdateChecker::UpdateInfo& info)
{
    const std::string macVersion = JsonStringOrEmpty(obj, "mac_version");
    info.url.clear();
    info.notes.clear();
    info.installerUrl.clear();   // no in-app installer on the Mac yet
    info.sha256.clear();
    if (macVersion.empty()) {
        info.ok = true;
        info.available = false;
        info.latest = currentVersion;
        return true;
    }
    info.latest = macVersion;
    info.url    = JsonStringOrEmpty(obj, "mac_url");
    info.notes  = JsonStringOrEmpty(obj, "mac_notes");
    info.sha256 = JsonStringOrEmpty(obj, "mac_sha256");   // for a future installer
    return false;
}
#endif
} // namespace

namespace UpdateChecker {

bool IsNewer(const std::string& remote, const std::string& local)
{
    const std::vector<int> r = CoreParts(remote);
    const std::vector<int> l = CoreParts(local);
    const size_t n = r.size() > l.size() ? r.size() : l.size();
    for (size_t i = 0; i < n; ++i) {
        const int rv = i < r.size() ? r[i] : 0;
        const int lv = i < l.size() ? l[i] : 0;
        if (rv != lv) return rv > lv;
    }

    // Equal numeric core: Semantic Versioning pre-release precedence.
    // 0.1.5 > 0.1.5-beta.2 > 0.1.5-beta.1; build metadata (+win-x64) never
    // affects the result.
    return ComparePrerelease(PrereleaseIds(remote), PrereleaseIds(local)) > 0;
}

UpdateInfo CheckBlocking(const std::string& currentVersion)
{
    UpdateInfo info;

    std::string body;
    if (!HttpsGet(kHost, kPath, body, info.error)) {
        info.ok = false;
        return info;
    }

    // A manifest saved by a Windows editor may carry a UTF-8 BOM
    // (EF BB BF) that Poco's JSON parser rejects. Strip it.
    if (body.size() >= 3 &&
        static_cast<unsigned char>(body[0]) == 0xEF &&
        static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        body.erase(0, 3);
    }

    const size_t firstNonWs = body.find_first_not_of(" \t\r\n");
    if (firstNonWs == std::string::npos) {
        info.ok = false;
        info.error = "Update manifest was empty.";
        return info;
    }

    // If the host returned a web page (200 + HTML) instead of the JSON
    // file, say so plainly rather than emitting a generic parse error.
    if (body[firstNonWs] == '<') {
        info.ok = false;
        info.error = "llamaboss.com/version.json returned a web page, not "
                     "JSON (is version.json deployed at the site root?).";
        return info;
    }

    try {
        Poco::JSON::Parser parser;
        Poco::Dynamic::Var root = parser.parse(body);
        Poco::JSON::Object::Ptr obj = root.extract<Poco::JSON::Object::Ptr>();

        info.latest = JsonStringOrEmpty(obj, "version");
        info.url    = JsonStringOrEmpty(obj, "url");
        info.notes  = JsonStringOrEmpty(obj, "notes");
#ifdef _WIN32
        info.installerUrl = JsonStringOrEmpty(obj, "installer_url");
        info.sha256       = JsonStringOrEmpty(obj, "sha256");
#else
        // version/url/installer_url/sha256 describe the Windows release
        // ("url" is the Setup.exe itself), so the Mac build reads its own
        // fields: mac_version, mac_url (the DMG or a download page),
        // mac_sha256 and mac_notes.  Without mac_version the feed has no
        // Mac release, so nothing is offered: the Windows download must
        // never be, and a Windows-only release is not an update here.
        if (MacManifestFields(obj, currentVersion, info))
            return info;
#endif
        for (char& c : info.sha256)
            if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');

        if (info.latest.empty()) {
            info.ok = false;
            info.error = "Update manifest is missing a version field.";
            return info;
        }

        info.ok = true;
        info.available = IsNewer(info.latest, currentVersion);
    } catch (const std::exception& e) {
        info.ok = false;
        info.error = std::string("Could not parse update manifest: ") + e.what();
    } catch (...) {
        info.ok = false;
        info.error = "Could not parse update manifest.";
    }

    return info;
}

} // namespace UpdateChecker
