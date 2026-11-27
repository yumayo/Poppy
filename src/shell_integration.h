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
inline constexpr char bashPromptBootstrap[] = "eval \"$POPPY_SHELL_INTEGRATION\"";
inline constexpr char bashShellIntegration[] = R"poppy(
__poppy_bootstrap='eval "$POPPY_SHELL_INTEGRATION"'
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
)poppy";
}
