#pragma once
#include <string>
#include <utility>
#include <vector>

namespace poppy {
enum class TerminalShell { PowerShell, GitBash };
const wchar_t* terminalShellName(TerminalShell shell);
// systemDirectory is supplied by GetSystemDirectoryW on Windows.
std::vector<std::wstring> terminalShellCommand(TerminalShell shell, const std::wstring& systemDirectory);
// Variables the shell needs, including its OSC 133 shell integration.
std::vector<std::pair<std::wstring, std::wstring>> terminalShellEnvironment(TerminalShell shell);
}
