#pragma once

#include <cstdint>

#include "input/ControllerState.hpp"

namespace veloplay::input {

/// Decides what of the controller reaches the console while VeloPlay's own
/// menu can lie over the game.
///
/// The menu opens and closes with two buttons: hold the touchpad and press
/// Options. A controller without a touchpad uses Create (View, Select)
/// instead. That press of Options is kept from the game, which would open its
/// own menu with it. While the menu is open the console sees a controller
/// that nobody touches. After it closes, a button that is still down (the
/// Cross that chose "Resume", say) stays kept back until it is let go once.
class PadGate {
public:
    struct Output {
        ControllerState state;    // for the console
        bool menuPressed = false; // the two buttons came down together just now
    };

    /// Which button goes with Options: Touchpad where there is one, else Create.
    void setMenuButton(Button button) { menuButton_ = button; }

    /// Call with every reading of the controller. `menuOpen`: VeloPlay's menu or settings lie over the picture.
    Output step(const ControllerState& pad, bool menuOpen);

private:
    Button menuButton_ = Button::Touchpad;
    bool bothDown_ = false;
    std::uint32_t kept_ = 0; // buttons the console does not get until they are released
};

} // namespace veloplay::input
