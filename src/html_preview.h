#pragma once
#include "resource.h"
#include <string_view>

namespace poppy {
bool isHtmlExtension(std::wstring_view extension);
// An escaped file URI preserves relative CSS, scripts and images.
std::string htmlFileUri(const ResourceId& path);
// Videos WebView2 can play are shown in a page around a <video> element,
// because a container such as .mov or .mkv opened directly is downloaded.
bool isVideoExtension(std::wstring_view extension);
// The page's video fills the pane on black and keeps its aspect ratio. The
// URI comes from htmlFileUri, so it holds no characters HTML would interpret.
std::string videoPageHtml(const std::string& videoUri);
}

#ifdef _WIN32
#include "win.h"
namespace poppy {
class HtmlPreview {
public:
    ~HtmlPreview();
    void show(HWND parent, const ResourceId& path, const RECT& bounds);
    // Plays a video with the browser's own controls.
    void showVideo(HWND parent, const ResourceId& path, const RECT& bounds);
    // Unload the page while keeping WebView2 ready for the next preview.
    void hide();
    // Release WebView2 before the parent window is destroyed.
    void close();
    void layout(const RECT& bounds);
    void focus();
    bool active() const;
    std::wstring status() const;
    std::function<void()> changed, focused;
private:
    void open(HWND parent, const ResourceId& path, const RECT& bounds, bool video);
    struct State;
    std::shared_ptr<State> state_;
};
}
#endif
