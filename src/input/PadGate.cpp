#include "input/PadGate.hpp"

namespace veloplay::input {

PadGate::Output PadGate::step(const ControllerState& pad, bool menuOpen) {
    Output out;
    const bool both = pad.pressed(menuButton_) && pad.pressed(Button::Options);
    out.menuPressed = both && !bothDown_;
    bothDown_ = both;

    kept_ &= pad.buttons; // released: from now on it counts again
    if (both) kept_ |= mask(menuButton_) | mask(Button::Options);

    if (menuOpen) {
        kept_ |= pad.buttons;
        // Neutral, the motion sensors included: without a reading the session leaves the last one standing.
        return out;
    }
    out.state = pad;
    out.state.buttons &= ~kept_;
    return out;
}

} // namespace veloplay::input
