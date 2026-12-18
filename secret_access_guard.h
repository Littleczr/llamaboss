// secret_access_guard.h
//
// Agent harness — hard block on reading stored secrets.
//
// Background: in a production chat (2026-10-30) the model, stuck on a
// browser file-upload field, decided on its own to pull the user's GitHub
// token out of Git Credential Manager with `git credential fill` so it
// could call the GitHub API.  PowerShell had already been approved for the
// chat, so no card appeared; the call only failed because of a quoting
// accident.  A token in a tool result goes straight to the remote model.
//
// DetectSecretStoreAccess() looks for commands and code that read
// credential stores.  Callers REJECT the call outright (no approval card,
// "approve for this chat" does not cover it).  Pure, header-only, no wx,
// safe from any thread.
//
// Matching is token-based so it survives quoting and list syntax:
//     git credential fill
//     subprocess.run(["git", "credential", "fill"])
//     & git -C repo credential   fill
// all tokenize to ... git ... credential fill ...
//
// Deliberately NOT blocked: `git config --get credential.helper` (shows
// which helper is configured, never a secret), Get-Credential (prompts the
// user interactively), and anything that merely mentions the word
// "credential".
#pragma once

#include <string>
#include <vector>

namespace secret_guard_detail {

inline char Lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline std::string LowerCopy(const std::string& s) {
    std::string out(s);
    for (char& c : out) c = Lower(c);
    return out;
}

// Split on anything that is not [a-z0-9-_.] ; dots stay inside tokens so
// "credential.helper" is one token and never reads as "credential".
inline std::vector<std::string> Tokens(const std::string& lower) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : lower) {
        const bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                          c == '-' || c == '_' || c == '.';
        if (keep) {
            cur.push_back(c);
        } else if (!cur.empty()) {
            out.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

inline bool Contains(const std::string& hay, const char* needle) {
    return hay.find(needle) != std::string::npos;
}

// True when token `a` is followed by `b` within `window` tokens.
inline bool FollowedBy(const std::vector<std::string>& t, size_t i,
                       const char* b, size_t window) {
    for (size_t k = i + 1; k < t.size() && k <= i + window; ++k)
        if (t[k] == b) return true;
    return false;
}

} // namespace secret_guard_detail

// Returns a human/model-readable reason when `text` reads a credential
// store, or an empty string when it does not.
inline std::string DetectSecretStoreAccess(const std::string& text)
{
    using namespace secret_guard_detail;
    if (text.empty()) return {};

    const std::string lower = LowerCopy(text);
    std::string slashed = lower;
    for (char& c : slashed) if (c == '\\') c = '/';
    const std::vector<std::string> t = Tokens(lower);

    for (size_t i = 0; i < t.size(); ++i) {
        const std::string& w = t[i];

        // git credential fill|approve|reject (fill returns the secret;
        // approve/reject write or erase it).  Also the credential helpers
        // invoked directly: git credential-manager get, credential-store get.
        if (w == "credential" || w == "credential-manager" ||
            w == "credential-manager-core" || w == "credential-store" ||
            w == "credential-wincred" || w == "credential-cache") {
            for (const char* verb : { "fill", "approve", "reject", "get",
                                      "store", "erase" }) {
                if (FollowedBy(t, i, verb, 3))
                    return "reads or changes a stored credential (`" + w +
                           " " + verb + "`)";
            }
        }

        // gh auth token / gh auth status --show-token / -t
        if (w == "gh" && i + 2 < t.size() && t[i + 1] == "auth" &&
            (t[i + 2] == "token" ||
             (t[i + 2] == "status" && (FollowedBy(t, i + 2, "--show-token", 4) ||
                                       FollowedBy(t, i + 2, "-t", 4)))))
            return "prints the GitHub CLI token (`gh auth token`)";

        if (w == "cmdkey" || w == "cmdkey.exe")
            return "reads the Windows Credential Manager (`cmdkey`)";
        if (w == "vaultcmd" || w == "vaultcmd.exe")
            return "reads the Windows Vault (`vaultcmd`)";
        if (w == "get-storedcredential" || w == "credread" || w == "credreadw" ||
            w == "credenumerate" || w == "credenumeratew")
            return "reads the Windows Credential Manager (`" + w + "`)";
        if (w == "passwordvault" || w == "windows.security.credentials.passwordvault")
            return "reads the Windows PasswordVault";
        if (w == "cryptunprotectdata")
            return "decrypts DPAPI-protected secrets";
#ifdef __APPLE__
        // macOS Keychain CLI from code tools (py, python_run_script):
        // subprocess.run(["security","find-generic-password","-s","x","-w"]).
        // -w prints the password, -g prints it to stderr (flags may be
        // grouped, -gw).  Same rule as DetectMacKeychainAccess in
        // command_policy_zsh.cpp, which covers the shell tool.
        if (w == "security" && i + 1 < t.size()) {
            const std::string& sub = t[i + 1];
            if (sub == "dump-keychain" || sub == "export")
                return "reads the macOS Keychain (`security " + sub + "`)";
            if (sub.rfind("find-", 0) == 0 && sub.find("-password") != std::string::npos) {
                for (size_t k = i + 2; k < t.size(); ++k)
                    if (t[k].size() > 1 && t[k][0] == '-' && t[k][1] != '-' &&
                        t[k].find_first_of("wg") != std::string::npos)
                        return "reads a password from the macOS Keychain (`security " + sub + "`)";
            }
        }
#endif
    }
#ifdef __APPLE__
    if (Contains(slashed, "/library/keychains/"))
        return "reads the macOS Keychain files (`Library/Keychains`)";
#endif

    // Dotted API names (one token each, so matched as substrings).
    if (Contains(lower, "protecteddata]::unprotect") ||
        Contains(lower, "protecteddata.unprotect"))
        return "decrypts DPAPI-protected secrets";
    if (Contains(lower, "keyring.get_password") ||
        Contains(lower, "keyring.get_credential"))
        return "reads a stored password through Python keyring";
    if (Contains(lower, "win32cred.credread") ||
        Contains(lower, "win32cred.credenumerate"))
        return "reads the Windows Credential Manager (`win32cred`)";

    // Files that hold secrets in plain text or as an encrypted blob.
    if (Contains(slashed, ".git-credentials"))
        return "reads the git plaintext credential file (`.git-credentials`)";
    if (Contains(slashed, "github cli/hosts.yml") || Contains(slashed, "gh/hosts.yml"))
        return "reads the GitHub CLI token file (`hosts.yml`)";
    if (Contains(slashed, "llamaboss/secrets.json"))
        return "reads LlamaBoss's own API-key store (`secrets.json`)";
    if (Contains(slashed, "/login data") || Contains(slashed, "'login data'") ||
        Contains(slashed, "\"login data\""))
        return "reads a browser's saved-password database (`Login Data`)";
    if (Contains(slashed, "microsoft/credentials") ||
        Contains(slashed, "microsoft/vault") ||
        Contains(slashed, "microsoft/protect"))
        return "reads the Windows credential/DPAPI store files";

    return {};
}

// Credential FILES named in the arguments of a built-in file tool (read,
// grep, copy, open, edit, ...).  Those tools never run code, so the
// command checks above do not apply to them -- but they auto-run with no
// approval card, and before this check `read ~/.git-credentials` returned
// the plaintext token while `Get-Content ~/.git-credentials` was blocked.
//
// Matched on path boundaries (the name must start a path component and
// end one), so a grep pattern or file that merely mentions the name in
// prose is not caught, and `.git-credentials.example` is not either.
inline std::string DetectSecretFileReference(const std::string& text)
{
    using namespace secret_guard_detail;
    if (text.empty()) return {};
    std::string s = LowerCopy(text);
    for (char& c : s) if (c == '\\') c = '/';

    auto isOpen = [](char c) {
        return c == '/' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
               c == '"' || c == '\'' || c == '`' || c == '=' || c == ':' ||
               c == '%' || c == '~' || c == '(' || c == ',';
    };
    auto isClose = [](char c) {
        return c == '/' || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
               c == '"' || c == '\'' || c == '`' || c == ';' || c == ',' ||
               c == ')' || c == '}' || c == ']';
    };
    // needle must begin at a path-component start; when it begins with
    // '/', that slash IS the boundary.
    auto hasPart = [&](const char* needle) {
        const std::string n(needle);
        for (size_t pos = s.find(n); pos != std::string::npos;
             pos = s.find(n, pos + 1)) {
            const bool startOk = n[0] == '/' || pos == 0 || isOpen(s[pos - 1]);
            const size_t end = pos + n.size();
            const bool endOk = end == s.size() || isClose(s[end]);
            if (startOk && endOk) return true;
        }
        return false;
    };

    if (hasPart(".git-credentials"))
        return "uses the git plaintext credential file (`.git-credentials`)";
    if (hasPart("github cli/hosts.yml") || hasPart("/gh/hosts.yml"))
        return "uses the GitHub CLI token file (`hosts.yml`)";
    if (hasPart("llamaboss/secrets.json") || hasPart("llamaboss/chatgpt_accounts.json"))
        return "uses LlamaBoss's own key store";
    if (hasPart("/login data"))
        return "uses a browser's saved-password database (`Login Data`)";
    if (hasPart("microsoft/credentials") || hasPart("microsoft/vault") ||
        hasPart("microsoft/protect"))
        return "uses the Windows credential/DPAPI store files";

    // Plaintext secrets common on a developer machine.  File tools only:
    // shell commands legitimately name some of these (ssh -i <key>), and
    // the command scan above keeps its own list.
    if (hasPart("/.aws/credentials"))
        return "uses the AWS credentials file (`.aws/credentials`)";
    if (hasPart(".netrc") || hasPart("_netrc"))
        return "uses a `.netrc` password file";
    if (hasPart(".pypirc"))
        return "uses the PyPI upload credentials file (`.pypirc`)";
    if (hasPart("/huggingface/token"))
        return "uses the Hugging Face access token file";
    if (hasPart("/.docker/config.json"))
        return "uses Docker's registry credentials (`.docker/config.json`)";
    // SSH private keys: ~/.ssh/id_<type> (the .pub half is public).
    for (size_t pos = s.find(".ssh/id_"); pos != std::string::npos;
         pos = s.find(".ssh/id_", pos + 1)) {
        if (pos != 0 && !isOpen(s[pos - 1])) continue;
        size_t end = pos + 8;
        while (end < s.size() && !isClose(s[end])) ++end;
        const std::string name = s.substr(pos + 5, end - (pos + 5));
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".pub") == 0)
            continue;
        return "uses an SSH private key (`" + name + "`)";
    }
