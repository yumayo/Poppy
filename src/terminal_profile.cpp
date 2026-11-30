#include "terminal_profile.h"
#include "shell_integration.h"
#include <string_view>

namespace poppy {
namespace {
std::wstring ascii(std::string_view text) { return {text.begin(), text.end()}; }
}
const wchar_t* terminalShellName(TerminalShell shell) {
    return shell == TerminalShell::GitBash ? L"Git Bash" : L"PowerShell";
}
std::vector<std::wstring> terminalShellCommand(TerminalShell shell, const std::wstring& systemDirectory) {
    if (shell == TerminalShell::GitBash) return {L"C:\\Program Files\\Git\\bin\\bash.exe", L"--login", L"-i"};
    // OSC 133 shell integration: PSConsoleHostReadLine (PSReadLine's entry
    // point, which the host calls for each command line) reports a non-empty
    // accepted line as a starting command (C), and the prompt reports whether
    // it succeeded (D). Prompt redraws and empty lines send only D, which the
    // terminal ignores. PSReadLine's history handler is not used: it also runs
    // for lines read from the history file, which marked a fresh shell as
    // running. The script avoids double quotes so the command line needs no
    // escaping.
    return {systemDirectory + L"\\WindowsPowerShell\\v1.0\\powershell.exe", L"-NoLogo", L"-NoProfile", L"-NoExit", L"-Command",
            L"[Console]::InputEncoding = [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new(); "
            L"$global:__poppyEscape = [string][char]27; $global:__poppyBell = [string][char]7; $global:__poppyPrompt = $function:prompt; "
            L"function global:prompt { $poppySucceeded = $?; $global:__poppyEscape + ']133;D;' + [int](-not $poppySucceeded) + $global:__poppyBell + (& $global:__poppyPrompt) }; "
            L"try { Import-Module PSReadLine -ErrorAction Stop; $global:__poppyReadLine = $function:PSConsoleHostReadLine } catch { }; "
            L"if ($global:__poppyReadLine) { function global:PSConsoleHostReadLine { $poppyLine = & $global:__poppyReadLine; "
            L"if (-not [string]::IsNullOrWhiteSpace($poppyLine)) { [Console]::Write($global:__poppyEscape + ']133;C' + $global:__poppyBell) }; $poppyLine } }"};
}
std::vector<std::pair<std::wstring, std::wstring>> terminalShellEnvironment(TerminalShell shell) {
    // PowerShell carries the Bash integration too, for a Bash or WSL login
    // shell started inside it (`bash`, `wsl`); the host forwards it to WSL.
    std::vector<std::pair<std::wstring, std::wstring>> result{
        {L"PROMPT_COMMAND", ascii(bashPromptBootstrap)}, {L"POPPY_SHELL_INTEGRATION", ascii(bashShellIntegration)}};
    if (shell == TerminalShell::GitBash) { result.emplace_back(L"CHERE_INVOKING", L"1"); result.emplace_back(L"MSYSTEM", L"MINGW64"); }
    return result;
}
}
