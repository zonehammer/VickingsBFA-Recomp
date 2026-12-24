// The console's own screens the game asks for: its on-screen keyboard (XamShowKeyboardUI)
// and its message box (XamShowMessageBoxUI). One at a time; drawn by the overlay
// (gpu/xenia_bridge.cpp).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace vbfa::textentry
{
    struct Request
    {
        uint32_t id = 0;            // names it for Cancel and Finish
        uint32_t serial = 0;        // set by Open: a new one for every screen
        uint32_t maxLength = 0;     // characters, without a terminator
        std::u16string title, description, text;
        std::function<void(bool ok, const std::u16string& text)> done;   // not called after Cancel

        // A message box instead of a keyboard, when there are any: `description` is its text.
        std::vector<std::u16string> buttons;
        int focus = 0;              // the button that is lit first
        std::function<void(int button)> chosen;     // -1 = backed out; not called after Cancel
    };

    void Open(Request r);           // a screen already open is answered as cancelled
    bool Active();
    bool Current(Request& out);
    void Finish(uint32_t id, bool ok, const std::u16string& text);
    void Choose(uint32_t id, int button);   // a message box's answer (-1 = backed out)
    void Cancel(uint32_t id);
}
