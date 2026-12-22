#include <gtest/gtest.h>

#include "input/PadGate.hpp"

using namespace veloplay::input;

namespace {
ControllerState pad(std::initializer_list<Button> buttons, std::int16_t leftX = 0) {
    ControllerState state;
    for (const Button button : buttons) state.buttons |= mask(button);
    state.leftX = leftX;
    return state;
}
} // namespace

TEST(PadGate, PassesEverythingOnWhileNoMenuIsOpen) {
    PadGate gate;
    const auto out = gate.step(pad({Button::Cross, Button::L1}, 1000), false);
    EXPECT_EQ(out.state, pad({Button::Cross, Button::L1}, 1000));
    EXPECT_FALSE(out.menuPressed);
    // Options and the touchpad each on their own belong to the game.
    EXPECT_TRUE(gate.step(pad({Button::Options}), false).state.pressed(Button::Options));
    EXPECT_FALSE(gate.step(pad({}), false).menuPressed);
    EXPECT_TRUE(gate.step(pad({Button::Touchpad}), false).state.pressed(Button::Touchpad));
}

TEST(PadGate, OpensTheMenuWithTwoButtonsAndKeepsThePressFromTheGame) {
    PadGate gate;
    EXPECT_FALSE(gate.step(pad({Button::Touchpad}), false).menuPressed);
    auto out = gate.step(pad({Button::Touchpad, Button::Options}), false);
    EXPECT_TRUE(out.menuPressed);
    EXPECT_EQ(out.state.buttons, 0u); // the game would open its own menu
    EXPECT_FALSE(gate.step(pad({Button::Touchpad, Button::Options}), true).menuPressed); // once per press
    // Let go one after the other: neither half counts as a press of its own.
    EXPECT_EQ(gate.step(pad({Button::Options}), false).state.buttons, 0u);
    EXPECT_EQ(gate.step(pad({}), false).state.buttons, 0u);
    EXPECT_TRUE(gate.step(pad({Button::Options}), false).state.pressed(Button::Options));
    // The same two close it again.
    EXPECT_TRUE(gate.step(pad({Button::Touchpad, Button::Options}), true).menuPressed);
}

TEST(PadGate, GivesTheGameNothingWhileTheMenuIsOpen) {
    PadGate gate;
    ControllerState held = pad({Button::Cross}, 20000);
    held.r2 = 255;
    held.motion.valid = true;
    EXPECT_EQ(gate.step(held, true).state, ControllerState{});
    // The Cross that chose "Resume" is still down: not for the game until it is let go. The stick is.
    auto out = gate.step(held, false).state;
    EXPECT_FALSE(out.pressed(Button::Cross));
    EXPECT_EQ(out.leftX, 20000);
    EXPECT_EQ(out.r2, 255);
    (void)gate.step(pad({}), false);
    EXPECT_TRUE(gate.step(held, false).state.pressed(Button::Cross));
}

TEST(PadGate, TakesCreateWhereThereIsNoTouchpad) {
    PadGate gate;
    gate.setMenuButton(Button::Create);
    EXPECT_FALSE(gate.step(pad({Button::Touchpad, Button::Options}), false).menuPressed);
    (void)gate.step(pad({}), false);
    EXPECT_TRUE(gate.step(pad({Button::Create, Button::Options}), false).menuPressed);
}
