#pragma once
#include "win.h"
#include "ai_status.h"

namespace poppy {
class Renderer;
constexpr UINT wmAiEvent = WM_APP + 30;
std::string newSessionId();
void drawAiStatus(Renderer& renderer, RECT rect, AiState state, UINT dpi);
// Matches the taskbar's unread badge.
constexpr COLORREF unreadColor = RGB(0xE5, 0x1A, 0x1A);
constexpr COLORREF successColor = RGB(0x4C, 0xC2, 0x5E), failureColor = RGB(0xE5, 0x48, 0x48);
// A small red dot at the top of a tab, just left of its close button
// centered at closeCenter.
void drawUnreadDot(Renderer& renderer, int closeCenter, int top, UINT dpi);
}