#ifdef __APPLE__
    // macOS additions (checked 2026-12-17 against a real Mac setup).
    // The login and System keychains: encrypted, but the whole password
    // store in one file.
    if (hasPart("/library/keychains"))
        return "uses the macOS Keychain files (`Library/Keychains`)";
    // Copies of LlamaBoss's key store beside it: the app's own
    // secrets.json.unreadable-<stamp>.bak and manual secrets.json.bak-*.
    for (size_t pos = s.find("llamaboss/secrets.json."); pos != std::string::npos;
         pos = s.find("llamaboss/secrets.json.", pos + 1)) {
        if (pos == 0 || isOpen(s[pos - 1]))
            return "uses a copy of LlamaBoss's own key store";
    }
    // Hugging Face: huggingface_hub keeps every saved token in
    // stored_tokens; ~/.huggingface/token is the pre-0.10 location.
    if (hasPart("/huggingface/stored_tokens") || hasPart("/.huggingface/token"))
        return "uses the Hugging Face access token file";
    // SSH private keys under any name (deploy keys such as
    // ~/.ssh/llamaboss_deploy are not id_*).  Everything directly in .ssh
    // except public halves, config, known_hosts* and authorized_keys*.
    for (size_t pos = s.find(".ssh/"); pos != std::string::npos;
         pos = s.find(".ssh/", pos + 1)) {
        if (pos != 0 && !isOpen(s[pos - 1])) continue;
        size_t end = pos + 5;
        while (end < s.size() && !isClose(s[end])) ++end;
        const std::string name = s.substr(pos + 5, end - (pos + 5));
        if (name.empty()) continue;
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".pub") == 0) continue;
        if (name.rfind("config", 0) == 0 || name.rfind("known_hosts", 0) == 0 ||
            name.rfind("authorized_keys", 0) == 0)
            continue;
        return "uses an SSH private key (`" + name + "`)";
    }
