#include "chrome_mac.hpp"

#import <Cocoa/Cocoa.h>
#include <SDL3/SDL.h>

namespace nl::gui::mac {
    namespace {
        NSWindow* native(SDL_Window* window) {
            return (__bridge NSWindow*)SDL_GetPointerProperty(
                SDL_GetWindowProperties(window),
                SDL_PROP_WINDOW_COCOA_WINDOW_POINTER,
                nullptr
            );
        }
    } // namespace

    void activate(long process) {
        auto* other = [NSRunningApplication runningApplicationWithProcessIdentifier:static_cast<pid_t>(process)];
        [other activateWithOptions:NSApplicationActivateAllWindows];
    }

    void adoptWindow(SDL_Window* window) {
        NSWindow* cocoa                  = native(window);
        cocoa.styleMask                 |= NSWindowStyleMaskFullSizeContentView;
        cocoa.titlebarAppearsTransparent = YES;
        cocoa.titleVisibility            = NSWindowTitleHidden;
    }

    void layoutTrafficLights(SDL_Window* window, double headerHeight) {
        NSWindow* cocoa = native(window);
        if (cocoa.styleMask & NSWindowStyleMaskFullScreen) return;
        NSButton* close = [cocoa standardWindowButton:NSWindowCloseButton];
        NSButton* mini  = [cocoa standardWindowButton:NSWindowMiniaturizeButton];
        NSButton* zoom  = [cocoa standardWindowButton:NSWindowZoomButton];
        NSView*   bar   = close.superview.superview; // the title bar container
        if (!close || !mini || !zoom || !bar) return;

        // Grow the container to the header, then centre the buttons inside it.
        NSRect frame      = bar.frame;
        frame.size.height = headerHeight;
        frame.origin.y    = NSHeight(cocoa.frame) - headerHeight;
        bar.frame         = frame;

        const CGFloat step = NSMinX(mini.frame) - NSMinX(close.frame);
        CGFloat       x    = 19;
        for (NSButton* button in @[ close, mini, zoom ]) {
            [button setFrameOrigin:NSMakePoint(x, (headerHeight - NSHeight(button.frame)) / 2)];
            x += step;
        }
    }

    void setAppearance(SDL_Window* window, bool dark) {
        native(window).appearance =
            [NSAppearance appearanceNamed:dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
    }

    bool reduceMotion() { return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion; }

    bool titleDoubleClick(SDL_Window* window) {
        NSEvent* event = NSApp.currentEvent;
        if (event.type != NSEventTypeLeftMouseDown || event.clickCount != 2) return false;
        NSString* action = [NSUserDefaults.standardUserDefaults stringForKey:@"AppleActionOnDoubleClick"];
        if ([action isEqualToString:@"Minimize"]) [native(window) performMiniaturize:nil];
        else if (![action isEqualToString:@"None"]) [native(window) performZoom:nil];
        return true;
    }

    bool reveal(const char* utf8Path) {
        NSString* path = [NSString stringWithUTF8String:utf8Path];
        if (!path) return false;
        [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:path] ]];
        return true;
    }
} // namespace nl::gui::mac
