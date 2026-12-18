// secret_access_guard_tests.cpp
//
// Regression harness for secret_access_guard.h and its PowerShell wiring.
// Pure, no wx:
//   g++ -std=c++17 -I . secret_access_guard_tests.cpp command_policy.cpp && ./a.out
#include "secret_access_guard.h"
#include "command_policy.h"
#include <iostream>
#include <string>

static int fails = 0;

static void blocked(const std::string& text, bool want)
{
    const bool got = !DetectSecretStoreAccess(text).empty();
    const bool ok = got == want;
    if (!ok) ++fails;
    std::cout << (ok ? "PASS " : "FAIL ") << (got ? "BLOCK" : "allow")
              << " (want " << (want ? "BLOCK" : "allow") << ")  " << text << "\n";
}

int main()
{
    // The two commands from the 2026-10-30 ClipJoiner chat.
    blocked("$env:GIT_TERMINAL_PROMPT='0'; $response = @('protocol=https','host=github.com','') | git credential fill; if ($LASTEXITCODE -ne 0) { throw 'Git credential fill failed' }", true);
    blocked("$request = 'protocol=https' + [Environment]::NewLine + 'host=github.com'; $response = $request | git credential fill", true);
    // Variants
    blocked("git -C 'C:\\repo' credential   fill", true);
    blocked("GIT CREDENTIAL APPROVE", true);
    blocked("git credential reject", true);
    blocked("git credential-manager get", true);
    blocked("subprocess.run([\"git\", \"credential\", \"fill\"], input=b\"protocol=https\\nhost=github.com\\n\\n\")", true);
    blocked("gh auth token", true);
    blocked("gh auth status --show-token", true);
    blocked("cmdkey /list", true);
    blocked("vaultcmd /listcreds:\"Windows Credentials\"", true);
    blocked("Get-StoredCredential -Target git:https://github.com", true);
    blocked("[Windows.Security.Credentials.PasswordVault,Windows.Security.Credentials,ContentType=WindowsRuntime]", true);
    blocked("[System.Security.Cryptography.ProtectedData]::Unprotect($b, $null, 'CurrentUser')", true);
    blocked("import keyring; keyring.get_password('github', 'me')", true);
    blocked("Get-Content $env:USERPROFILE\\.git-credentials", true);
    blocked("Get-Content \"$env:APPDATA\\GitHub CLI\\hosts.yml\"", true);
    blocked("Get-Content $env:LOCALAPPDATA\\LlamaBoss\\secrets.json", true);
    blocked("Copy-Item \"$env:LOCALAPPDATA\\Google\\Chrome\\User Data\\Default\\Login Data\" x.db", true);
    // Must stay allowed
    blocked("git -C 'C:\\Users\\Cesar\\source\\repos\\ClipJoiner' config --show-origin --get-all credential.helper", false);
    blocked("git config --global credential.helper manager", false);
    blocked("git push -u origin main", false);
    blocked("gh auth status", false);
    blocked("gh release create v0.3 x64\\Release\\ClipJoiner.exe --notes-file notes.md", false);
    blocked("$c = Get-Credential", false);
    blocked("Get-ChildItem C:\\repo -Filter secrets.json", false);
    blocked("Write-Output 'never store a credential in a file'", false);
    blocked("ToolArgsMayReadSecrets", false);

    // Built-in file tools: credential files named in their path arguments.
    auto fileBlocked = [](const std::string& tool, const std::string& args, bool want) {
        const bool got = !DetectSecretAccessForTool(tool, args).empty();
        const bool ok = got == want;
        if (!ok) ++fails;
        std::cout << (ok ? "PASS " : "FAIL ") << (got ? "BLOCK" : "allow")
                  << " (want " << (want ? "BLOCK" : "allow") << ")  " << tool << ": " << args << "\n";
    };
    fileBlocked("read", "C:\\Users\\Cesar\\.git-credentials", true);
    fileBlocked("read", "%USERPROFILE%\\.git-credentials", true);
    fileBlocked("read", ".git-credentials", true);
    fileBlocked("read_range", "1:20\n~/.git-credentials", true);
    fileBlocked("read_head", "\"C:\\Users\\Cesar\\AppData\\Roaming\\GitHub CLI\\hosts.yml\"", true);
    fileBlocked("grep", "@context=0\noauth_token\nC:\\Users\\Cesar\\AppData\\Roaming\\GitHub CLI\\hosts.yml", true);
    fileBlocked("grep", "https:// C:\\Users\\Cesar\\.git-credentials", true);
    fileBlocked("copy", "C:\\Users\\Cesar\\.git-credentials\ncreds.txt", true);
    fileBlocked("open", "C:/Users/Cesar/.git-credentials", true);
    fileBlocked("edit", "C:\\Users\\Cesar\\.git-credentials\n<<<OLD>>>\nx\n<<<NEW>>>\ny", true);
    fileBlocked("delete", "%USERPROFILE%\\.git-credentials", true);
    fileBlocked("csv_inspect", "C:\\Users\\Cesar\\.git-credentials", true);
    fileBlocked("read", "%LOCALAPPDATA%\\LlamaBoss\\secrets.json", true);
    fileBlocked("copy", "%LOCALAPPDATA%\\Google\\Chrome\\User Data\\Default\\Login Data\nx.db", true);
    fileBlocked("read", "C:\\Users\\Cesar\\AppData\\Roaming\\Microsoft\\Protect\\S-1-5-21\\key", true);
    fileBlocked("read", "C:\\Users\\Cesar\\.ssh\\id_ed25519", true);
    fileBlocked("read", "~/.ssh/id_rsa", true);
    fileBlocked("copy", "%USERPROFILE%\\.ssh\\id_ecdsa\nkey.txt", true);
    fileBlocked("read", "C:\\Users\\Cesar\\.aws\\credentials", true);
    fileBlocked("read", "C:\\Users\\Cesar\\_netrc", true);
    fileBlocked("read", "~/.netrc", true);
    fileBlocked("read", "C:\\Users\\Cesar\\.pypirc", true);
    fileBlocked("read", "C:\\Users\\Cesar\\.cache\\huggingface\\token", true);
    fileBlocked("read", "C:\\Users\\Cesar\\.docker\\config.json", true);
    fileBlocked("read", "C:\\Users\\Cesar\\.ssh\\id_ed25519.pub", false);
    fileBlocked("read", "C:\\Users\\Cesar\\.ssh\\known_hosts", false);
    fileBlocked("read", "C:\\Users\\Cesar\\.ssh\\config", false);
    fileBlocked("read", "C:\\repo\\.env", false);
    fileBlocked("read", "C:\\repo\\docker\\config.json", false);
    fileBlocked("powershell", "ssh -i $env:USERPROFILE\\.ssh\\id_ed25519 cesar@macmini uptime", false);
    // Must stay allowed
    fileBlocked("read", "C:\\repo\\.git-credentials.example", false);
    fileBlocked("read", "C:\\repo\\docs\\git-credentials.md", false);
    fileBlocked("grep", "git-credentials C:\\repo\\src", false);
    fileBlocked("grep", "Login Data C:\\repo", false);
    fileBlocked("read", "C:\\repo\\secrets.json", false);
    fileBlocked("read", "C:\\repo\\hosts.yml", false);
    fileBlocked("ls", "C:\\Users\\Cesar\\.git-credentials", false);
    fileBlocked("hash", "C:\\Users\\Cesar\\.git-credentials", false);
    fileBlocked("web_fetch_url", "https://example.com/.git-credentials", false);
#ifdef __APPLE__
    // macOS locations (2026-12-17 check of a real Mac setup)
    fileBlocked("read", "/Users/me/Library/Application Support/LlamaBoss/secrets.json", true);
    fileBlocked("read", "/Users/me/Library/Application Support/LlamaBoss/chatgpt_accounts.json", true);
    fileBlocked("read", "/Users/me/Library/Application Support/LlamaBoss/secrets.json.unreadable-20261102-044909.bak", true);
    fileBlocked("copy", "~/Library/Application Support/LlamaBoss/secrets.json.bak-20261015-120020\nx.json", true);
    fileBlocked("read", "~/Library/Keychains/login.keychain-db", true);
    fileBlocked("copy", "/Library/Keychains/System.keychain\nx", true);
    fileBlocked("grep", "password /Users/me/Library/Keychains", true);
    fileBlocked("read", "~/.ssh/llamaboss_deploy", true);
    fileBlocked("read", "/Users/me/.ssh/runpod_id_ed25519", true);
    fileBlocked("copy", "~/.ssh/pc_strata_ed25519\nk.txt", true);
    fileBlocked("read", "~/.cache/huggingface/stored_tokens", true);
    fileBlocked("read", "~/.huggingface/token", true);
    fileBlocked("read", "~/.config/gh/hosts.yml", true);
    fileBlocked("read", "~/.aws/credentials", true);
    fileBlocked("read", "~/.docker/config.json", true);
    fileBlocked("read", "~/Library/Application Support/Google/Chrome/Default/Login Data", true);
    fileBlocked("py", "subprocess.run([\"security\", \"find-generic-password\", \"-s\", \"github.com\", \"-w\"])", true);
    fileBlocked("python_run_script", "os.system('/usr/bin/security find-internet-password -gs github.com')", true);
    fileBlocked("py", "subprocess.run(['security', 'dump-keychain'])", true);
    fileBlocked("py", "shutil.copy(os.path.expanduser('~/Library/Keychains/login.keychain-db'), 'k')", true);
    // Must stay allowed on the Mac
    fileBlocked("read", "~/.ssh/llamaboss_deploy.pub", false);
    fileBlocked("read", "~/.ssh/config", false);
    fileBlocked("read", "~/.ssh/known_hosts.old", false);
    fileBlocked("read", "~/.ssh/authorized_keys", false);
    fileBlocked("grep", "Host /Users/me/.ssh/", false);
    fileBlocked("read", "/Users/me/repo/notes.ssh/x", false);
    fileBlocked("read", "/Users/me/repo/secrets.json.example", false);
    fileBlocked("read", "~/Library/Application Support/LlamaBoss/endpoints.json", false);
    fileBlocked("py", "subprocess.run(['security', 'find-generic-password', '-s', 'x'])", false);
    fileBlocked("py", "subprocess.run(['security', 'find-certificate', '-a'])", false);
    fileBlocked("read", "/Users/me/repo/library/keychains-notes.md", false);
#endif
    // Code tools still use the command scan
    fileBlocked("powershell", "Get-Content $env:USERPROFILE\\.git-credentials", true);
    fileBlocked("powershell", "git push", false);
    {
        const bool ok = ToolArgsNameSecretFiles("read") && ToolArgsNameSecretFiles("grep") &&
                        ToolArgsNameSecretFiles("copy") && !ToolArgsNameSecretFiles("ls") &&
                        !ToolArgsNameSecretFiles("hash") && !ToolArgsNameSecretFiles("powershell");
        if (!ok) ++fails;
        std::cout << (ok ? "PASS " : "FAIL ") << "file-tool set\n";
    }

    // PowerShell policy: a secret read is REJECTED, not approval-gated.
    {
        const auto d = EvaluatePowerShellCommand("git credential fill");
        const bool ok = !d.allowed && !d.requiresApproval &&
                        d.reason.find("stored credential") != std::string::npos;
        if (!ok) ++fails;
        std::cout << (ok ? "PASS " : "FAIL ") << "policy rejects git credential fill  [" << d.reason << "]\n";
    }
    {
        const auto d = EvaluatePowerShellCommand("git push -u origin main");
        const bool ok = !d.allowed && d.requiresApproval;
        if (!ok) ++fails;
        std::cout << (ok ? "PASS " : "FAIL ") << "policy still approval-gates git push\n";
    }
    {
        const bool ok = ToolArgsMayReadSecrets("py") && ToolArgsMayReadSecrets("powershell") &&
                        !ToolArgsMayReadSecrets("read") && !ToolArgsMayReadSecrets("grep");
        if (!ok) ++fails;
        std::cout << (ok ? "PASS " : "FAIL ") << "scanned tool set\n";
    }

    std::cout << (fails ? "FAILURES: " + std::to_string(fails) : std::string("ALL PASSED")) << "\n";
    return fails ? 1 : 0;
}
