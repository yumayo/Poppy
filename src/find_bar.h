#pragma once
#include "render.h"
#include <optional>

namespace poppy {
class FindBar {
public:
    void create(HWND parent, HINSTANCE instance);
    void setDpi(UINT dpi);
    void layout(int top, int width, int height);
    void show(const std::optional<std::wstring>& seed = {}, bool focus = true);
    void projectSearch() { compact_ = true; }
    // A single-line text field without buttons or status, e.g. SEARCH's extension filter.
    void filter(std::wstring placeholder) { filter_ = true; placeholder_ = std::move(placeholder); if (window_) SetWindowTextW(window_, placeholder_.c_str()); }
    void restore(std::wstring query, bool matchCase, bool regex = false);
    void close(bool restoreFocus = true);
    bool visible() const { return visible_; }
    HWND window() const { return window_; }
    const std::wstring& query() const { return query_; }
    bool matchCase() const { return matchCase_; }
    bool regex() const { return regex_; }
    void status(std::wstring text);
    std::function<void()> changed, closed, focused;
    std::function<void()> accepted, escaped, tabbed;
    std::function<void(bool)> navigate;
private:
    static LRESULT CALLBACK procedure(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT, WPARAM, LPARAM);
    void paint();
    void replace(std::wstring text);
    void caretChanged();
    void selectWord(size_t position);
    void imePosition();
    size_t previous(size_t position) const;
    size_t next(size_t position) const;
    RECT input() const;
    RECT button(int index) const;
    int buttons() const { return filter_ ? 0 : compact_ ? 5 : 4; }
    // Project search adds a regular expression toggle after "Aa".
    enum class Button { MatchCase, Regex, Previous, Next, Close };
    Button kind(int index) const;
    int px(int value) const { return MulDiv(value, dpi_, 96); }
    HWND window_ = nullptr;
    Renderer renderer_;
    InputLine line_;
    ImeComposition ime_;
    UINT dpi_ = 96;
    std::wstring query_, status_, placeholder_;
    size_t caret_ = 0, anchor_ = 0;
    wchar_t highSurrogate_ = 0;
    bool visible_ = false, matchCase_ = false, regex_ = false, compact_ = false, filter_ = false;
};
}
