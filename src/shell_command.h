#pragma once
#include <cstdint>

namespace poppy {
// Progress of the last command a shell reported with OSC 133 marks:
// C (output starts) begins it and D;<exit code> finishes it.
enum class ShellCommandState : uint8_t { None, Running, Succeeded, Failed };
}
