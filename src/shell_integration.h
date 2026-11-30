#pragma once

namespace poppy {
// Bash shell integration. The shell starts as an ordinary login shell with
// PROMPT_COMMAND exported as bashPromptBootstrap; at the first prompt, after
// every profile has run, the bootstrap evaluates bashShellIntegration from
// POPPY_SHELL_INTEGRATION. That installs PS0 (printed after a non-empty
// command line is read, before it runs) as OSC 133;C and a first
// PROMPT_COMMAND entry that reports the exit status as OSC 133;D, then
// removes both variables from the environment of later commands.
// A profile that replaces PROMPT_COMMAND only disables the indicator.
// At the first prompt the shell also reports D;0, see the end of the script.
// Commands named bash and wsl get both variables back (see __poppy_nested),
// so a shell started from this one is integrated as well.
inline constexpr char bashPromptBootstrap[] = "eval \"$POPPY_SHELL_INTEGRATION\"";
inline constexpr char bashShellIntegration[] = R"poppy(
__poppy_bootstrap='eval "$POPPY_SHELL_INTEGRATION"'
__poppy_integration=$POPPY_SHELL_INTEGRATION
unset POPPY_SHELL_INTEGRATION
export -n PROMPT_COMMAND
__poppy_command_finished() { builtin printf '\033]133;D;%s\007' "$?"; }
if [[ $(builtin declare -p PROMPT_COMMAND 2>/dev/null) == 'declare -a'* ]]; then
    __poppy_commands=(__poppy_command_finished)
    for __poppy_command in "${PROMPT_COMMAND[@]}"; do __poppy_commands+=("${__poppy_command//"$__poppy_bootstrap"/:}"); done
    PROMPT_COMMAND=("${__poppy_commands[@]}")
else
    PROMPT_COMMAND="__poppy_command_finished; ${PROMPT_COMMAND//"$__poppy_bootstrap"/:}"
fi
unset __poppy_bootstrap __poppy_commands __poppy_command
PS0=$'\033]133;C\007'${PS0-}
# An interactive Bash or WSL shell started here (`wsl` in Git Bash) would
# otherwise have no integration: this command's spinner would never stop and
# its own commands would not be marked. env sets the variables only for that
# process, also when PROMPT_COMMAND is an array here.
__poppy_nested() { command env PROMPT_COMMAND='eval "$POPPY_SHELL_INTEGRATION"' POPPY_SHELL_INTEGRATION="$__poppy_integration" "$@"; }
bash() { __poppy_nested bash "$@"; }
wsl() { __poppy_nested wsl "$@"; }
wsl.exe() { __poppy_nested wsl.exe "$@"; }
# Ready for input. A top-level shell has no command yet and this is ignored;
# a shell started by a command of an outer shell (`wsl` in PowerShell) ends
# that command's spinner at its first prompt.
builtin printf '\033]133;D;0\007'
)poppy";
}
