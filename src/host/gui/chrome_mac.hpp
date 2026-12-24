#pragma once

struct SDL_Window;

// The few things SDL does not expose. Everything is a no-op outside macOS, where the SDL
// host is only built to preview the Mac layout.
namespace nl::gui::mac {
#ifdef __APPLE__
    // Lets the document draw under a transparent title bar; the traffic lights stay native.
    void adoptWindow(SDL_Window* window);
    // Brings the workbench already running to the front.
    void activate(long process);
    // Centres the traffic lights in our taller header. AppKit resets them after some layouts,
    // so call this again after resizing, focus and full screen changes.
    void layoutTrafficLights(SDL_Window* window, double headerHeight);
    void setAppearance(SDL_Window* window, bool dark);
    bool reduceMotion();
    // Called from the SDL hit test. Performs the user's title bar double click action and
    // returns true when the current mouse event is that double click.
    bool titleDoubleClick(SDL_Window* window);
    // Selects the file in Finder.
    bool reveal(const char* utf8Path);
#else
    inline void adoptWindow(SDL_Window*) {}
    inline void activate(long) {}
    inline void layoutTrafficLights(SDL_Window*, double) {}
    inline void setAppearance(SDL_Window*, bool) {}
    inline bool reduceMotion() { return false; }
    inline bool titleDoubleClick(SDL_Window*) { return false; }
    inline bool reveal(const char*) { return false; }
#endif
} // namespace nl::gui::mac