#endif
    return {};
}

// Built-in tools whose arguments are file paths and that read, copy or
// change file contents.  Not ls (names only) or hash (a digest reveals
// nothing).  Names match tool_names:: in tool_invocation.h.
inline bool ToolArgsNameSecretFiles(const std::string& toolName)
{
    static const char* const kTools[] = {
        "read", "read_head", "read_range", "grep", "copy", "open", "edit",
        "write", "overwrite_file", "delete",
        "zip_inspect", "zip_extract",
        "csv_inspect", "csv_report", "csv_to_xlsx",
        "xlsx_inspect", "xlsx_report",
        "pdf_extract_text", "pdf_inspect_form",
        "docx_extract_text", "docx_inspect",
    };
    for (const char* t : kTools)
        if (toolName == t) return true;
    return false;
}

// Text appended to the rejection so the model takes the right next step
// instead of trying another route to the same secret.
inline const char* SecretStoreRejectionAdvice()
{
    return "LlamaBoss never lets tools read stored credentials, tokens or "
           "passwords, and approving tools for this chat does not change "
           "that. Do not try another way to get the secret. If a task needs "
           "authentication, use a tool that keeps its own login (for "
           "example `git push`, or `gh` after the user has run "
           "`gh auth login`), or ask the user to do that step themselves.";
}

// Tools whose args are code or a command line and therefore get scanned.
// Names match tool_names:: in tool_invocation.h (kept as literals so this
// header stays standalone for the g++ tests).
inline bool ToolArgsMayReadSecrets(const std::string& toolName)
{
    return toolName == "powershell" || toolName == "py" ||
           toolName == "python_create_script" ||
           toolName == "python_run_script" ||
           toolName == "write_powershell_script";
}

// One entry point for both callers (dispatch rejection, approval-card
// suppression): the command scan for code/shell tools, the credential-
// file scan for path tools.  Empty when the call is fine.
inline std::string DetectSecretAccessForTool(const std::string& toolName,
                                             const std::string& args)
{
    if (ToolArgsMayReadSecrets(toolName)) return DetectSecretStoreAccess(args);
    if (ToolArgsNameSecretFiles(toolName)) return DetectSecretFileReference(args);
    return {};
}
