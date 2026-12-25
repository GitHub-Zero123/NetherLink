#pragma once
#include <string>

// Implemented by www/app.js, which passes itself as Module.host.
namespace nl::web {
    void run(const std::string& argsJson, const std::string& device);
    void saveWorkspace(const std::string& json);
    bool confirm(const std::string& question);
    void pick(bool folders);
    void openUrl(const std::string& url);
    void toggleFullscreen();
    void signOut();
    void copy(const std::string& text);
    void cursor(const char* css);
    // The caret in canvas pixels, for the input method; hide() when no text field has the focus.
    void showInput(float x, float y, float height);
    void hideInput();
} // namespace nl::web
