#include "ui/UiManager.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <iterator>
#include <span>
#include <vector>

#include <imgui.h>

#include "media/FramePacer.hpp"
#include "net/Socket.hpp"
#include "protocol/PsnAccount.hpp"
#include "protocol/Registration.hpp"
#include "ui/Widgets.hpp"

namespace veloplay::ui {

namespace {

// How long the pointer may rest over the game before it is hidden.
constexpr double kPointerRestSeconds = 1.5;

constexpr float kColumnWidth = 720.0f;
constexpr float kPageMargin = 32.0f;
// The bar at the top of a window without a frame from Windows, at 100 % scaling.
constexpr float kWindowBarHeight = 36.0f;
constexpr float kWindowBarButton = 46.0f;
constexpr float kSheetPadding = 28.0f;

const ImVec4& statusColor(const ConsoleEntry& console) {
    const Palette& p = palette();
    if (console.waking) return p.standby;
    switch (console.status) {
        case ConsoleStatus::Ready: return p.ready;
        case ConsoleStatus::Standby: return p.standby;
        case ConsoleStatus::Offline: break;
    }
    return p.offline;
}

std::string statusLine(const Strings& t, const ConsoleEntry& console) {
    std::string line;
    if (console.waking) line = t.statusWaking;
    else if (console.status == ConsoleStatus::Ready) line = t.statusReady;
    else if (console.status == ConsoleStatus::Standby) line = t.statusStandby;
    else if (console.viaInternet) line = t.statusViaInternet;
    else if (!console.sonyId.empty()) return t.statusFromSony; // only Sony's servers know it; that says it all
    else line = t.statusOffline;

    if (console.status == ConsoleStatus::Ready && !console.runningApp.empty()) {
        line += "  ·  " + format(t.nowRunning, {console.runningApp});
    }
    if (!console.address.empty()) line += "  ·  " + console.address;
    if (!console.registered) line += std::string("  ·  ") + t.notPaired;
    return line;
}

/// "Akku 80 %", with "lädt" on the cable; empty if the controller does not tell.
std::string batteryText(const Strings& t, const input::ControllerInfo& controller) {
    if (controller.batteryPercent < 0) return {};
    return format(controller.charging ? t.batteryCharging : t.batteryValue, {std::to_string(controller.batteryPercent)});
}

std::string controllerLine(const Strings& t, const UiModel& model) {
    if (!model.controllerConnected) return t.controllerNone;
    std::string line = model.controller.name;
    if (model.controller.connection == input::ConnectionType::Usb) line += std::string("  ·  ") + t.viaUsb;
    if (model.controller.connection == input::ConnectionType::Bluetooth) line += std::string("  ·  ") + t.viaBluetooth;
    if (const std::string battery = batteryText(t, model.controller); !battery.empty()) line += "  ·  " + battery;
    return line;
}

std::string noticeText(const Strings& t, const Notice& notice) {
    const char* pattern = "";
    switch (notice.topic) {
        case Notice::Topic::WakeTimedOut: pattern = t.noticeWakeTimedOut; break;
        case Notice::Topic::WakeFailed: pattern = t.noticeWakeFailed; break;
        case Notice::Topic::ConfigSaveFailed: pattern = t.noticeConfigSaveFailed; break;
        case Notice::Topic::ConfigLoadFailed: pattern = t.noticeConfigLoadFailed; break;
        case Notice::Topic::DiscoveryFailed: pattern = t.noticeDiscoveryFailed; break;
        case Notice::Topic::RemoteApiFailed: pattern = t.noticeRemoteApiFailed; break;
        case Notice::Topic::SessionRefused: pattern = t.noticeSessionRefused; break;
        case Notice::Topic::SessionInUse: pattern = t.noticeSessionInUse; break;
        case Notice::Topic::SessionVersionMismatch: pattern = t.noticeSessionVersionMismatch; break;
        case Notice::Topic::SessionConsoleCrashed: pattern = t.noticeSessionConsoleCrashed; break;
        case Notice::Topic::SessionSetupFailed: pattern = t.noticeSessionSetupFailed; break;
        case Notice::Topic::SessionLost: pattern = t.noticeSessionLost; break;
        case Notice::Topic::SleepFailed: pattern = t.noticeSleepFailed; break;
        case Notice::Topic::BitrateLowered: pattern = t.noticeBitrateLowered; break;
        case Notice::Topic::PsnNoAnswer: pattern = t.noticePsnNoAnswer; break;
        case Notice::Topic::PsnUnreachable: pattern = t.noticePsnUnreachable; break;
        case Notice::Topic::PsnFailed: pattern = t.noticePsnFailed; break;
        case Notice::Topic::PsnPairFailed: pattern = t.noticePsnPairFailed; break;
    }
    return format(pattern, {notice.detail});
}

const char* pairingFailureText(const Strings& t, ErrorCode code) {
    switch (code) {
        case ErrorCode::Timeout: return t.failTimeout;
        case ErrorCode::Rejected: return t.failRejected;
        case ErrorCode::Network: return t.failNetwork;
        default: return t.failOther;
    }
}

// Vertical rhythm: ImGui's automatic item spacing is switched off inside the
// dashboard and the sheets, and every gap is written out with space(). The
// distances come from one scale: 4, 6, 8, 12, 16, 24, 32.

/// A caption that explains the control above it.
void hint(std::string_view text) {
    space(6.0f);
    paragraph(TextStyle::Caption, text, palette().textSecondary);
}

/// Heading of a group of settings.
void sectionTitle(std::string_view text, bool first = false) {
    if (!first) space(20.0f);
    label(TextStyle::Strong, text);
    space(8.0f);
}

/// A choice this platform does not have: shown standing on "off", everything else greyed out, and nothing
/// written back, so the stored value stays for a platform that has it.
void unavailableChoice(const char* id, std::span<const char* const> labels, int offIndex, float width = 0.0f) {
    unsigned disabled = 0;
    for (int i = 0; i < static_cast<int>(labels.size()); ++i) {
        if (i != offIndex) disabled |= 1u << i;
    }
    (void)segmented(id, labels, offIndex, width, disabled);
}

/// What the shell found, as rows of a name and a value. Rows nothing is known for are left out.
std::vector<std::pair<std::string, std::string>> hardwareFacts(const Strings& t, const HardwareInfo& info) {
    std::vector<std::pair<std::string, std::string>> rows;
    std::string graphics = info.gpuName.empty() ? std::string(t.hwUnknown) : info.gpuName;
    if (info.softwareRenderer) graphics = t.hwSoftware;
    else if (info.integratedGpu) graphics = format(t.hwIntegrated, {graphics});
    rows.emplace_back(t.hwGraphics, graphics);
    const std::string threads = std::to_string(info.cpuThreads);
    if (!info.cpuName.empty() && info.cpuThreads > 0) rows.emplace_back(t.hwProcessor, format(t.hwThreads, {info.cpuName, threads}));
    else if (!info.cpuName.empty()) rows.emplace_back(t.hwProcessor, info.cpuName);
    else if (info.cpuThreads > 0) rows.emplace_back(t.hwProcessor, format(t.hwThreadsOnly, {threads}));
    if (info.systemMemoryMb > 0) {
        const auto gigabytes = static_cast<long>(std::lround(static_cast<double>(info.systemMemoryMb) / 1024.0));
        rows.emplace_back(t.hwMemory, format(t.hwGigabytes, {std::to_string(gigabytes)}));
    }
    if (info.screenWidth > 0 && info.screenHeight > 0) {
        // A screen that does not say its rate (a virtual one, some remote desktops) gets no "0 Hz".
        std::string value = format(t.hwScreenValue, {std::to_string(info.screenWidth), std::to_string(info.screenHeight),
                                                     std::to_string(static_cast<long>(std::lround(info.screenHz)))});
        if (info.screenHz < 1.0) value = std::to_string(info.screenWidth) + " x " + std::to_string(info.screenHeight);
        rows.emplace_back(t.hwScreen, value);
    }
    rows.emplace_back(t.hwSystem, info.os == HardwareInfo::Os::Linux ? "Linux" : "Windows");
    return rows;
}

/// Rows of a name on the left and its value in a column, the value wrapping inside its column.
void factTable(const std::vector<std::pair<std::string, std::string>>& rows) {
    const Palette& p = palette();
    float column = 0.0f;
    for (const auto& row : rows) column = std::max(column, measure(TextStyle::Body, row.first).x);
    column += px(16.0f);
    for (const auto& [name, value] : rows) {
        const ImVec2 start = ImGui::GetCursorScreenPos();
        drawText(ImGui::GetWindowDrawList(), start, TextStyle::Body, p.textSecondary, name);
        ImGui::Indent(column);
        paragraph(TextStyle::Body, value, p.text);
        ImGui::Unindent(column);
        space(6.0f);
    }
}

/// Two boxes and an arrow above the picture settings: what the console
/// sends on the left, what reaches the screen on the right. The box that
/// belongs to the open tab is outlined, so it is clear which side the
/// controls below change.
void flowStrip(const Strings& t, const UiModel& model, const AppConfig& config, bool outputSide) {
    const Palette& p = palette();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = px(32.0f);
    const float boxWidth = (width - gap) * 0.5f;
    const float pad = px(12.0f);
    const float captionHeight = measure(TextStyle::Caption, "X").y;
    const float valueHeight = measure(TextStyle::Strong, "X").y;
    const float height = pad * 2.0f + captionHeight + px(4.0f) + valueHeight;
    const ImVec2 origin = ImGui::GetCursorScreenPos();

    // With "automatic" the program's own choice, the values from this screen otherwise.
    const StreamSettings& stream = isAutomatic(config) ? model.requestedStream : config.stream;
    const int mbit = static_cast<int>(std::lround(static_cast<float>(stream.bitrateKbps) / 1000.0f));
    const std::string input = std::to_string(stream.height) + "p  ·  " + std::to_string(stream.fps) + " fps  ·  " +
                              format(t.bitrateValue, {std::to_string(mbit)});
    // What the platform lacks does not happen, whatever the settings hold.
    const int factor = model.platform.frameGeneration
                           ? media::frameGenerationFactorFor(config.graphics.frameGenerationFactor, stream.fps, model.displayHz)
                           : 1;
    std::string output = std::to_string(stream.fps * factor) + " fps";
    if (model.platform.upscaling && config.graphics.superResolutionLevel > 0) output += std::string("  ·  ") + t.flowUpscaled;
    if (model.platform.upscaling && config.graphics.sharpness > 0.0f) output += std::string("  ·  ") + t.flowSharpened;

    const auto box = [&](float x, const char* caption, const std::string& value, bool active) {
        const ImVec2 min(origin.x + x, origin.y);
        const ImVec2 max(min.x + boxWidth, min.y + height);
        fill(draw, min, max, toU32(p.control), px(10.0f));
        if (active) draw->AddRect(min, max, toU32(p.accent), px(10.0f), 0, px(1.5f));
        draw->PushClipRect(min, ImVec2(max.x - pad * 0.5f, max.y), true);
        drawText(draw, ImVec2(min.x + pad, min.y + pad), TextStyle::Caption, active ? p.textSecondary : p.textTertiary,
                 caption);
        drawText(draw, ImVec2(min.x + pad, min.y + pad + captionHeight + px(4.0f)), TextStyle::Strong,
                 active ? p.text : p.textSecondary, value);
        draw->PopClipRect();
    };
    box(0.0f, t.flowInput, input, !outputSide);
    box(boxWidth + gap, t.flowOutput, output, outputSide);

    // The arrow between them.
    const ImU32 ink = toU32(p.textTertiary);
    const float midY = origin.y + height * 0.5f;
    const float left = origin.x + boxWidth + px(9.0f);
    const float right = origin.x + boxWidth + gap - px(9.0f);
    const float head = px(4.0f);
    draw->AddLine(ImVec2(left, midY), ImVec2(right, midY), ink, px(1.5f));
    draw->AddLine(ImVec2(right - head, midY - head), ImVec2(right, midY), ink, px(1.5f));
    draw->AddLine(ImVec2(right - head, midY + head), ImVec2(right, midY), ink, px(1.5f));

    ImGui::Dummy(ImVec2(width, height));
}

struct BannerButton {
    const char* label;
    ButtonKind kind;
};

/// A full-width row with a coloured dot, a message and buttons on the right.
/// Returns the index of the button that was clicked, or -1. A `progress`
/// between 0 and 1 draws a thin bar along the bottom edge. `detail` is a
/// technical second line in small print.
int banner(const ImVec4& tone, const std::string& message, std::initializer_list<BannerButton> buttons,
           float progress = -1.0f, const std::string& detail = {}) {
    const Palette& p = palette();
    const float width = ImGui::GetContentRegionAvail().x;
    const float pad = px(20.0f);
    const float textX = pad + px(22.0f);

    float buttonsWidth = 0.0f;
    for (const BannerButton& entry : buttons) buttonsWidth += buttonSize(entry.label).x + px(8.0f);
    const float textWidth = width - textX - buttonsWidth - px(12.0f);

    pushText(TextStyle::Body);
    const float lineHeight = ImGui::GetFontSize();
    const ImVec2 messageSize = ImGui::CalcTextSize(message.c_str(), nullptr, false, textWidth);
    popText();
    ImVec2 detailSize(0.0f, 0.0f);
    if (!detail.empty()) {
        pushText(TextStyle::Caption);
        detailSize = ImGui::CalcTextSize(detail.c_str(), nullptr, false, textWidth);
        popText();
    }
    const float detailGap = detail.empty() ? 0.0f : px(4.0f);
    const ImVec2 textSize(messageSize.x, messageSize.y + detailGap + detailSize.y);
    const float height = std::max(textSize.y, px(36.0f)) + 2.0f * px(12.0f);
    const float textY = (height - textSize.y) * 0.5f;

    const ImVec2 min = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.surface), px(14.0f));
    // The dot sits on the first line of text, however many lines follow.
    statusDot(draw, ImVec2(min.x + pad + px(5.0f), min.y + textY + lineHeight * 0.5f + px(1.0f)), tone, false);

    if (progress >= 0.0f) {
        const float inset = px(14.0f);
        const float y = min.y + height - px(3.0f);
        const float full = width - 2.0f * inset;
        fill(draw, ImVec2(min.x + inset, y), ImVec2(min.x + inset + full, y + px(3.0f)), toU32(p.control), px(1.5f));
        fill(draw, ImVec2(min.x + inset, y),
                            ImVec2(min.x + inset + full * std::clamp(progress, 0.0f, 1.0f), y + px(3.0f)),
                            toU32(p.accentHover), px(1.5f));
    }

    ImGui::SetCursorScreenPos(ImVec2(min.x + textX, min.y + textY));
    pushText(TextStyle::Body);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + textWidth);
    ImGui::TextUnformatted(message.c_str());
    ImGui::PopTextWrapPos();
    popText();
    if (!detail.empty()) {
        ImGui::SetCursorScreenPos(ImVec2(min.x + textX, min.y + textY + messageSize.y + detailGap));
        pushText(TextStyle::Caption);
        ImGui::PushStyleColor(ImGuiCol_Text, p.textTertiary);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + textWidth);
        ImGui::TextUnformatted(detail.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        popText();
    }

    int clicked = -1;
    int index = 0;
    float x = min.x + width - px(8.0f) - buttonsWidth + px(4.0f);
    for (const BannerButton& entry : buttons) {
        ImGui::SetCursorScreenPos(ImVec2(x, min.y + (height - px(36.0f)) * 0.5f));
        if (button(entry.label, entry.kind)) clicked = index;
        x += buttonSize(entry.label).x + px(8.0f);
        ++index;
    }

    ImGui::SetCursorScreenPos(min);
    ImGui::Dummy(ImVec2(width, height));
    return clicked;
}

const ImVec4& qualityColor(protocol::LinkQuality quality) {
    const Palette& p = palette();
    switch (quality) {
        case protocol::LinkQuality::Excellent:
        case protocol::LinkQuality::Good: return p.ready;
        case protocol::LinkQuality::Fair: return p.standby;
        case protocol::LinkQuality::Poor: return p.danger;
        case protocol::LinkQuality::Unknown: break;
    }
    return p.offline;
}

/// Escape on the keyboard, Circle on the controller.
bool cancelPressed() {
    return ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
}

/// The button that opens the menu together with Options; see input::PadGate.
const char* padMenuButton(const UiModel& model) { return model.controller.hasTouchpad ? "Touchpad" : "Create"; }

void pushExplicitSpacing() { ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8.0f), 0.0f)); }
void popExplicitSpacing() { ImGui::PopStyleVar(); }

/// Places the cursor so that content of `width` ends at the right edge.
void alignRight(float width) {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - width));
}

// Defined further down, with the settings for keys and mouse.
std::string keyLabel(const Strings& t, int code);
std::string controlLabel(const Strings& t, input::PadControl control);

// Left column: what the left hand does on a controller. Right column: the right hand.
constexpr std::array<input::PadControl, 13> kLeftHand = {
    input::PadControl::L2,            input::PadControl::L1,             input::PadControl::LeftStickUp,
    input::PadControl::LeftStickLeft, input::PadControl::LeftStickDown,  input::PadControl::LeftStickRight,
    input::PadControl::L3,            input::PadControl::DpadUp,         input::PadControl::DpadLeft,
    input::PadControl::DpadDown,      input::PadControl::DpadRight,      input::PadControl::Create,
    input::PadControl::Touchpad,
};
constexpr std::array<input::PadControl, 13> kRightHand = {
    input::PadControl::R2,            input::PadControl::R1,             input::PadControl::Triangle,
    input::PadControl::Circle,        input::PadControl::Cross,          input::PadControl::Square,
    input::PadControl::R3,            input::PadControl::Options,        input::PadControl::Ps,
    input::PadControl::RightStickUp,  input::PadControl::RightStickLeft, input::PadControl::RightStickDown,
    input::PadControl::RightStickRight,
};

} // namespace

UiManager::UiManager(IUiActions& actions) : actions_(actions), text_(&strings(Language::English)) {}

void UiManager::configure(const Fonts& fonts, float scale, std::string_view systemLanguage) {
    Context& ctx = context();
    ctx.fonts = fonts;
    ctx.scale = scale;
    systemLanguage_ = std::string(systemLanguage);
    applyTheme(scale);
}

void UiManager::feedNavigation(const UiModel& model) {
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    if (!model.controllerConnected) return;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    using input::Button;
    input::ControllerState s = model.controllerState;
    // During a stream the controller belongs to the console. A press of Cross
    // must not also click a button in this window, unless the menu lies over
    // the picture; then the console gets nothing (input::PadGate). The buttons
    // that opened the menu have to be let go before they count in it.
    if (model.state == AppState::Streaming) {
        if (!menuOverPicture_ && !padFed_) return;
        if (!menuOverPicture_) padReleased_ = false;
        else if (s.buttons == 0) padReleased_ = true;
        if (!padReleased_) s = {};
    }
    padFed_ = model.state != AppState::Streaming || menuOverPicture_;
    if (!padFed_) {
        s = {}; // once, so nothing stays held down in here while the game has the controller
    }
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, s.pressed(Button::Cross));
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, s.pressed(Button::Circle));
    io.AddKeyEvent(ImGuiKey_GamepadFaceLeft, s.pressed(Button::Square));
    io.AddKeyEvent(ImGuiKey_GamepadFaceUp, s.pressed(Button::Triangle));
    io.AddKeyEvent(ImGuiKey_GamepadDpadUp, s.pressed(Button::DpadUp));
    io.AddKeyEvent(ImGuiKey_GamepadDpadDown, s.pressed(Button::DpadDown));
    io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, s.pressed(Button::DpadLeft));
    io.AddKeyEvent(ImGuiKey_GamepadDpadRight, s.pressed(Button::DpadRight));
    io.AddKeyEvent(ImGuiKey_GamepadL1, s.pressed(Button::L1));
    io.AddKeyEvent(ImGuiKey_GamepadR1, s.pressed(Button::R1));
    io.AddKeyEvent(ImGuiKey_GamepadStart, s.pressed(Button::Options));

    const auto axis = [&](ImGuiKey negative, ImGuiKey positive, std::int16_t value) {
        const float v = static_cast<float>(value) / 32767.0f;
        io.AddKeyAnalogEvent(negative, v < -0.3f, std::max(0.0f, -v));
        io.AddKeyAnalogEvent(positive, v > 0.3f, std::max(0.0f, v));
    };
    axis(ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, s.leftX);
    axis(ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickDown, s.leftY);
}

void UiManager::openPairing(std::optional<std::string> address) {
    sheet_ = Sheet::Pairing;
    ++sheetGeneration_;
    pairingPin_.clear();
    accountPrefilled_ = false;
    if (address) {
        pairingAddress_ = std::move(*address);
        pairingStep_ = PairingStep::Account;
    } else {
        pairingAddress_.clear();
        pairingStep_ = PairingStep::Console;
    }
}

void UiManager::openSettings(SettingsTab tab) {
    sheet_ = Sheet::Settings;
    ++sheetGeneration_;
    settingsTab_ = tab;
    if (tab == SettingsTab::Controller || tab == SettingsTab::Keyboard || tab == SettingsTab::Wheel) controlsTab_ = tab;
    if (tab == SettingsTab::Stream || tab == SettingsTab::Network) inputTab_ = tab;
    if (tab == SettingsTab::Advanced || tab == SettingsTab::Sound || tab == SettingsTab::Connection ||
        tab == SettingsTab::Extras) {
        advancedTab_ = tab;
    }
    hardwareResetAsking_ = false;
    editedGameChosen_ = false; // the key layout shown is picked anew: the one in use now
}

void UiManager::openConnection(std::string_view hostId) {
    sheet_ = Sheet::Connection;
    ++sheetGeneration_;
    adviceApplied_ = false;
    actions_.startConnectionTest(hostId);
}

void UiManager::closeSheet() { sheet_ = Sheet::None; }

std::string UiManager::number(float value, int decimals) const {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, static_cast<double>(value));
    std::string result = buffer;
    // German writes the decimal separator as a comma.
    if (german_) std::replace(result.begin(), result.end(), '.', ',');
    return result;
}

void UiManager::setPairingInputs(std::string address, std::string account, std::string pin) {
    pairingAddress_ = std::move(address);
    pairingAccount_ = std::move(account);
    pairingPin_ = std::move(pin);
    accountPrefilled_ = true;
}

void UiManager::draw(const UiModel& model) {
    Context& ctx = context();
    const std::string_view languageSetting = model.config ? std::string_view(model.config->language) : "auto";
    const Language language = resolveLanguage(languageSetting, systemLanguage_);
    german_ = language == Language::German;
    text_ = &strings(language);
    ctx.text = text_;
    ctx.animator.setReducedMotion(model.reducedMotion);
    // A test effect on the triggers belongs to the page it is switched on
    // from. Once that page is gone, the triggers are let go.
    if (!controllerTabDrawn_ && triggerTest_ != 0) {
        triggerTest_ = 0;
        actions_.testTriggers(0);
    }
    controllerTabDrawn_ = false;

    pictureOwnsInput_ = false;
    menuOverPicture_ = false;
    const bool padMenu = std::exchange(padMenuPressesSeen_, model.padMenuPresses) != model.padMenuPresses;
    const bool inSession = model.state == AppState::Connecting || model.state == AppState::Streaming ||
                           model.state == AppState::Reconnecting || model.state == AppState::Disconnecting;
    if (inSession) {
        // Once the picture is there it owns the window. Esc brings the menu up.
        const bool presenting = model.state == AppState::Streaming && model.stream && model.stream->presenting;
        // No sheet survives into a session; it would reappear over the
        // dashboard later. The one exception is the settings sheet opened
        // from the menu over the running picture.
        bool settingsInGame = settingsFromGame_ && presenting && sheet_ == Sheet::Settings;
        // The controller's two buttons go straight back to the game, also from the settings.
        const bool padCloses = padMenu && settingsInGame;
        if (padCloses) settingsInGame = false;
        if (!settingsInGame) {
            sheet_ = Sheet::None;
            openedSheet_ = Sheet::None;
            settingsFromGame_ = false;
        }
        if (!presenting) pauseMenu_ = false;
        else if (padCloses) pauseMenu_ = false;
        else if (!settingsInGame) {
            const bool toggled = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || padMenu ||
                                 (pauseMenu_ && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
            if (toggled) {
                pauseMenu_ = !pauseMenu_;
                menuOpenedByPad_ = pauseMenu_ && padMenu;
            }
        }

        if (settingsInGame) {
            drawSheets(model); // closing it leads back to the menu
        } else if (!presenting || pauseMenu_) {
            drawSession(model);
        } else if (model.session.connectedSeconds < 8) {
            // A reminder of the keys, gone after a few seconds.
            const Palette& p = palette();
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            // Whoever holds a controller reads how to reach the menu with it, the others the keys.
            const std::string keys = model.controllerConnected && !model.session.capture
                                         ? format(text_->streamPadKeys, {padMenuButton(model)})
                                         : std::string(text_->streamKeys);
            const ImVec2 size = measure(TextStyle::Caption, keys);
            const ImVec2 min(viewport->Pos.x + (viewport->Size.x - size.x) * 0.5f - px(12.0f),
                             viewport->Pos.y + viewport->Size.y - size.y - px(36.0f));
            ImDrawList* draw = ImGui::GetForegroundDrawList();
            fill(draw, min, ImVec2(min.x + size.x + px(24.0f), min.y + size.y + px(12.0f)),
                                toU32(p.background, 0.80f), px(10.0f));
            drawText(draw, ImVec2(min.x + px(12.0f), min.y + px(6.0f)), TextStyle::Caption, p.text, keys);
        }
        // The menu names the figures that matter itself; the display would only lie across it.
        const bool menuOpen = presenting && pauseMenu_ && !settingsInGame;
        // Every frame, so the menu fades in each time it is opened.
        menuShown_ = context().animator.to(static_cast<ImGuiID>(0x5A1E7100), menuOpen ? 1.0f : 0.0f, 0.16f, 0.0f);
        if (model.stream && !menuOpen) drawStreamOverlay(model);
        // Over the picture only; the screens before and around it say more than a note could.
        if (presenting && !pauseMenu_ && !settingsInGame) {
            drawStreamAlerts(model);
            drawUpscalingNote(model);
            drawCaptureNote(model);
            drawKeyOverlay(model);
            drawMicrophoneBadge(model);
            drawRecordingBadge(model);
        } else {
            upscalingNoteFor_ = 0.0;
            keyOverlay_ = false; // a menu is open; the layout does not come back by itself
        }
        pictureOwnsInput_ = presenting && !pauseMenu_ && !settingsInGame;
        menuOverPicture_ = presenting && !pictureOwnsInput_;
        // While the picture has the window to itself there is no bar: nothing but the game. The
        // pointer at the top edge brings it over the picture, which keeps its size; it leaves
        // once the pointer leaves it. Mouse and keys given to the game hold the pointer elsewhere.
        windowBarHeight_ = 0.0f;
        windowBarButtonsWidth_ = 0.0f;
        if (!pictureOwnsInput_) {
            drawWindowBar(model);
        } else {
            const ImGuiIO& io = ImGui::GetIO();
            const float y = io.MousePos.y - ImGui::GetMainViewport()->Pos.y;
            const bool inside = ImGui::IsMousePosValid() && ImGui::GetMainViewport()->Size.x > 0.0f && y >= -1.0f;
            barPeek_ = inside && (y <= px(2.0f) || (barPeek_ && y <= px(kWindowBarHeight) + px(12.0f)));
            const float shown = context().animator.to(static_cast<ImGuiID>(0x5A1E7400), barPeek_ ? 1.0f : 0.0f, 0.12f, 0.0f);
            if (shown > 0.01f) drawWindowBar(model, shown);
            // A pointer resting over the game is in the way. It goes after a moment of stillness, as in a video
            // player, and comes back with the first move; over the bar it stays.
            const double now = ImGui::GetTime();
            if (io.MousePos.x != pointerAt_.x || io.MousePos.y != pointerAt_.y || io.MouseDown[0] || io.MouseDown[1]) {
                pointerAt_ = io.MousePos;
                pointerMovedAt_ = now;
            }
            if (!barPeek_ && now - pointerMovedAt_ >= kPointerRestSeconds) ImGui::SetMouseCursor(ImGuiMouseCursor_None);
        }
        return;
    }
    if (std::exchange(settingsFromGame_, false)) {
        // Settings opened in the game do not follow onto the dashboard.
        sheet_ = Sheet::None;
        openedSheet_ = Sheet::None;
    }
    pauseMenu_ = false;
    loginPin_.clear();
    // The note about the hardware comes by itself on the first start, once nothing else is open; it
    // goes once it was answered.
    if (model.hardware.note != UiModel::HardwareView::Note::None && sheet_ == Sheet::None) {
        sheet_ = Sheet::Hardware;
        ++sheetGeneration_;
    } else if (sheet_ == Sheet::Hardware && model.hardware.note == UiModel::HardwareView::Note::None) {
        sheet_ = Sheet::None;
    }
    drawDashboard(model);
    drawSheets(model);
    drawWindowBar(model);
}

// ---- dashboard ---------------------------------------------------------

void UiManager::drawDashboard(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    // Steering with a controller or the keyboard needs a window that has the
    // focus. Nothing gives this one the focus by itself: it is no pop-up and
    // nobody has clicked it yet.
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow) &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        ImGui::SetNextWindowFocus();
    }
    ImGui::Begin("dashboard", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

    // One centred column. Wide windows get calm margins instead of stretched rows.
    const float margin = px(kPageMargin);
    const float column = std::min(px(kColumnWidth), viewport->Size.x - 2.0f * margin);
    ImGui::SetCursorPos(ImVec2(std::floor((viewport->Size.x - column) * 0.5f), 0.0f));
    ImGui::BeginChild("column", ImVec2(column, 0.0f), ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    pushExplicitSpacing();

    space(model.ownWindowBar ? 28.0f + kWindowBarHeight : 28.0f);
    drawHeader(model);
    space(24.0f);
    drawUpdateBanner(model);
    drawNotices(model);

    if (model.consoles.empty()) {
        drawEmptyState(model);
    } else {
        for (int i = 0; i < static_cast<int>(model.consoles.size()); ++i) {
            drawConsoleRow(model, model.consoles[i], i);
            space(10.0f);
        }
        if (edgeButton(t.addConsole)) openPairing();
        // A paired console that does not answer: perhaps this PC is not at home. Say how that works.
        const bool pairedMissing = std::any_of(model.consoles.begin(), model.consoles.end(), [](const ConsoleEntry& c) {
            return c.registered && c.status == ConsoleStatus::Offline && !c.viaInternet;
        });
        if (pairedMissing && edgeButton(t.awayHelp, ButtonKind::Link)) actions_.openHelp("away");
        space(24.0f);
        drawModePicker(model);
    }
    drawCaptureCards(model);

    // Footer: what this build can do, and on which graphics card it runs.
    space(32.0f);
    hairline();
    space(12.0f);
    // How to get around without a mouse, for whoever sits on the sofa with the controller.
    if (model.controllerConnected) {
        paragraph(TextStyle::Caption, t.padHints, p.textSecondary);
        space(6.0f);
    }
    paragraph(TextStyle::Caption, format(t.previewNote, {VELOPLAY_VERSION}), p.textTertiary);
    if (!model.gpuName.empty()) {
        space(4.0f);
        label(TextStyle::Caption, format(t.graphicsCard, {model.gpuName}), p.textTertiary);
    }
    space(24.0f);

    popExplicitSpacing();
    ImGui::EndChild();
    ImGui::End();
}

void UiManager::drawHeader(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = px(36.0f);
    ImDrawList* draw = ImGui::GetWindowDrawList();

    if (model.ownWindowBar) {
        // Mark and name are in the bar at the top of the window; here stands what the page is about.
        const ImVec2 titleSize = measure(TextStyle::Title, t.consolesTitle);
        drawText(draw, ImVec2(start.x, start.y + (height - titleSize.y) * 0.5f), TextStyle::Title, p.text, t.consolesTitle);
    } else {
        const float mark = px(28.0f);
        drawLogo(draw, ImVec2(start.x, start.y + (height - mark) * 0.5f), mark);
        const ImVec2 nameSize = measure(TextStyle::Title, "VeloPlay");
        drawText(draw, ImVec2(start.x + mark + px(10.0f), start.y + (height - nameSize.y) * 0.5f), TextStyle::Title, p.text,
                 "VeloPlay");
    }

    const ImVec2 settingsSize = buttonSize(t.settings);
    ImGui::SetCursorScreenPos(ImVec2(start.x + width - settingsSize.x, start.y));
    // On a controller, Options opens the settings from anywhere on this page.
    if (button(t.settings, ButtonKind::Secondary) || (sheet_ == Sheet::None && ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false))) openSettings();

    // Controller status sits left of the settings button.
    const std::string controller = controllerLine(t, model);
    const ImVec2 controllerSize = measure(TextStyle::Body, controller);
    const float textX = start.x + width - settingsSize.x - px(20.0f) - controllerSize.x;
    statusDot(draw, ImVec2(textX - px(14.0f), start.y + height * 0.5f + px(1.0f)),
              model.controllerConnected ? p.ready : p.offline, false);
    drawText(draw, ImVec2(textX, start.y + (height - controllerSize.y) * 0.5f), TextStyle::Body,
             model.controllerConnected ? p.text : p.textSecondary, controller);

    ImGui::SetCursorScreenPos(start);
    ImGui::Dummy(ImVec2(width, height));
}

void UiManager::drawUpdateBanner(const UiModel& model) {
    if (!model.updaterAvailable) return;
    const Strings& t = *text_;
    const Palette& p = palette();
    const update::UpdateStatus& status = model.update;
    const std::string version = status.latest.toString();
    using Phase = update::UpdateStatus::Phase;

    ImGui::PushID("update");
    switch (status.phase) {
        case Phase::Available: {
            const int clicked = banner(p.accentHover, format(t.updateAvailable, {version}),
                                       {{t.updateNotes, ButtonKind::Quiet}, {t.updateInstall, ButtonKind::Primary}});
            if (clicked == 0) actions_.openHelp("release-notes");
            if (clicked == 1) actions_.installUpdate();
            break;
        }
        case Phase::Downloading: {
            const std::string percent = std::to_string(static_cast<int>(std::lround(status.progress * 100.0f)));
            banner(p.accentHover, format(t.updateDownloading, {version, percent}), {}, status.progress);
            break;
        }
        case Phase::Installing:
            banner(p.accentHover, format(t.updateInstalling, {version}), {}, 1.0f);
            break;
        case Phase::RestartNeeded:
            if (banner(p.ready, format(t.updateRestart, {version}), {{t.restartNow, ButtonKind::Primary}}) == 0) {
                actions_.restart();
            }
            break;
        case Phase::Failed: {
            // A check that failed quietly at startup is not shown here; the
            // settings say more. This is for an installation the user started.
            if (!status.failedDuringInstall) {
                ImGui::PopID();
                return;
            }
            const bool retryHelps = status.error == update::UpdateError::Checksum ||
                                    status.error == update::UpdateError::Network;
            const char* message = status.error == update::UpdateError::Checksum      ? t.updateFailChecksum
                                  : status.error == update::UpdateError::Network     ? t.updateFailNetwork
                                  : status.error == update::UpdateError::NotWritable ? t.updateFailWrite
                                                                                     : t.updateFailArchive;
            if (retryHelps) {
                if (banner(p.danger, message, {{t.retry, ButtonKind::Secondary}}) == 0) actions_.installUpdate();
            } else {
                if (banner(p.danger, message, {{t.openDownloads, ButtonKind::Secondary}}) == 0) actions_.openHelp("releases");
            }
            break;
        }
        default:
            ImGui::PopID();
            return;
    }
    ImGui::PopID();
    space(16.0f);
}

void UiManager::drawNotices(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    for (std::size_t i = 0; i < model.notices.size(); ++i) {
        const Notice& notice = model.notices[i];
        ImGui::PushID(static_cast<int>(i));
        const ImVec4& tone = notice.kind == Notice::Kind::Error ? p.danger : p.standby;
        if (banner(tone, noticeText(t, notice), {{t.close, ButtonKind::Quiet}}, -1.0f, notice.technical) == 0) {
            actions_.dismissNotice(i);
        }
        ImGui::PopID();
        space(10.0f);
    }
    if (!model.notices.empty()) space(6.0f);
}

void UiManager::drawEmptyState(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    space(32.0f);

    if (model.discoveryRunning) {
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float titleHeight = measure(TextStyle::Display, t.searchTitle).y;
        ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + (titleHeight - px(22.0f)) * 0.5f + px(1.0f)));
        spinner(11.0f);
        ImGui::SetCursorScreenPos(ImVec2(start.x + px(34.0f), start.y));
    }
    label(TextStyle::Display, t.searchTitle);
    space(8.0f);
    paragraph(TextStyle::Body, t.searchBody, p.textSecondary);
    space(14.0f);

    // Conditions that all have to hold, so a short list is the honest form.
    const char* firewall = model.platform.os == HardwareInfo::Os::Linux ? t.searchCheckFirewallLinux : t.searchCheckFirewall;
    for (const char* line : {t.searchCheckPower, t.searchCheckNetwork, t.searchCheckRemotePlay, firewall}) {
        const ImVec2 start = ImGui::GetCursorScreenPos();
        pushText(TextStyle::Body);
        const float lineHeight = ImGui::GetFontSize();
        popText();
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(start.x + px(5.0f), start.y + lineHeight * 0.5f + px(1.0f)),
                                                    px(2.0f), toU32(p.textTertiary));
        ImGui::Indent(px(18.0f));
        paragraph(TextStyle::Body, line, p.text);
        ImGui::Unindent(px(18.0f));
        space(8.0f);
    }
    space(16.0f);
    if (button(t.enterAddress, ButtonKind::Secondary)) openPairing();
}

/// Capture cards (and cameras, which Windows lists the same way), only when there are any. Beta: nobody could
/// try one on real hardware yet.
void UiManager::drawCaptureCards(const UiModel& model) {
    if (model.captureDevices.empty() || !model.platform.captureCards) return;
    const Strings& t = *text_;
    const Palette& p = palette();
    space(32.0f);
    {
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float titleHeight = measure(TextStyle::Strong, t.captureCards).y;
        label(TextStyle::Strong, t.captureCards);
        const float titleWidth = measure(TextStyle::Strong, t.captureCards).x;
        const float pillHeight = measure(TextStyle::Caption, t.beta).y + px(4.0f);
        ImGui::SetCursorScreenPos(ImVec2(start.x + titleWidth + px(10.0f), start.y + (titleHeight - pillHeight) * 0.5f));
        pill(t.beta, p.beta);
        ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + std::max(titleHeight, pillHeight)));
    }
    space(6.0f);
    paragraph(TextStyle::Caption, model.platform.os == HardwareInfo::Os::Linux ? t.captureCardsHintLinux : t.captureCardsHint,
              p.textSecondary);
    space(12.0f);
    const bool idle = model.state == AppState::Idle || model.state == AppState::Error;
    for (int i = 0; i < static_cast<int>(model.captureDevices.size()); ++i) {
        const CaptureDevice& device = model.captureDevices[static_cast<std::size_t>(i)];
        ImGui::PushID(i);
        const float width = ImGui::GetContentRegionAvail().x;
        const float height = px(60.0f);
        const ImVec2 min = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.surface), px(14.0f));
        const ImVec2 nameSize = measure(TextStyle::Strong, device.name);
        // The name gives way to the button; a long one is cut off at the row's edge, not under the button.
        const float buttonWidth = buttonSize(t.captureShow).x;
        draw->PushClipRect(min, ImVec2(min.x + width - buttonWidth - px(28.0f), min.y + height), true);
        drawText(draw, ImVec2(min.x + px(20.0f), min.y + (height - nameSize.y) * 0.5f), TextStyle::Strong, p.text,
                 device.name);
        draw->PopClipRect();
        ImGui::SetCursorScreenPos(ImVec2(min.x + width - px(12.0f) - buttonWidth, min.y + (height - px(36.0f)) * 0.5f));
        if (button(t.captureShow, ButtonKind::Secondary, ImVec2(0, 0), idle)) actions_.showCapture(device.id);
        ImGui::SetCursorScreenPos(ImVec2(min.x, min.y + height));
        space(10.0f);
        ImGui::PopID();
    }
}

void UiManager::drawConsoleRow(const UiModel& model, const ConsoleEntry& console, int index) {
    const Strings& t = *text_;
    const Palette& p = palette();
    ImGui::PushID(index);

    const bool needsRepair = console.registered && !console.credentialsValid;
    const float width = ImGui::GetContentRegionAvail().x;
    const float pad = px(20.0f);
    const float textX = pad + px(22.0f);

    // Left: status dot, name, one line of facts. The block is centred in the row.
    const ImVec2 nameSize = measure(TextStyle::Display, console.name);
    const float factsHeight = measure(TextStyle::Body, "X").y;
    const float blockHeight = nameSize.y + px(4.0f) + factsHeight;
    const float baseHeight = px(84.0f);
    const float warningHeight = needsRepair ? measure(TextStyle::Caption, "X").y + px(14.0f) : 0.0f;
    const float height = baseHeight + warningHeight;

    const ImVec2 min = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.surface), px(14.0f));

    const float nameY = min.y + (baseHeight - blockHeight) * 0.5f;
    statusDot(draw, ImVec2(min.x + pad + px(5.0f), nameY + nameSize.y * 0.5f + px(1.0f)), statusColor(console),
              console.waking);
    drawText(draw, ImVec2(min.x + textX, nameY), TextStyle::Display, p.text, console.name);
    drawText(draw, ImVec2(min.x + textX, nameY + nameSize.y + px(4.0f)), TextStyle::Body, p.textSecondary,
             statusLine(t, console));
    if (needsRepair) {
        drawText(draw, ImVec2(min.x + textX, min.y + baseHeight - px(4.0f)), TextStyle::Caption, p.standby,
                 model.platform.os == HardwareInfo::Os::Linux ? t.keysUnreadableLinux : t.keysUnreadable);
    }

    // Right: the action that makes sense for this console right now.
    const float buttonY = min.y + (baseHeight - px(36.0f)) * 0.5f;
    float right = min.x + width - px(12.0f);
    const auto place = [&](float buttonWidth) {
        right -= buttonWidth;
        ImGui::SetCursorScreenPos(ImVec2(right, buttonY));
        right -= px(8.0f);
    };

    const bool hasMenu = console.registered || !console.address.empty();
    ImVec2 menuCorner(0.0f, 0.0f); // the lower right corner of the button the menu hangs from
    if (hasMenu) {
        place(px(36.0f));
        const bool asked = menuToShow_ == console.hostId;
        if (moreButton("more") || asked) {
            forgetCandidate_ = asked && menuToShowAsks_ ? console.hostId : std::string{};
            menuToShow_.clear();
            ImGui::OpenPopup("console-menu");
        }
        menuCorner = ImGui::GetItemRectMax();
    } else {
        right -= px(8.0f); // same right margin as rows that end in a menu button
    }

    const bool idleHere = model.state == AppState::Idle || model.state == AppState::Error;
    if (!console.registered && !console.sonyId.empty() && console.address.empty()) {
        // Only Sony's servers know it: pairing goes that way, without a PIN, and connects right after.
        place(buttonSize(t.pairThroughSony).x);
        if (button(t.pairThroughSony, ButtonKind::Primary, ImVec2(0, 0), idleHere)) actions_.pairThroughSony(console.sonyId);
    } else if (!console.registered || needsRepair) {
        const char* text = needsRepair ? t.pairAgain : t.pair;
        place(buttonSize(text).x);
        if (button(text, ButtonKind::Primary)) {
            openPairing(console.address.empty() ? std::nullopt : std::optional<std::string>(console.address));
        }
        // Found here and in the account: the PIN stays the first way, Sony's servers are the second.
        if (!console.registered && !console.sonyId.empty()) {
            place(buttonSize(t.pairThroughSony).x);
            if (button(t.pairThroughSony, ButtonKind::Secondary, ImVec2(0, 0), idleHere)) {
                actions_.pairThroughSony(console.sonyId);
            }
        }
    } else {
        // Connecting is what the row is for. A console in rest mode is woken on
        // the way; one that does not answer at all can still be tried, because
        // discovery does not cross every network.
        const bool idle = model.state == AppState::Idle || model.state == AppState::Error;
        const bool canConnect = idle && (!console.address.empty() || console.viaInternet);
        place(buttonSize(t.connect).x);
        if (button(t.connect, ButtonKind::Primary, ImVec2(0, 0), canConnect)) actions_.connect(console.hostId);
        // Over the internet nothing wakes it: a wake button would promise what it cannot do.
        if (console.status != ConsoleStatus::Ready && !console.viaInternet) {
            const bool canWake = !console.waking && idle;
            place(buttonSize(t.wake).x);
            if (button(t.wake, ButtonKind::Secondary, ImVec2(0, 0), canWake)) actions_.wake(console.hostId);
        }
    }

    // Row menu with the one destructive action, confirmed in place.
    // It hangs from the right edge of its button and grows to the left. Left
    // to itself it opened at the pointer and kept that place when the question
    // replaced the two entries: the question is wider, and in a narrow window
    // its "Cancel" lay beyond the right edge. Near the lower edge it opens
    // upwards, judged by the height it had in the frame before.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(px(12.0f)), std::round(px(12.0f))));
    if (hasMenu) {
        const ImGuiViewport* screen = ImGui::GetMainViewport();
        const bool upwards = menuCorner.y + px(4.0f) + consoleMenuHeight_ > screen->Pos.y + screen->Size.y - px(8.0f);
        ImGui::SetNextWindowPos(ImVec2(menuCorner.x, upwards ? menuCorner.y - px(40.0f) : menuCorner.y + px(4.0f)),
                                ImGuiCond_Always, ImVec2(1.0f, upwards ? 1.0f : 0.0f));
    }
    if (ImGui::BeginPopup("console-menu")) {
        consoleMenuHeight_ = ImGui::GetWindowSize().y;
        if (forgetCandidate_ != console.hostId) {
            const float menuWidth = std::max(buttonSize(t.checkConnection).x, buttonSize(t.forget).x);
            if (!console.address.empty() && button(t.checkConnection, ButtonKind::Secondary, ImVec2(menuWidth, 0))) {
                openConnection(console.hostId);
                ImGui::CloseCurrentPopup();
            }
            if (console.registered) {
                if (!console.address.empty()) space(8.0f);
                if (button(t.forget, ButtonKind::Danger, ImVec2(menuWidth, 0))) forgetCandidate_ = console.hostId;
            }
        } else {
            label(TextStyle::Body, format(t.forgetQuestion, {console.name}));
            space(12.0f);
            if (button(t.forget, ButtonKind::Danger)) {
                actions_.forgetConsole(console.hostId);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (button(t.cancel, ButtonKind::Quiet)) ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();

    ImGui::SetCursorScreenPos(min);
    ImGui::Dummy(ImVec2(width, height));
    ImGui::PopID();
}

void UiManager::drawModePicker(const UiModel& model) {
    if (!model.config) return;
    const Strings& t = *text_;
    const Palette& p = palette();
    const std::string& active = model.config->activeProfile;

    label(TextStyle::Strong, t.modeTitle);
    space(8.0f);

    const bool custom = active == kProfileCustom;
    const std::array<const char*, 4> labels = {t.modeAuto, t.modeSmooth, t.modeNative, t.modeCustom};
    const std::array<std::string_view, 3> ids = {kProfileAuto, kProfileSmooth30, kProfileNative60};
    const int count = custom ? 4 : 3; // "custom" only appears while it is in effect
    const int selected = active == kProfileAuto ? 0 : active == kProfileSmooth30 ? 1 : active == kProfileNative60 ? 2 : 3;
    const int chosen = segmented("mode", std::span(labels.data(), static_cast<std::size_t>(count)), selected);
    if (chosen != selected && chosen < 3) actions_.selectProfile(ids[static_cast<std::size_t>(chosen)]);

    space(10.0f);
    const std::array<const char*, 4> hints = {t.modeAutoHint, t.modeSmoothHint, t.modeNativeHint, t.modeCustomHint};
    const char* explanation = hints[static_cast<std::size_t>(selected)];
    paragraph(TextStyle::Body, explanation, p.textSecondary);
}

// ---- sheets ------------------------------------------------------------

bool UiManager::beginSheet(const char* id, float width) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    Animator& animator = context().animator;

    // The sheet fades in and rises a few pixels. Input is never blocked while it moves.
    const ImGuiID animationId = ImGui::GetID(id) + static_cast<ImGuiID>(sheetGeneration_);
    const float appear = animator.to(animationId, 1.0f, 0.28f, 0.0f);
    const float sheetWidth = std::min(px(width), viewport->Size.x - px(32.0f));

    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x + viewport->Size.x * 0.5f,
                                   viewport->Pos.y + viewport->Size.y * 0.5f + (1.0f - appear) * px(14.0f)),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(sheetWidth, 0.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(sheetWidth, 0.0f), ImVec2(sheetWidth, viewport->Size.y - px(32.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::clamp(appear, 0.0f, 1.0f));
    // In whole pixels: ImGui cuts a window's size down to whole pixels, and with a padding of 47.6 the contents
    // then stand a fraction taller than the room left for them, which brings a scroll bar nobody can scroll.
    const float padding = std::round(px(kSheetPadding));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padding, padding));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(18.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, palette().surfaceRaised);
    const bool open = ImGui::BeginPopupModal(id, nullptr,
                                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    if (open) {
        pushExplicitSpacing();
    } else {
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(4);
    }
    return open;
}

void UiManager::endSheet() {
    popExplicitSpacing();
    ImGui::EndPopup();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);
}

void UiManager::drawSheets(const UiModel& model) {
    const char* ids[] = {"", "pairing-sheet", "settings-sheet", "connection-sheet", "hardware-sheet"};
    if (sheet_ != openedSheet_) {
        openedSheet_ = sheet_;
        if (sheet_ != Sheet::None) ImGui::OpenPopup(ids[static_cast<int>(sheet_)]);
    }
    if (sheet_ == Sheet::Pairing) drawPairing(model);
    if (sheet_ == Sheet::Settings) drawSettings(model);
    if (sheet_ == Sheet::Connection) drawConnection(model);
    if (sheet_ == Sheet::Hardware) drawHardwareNote(model);
}

void UiManager::drawHardwareNote(const UiModel& model) {
    using Note = UiModel::HardwareView::Note;
    const Strings& t = *text_;
    const Palette& p = palette();
    if (!beginSheet("hardware-sheet", 540.0f)) return;
    const UiModel::HardwareView& hardware = model.hardware;
    const bool changed = hardware.note == Note::Changed;

    label(TextStyle::Title, changed ? t.hwChangedTitle : t.hwFirstTitle);
    space(16.0f);
    factTable(hardwareFacts(t, hardware.info));
    space(10.0f);
    if (changed) {
        const std::string now = hardware.info.softwareRenderer ? std::string(t.hwSoftware) : hardware.info.gpuName;
        const std::string before = hardware.previousGpu.empty() ? std::string(t.hwChangedOther) : hardware.previousGpu;
        paragraph(TextStyle::Body, hardware.autoChosen ? format(t.hwChangedChosen, {before, now}) : std::string(t.hwChangedOwn),
                  p.textSecondary);
    } else {
        // Every reason speaks of frame generation; where the platform has none, it would explain a choice
        // that was never there (the list below still says what was set).
        const bool pictureWork = model.platform.frameGeneration;
        const char* reasons[] = {t.hwReasonSoftware, t.hwReasonWeak, t.hwReasonCapable, t.hwReasonDedicated};
        if (pictureWork) paragraph(TextStyle::Body, reasons[static_cast<int>(hardware.advice.tier)], p.textSecondary);
        if (hardware.advice.streamUpTo720p) {
            if (pictureWork) space(6.0f);
            paragraph(TextStyle::Body, t.hwReasonDecoding, p.textSecondary);
        }
    }

    // What is set, as far as this platform has it.
    const std::vector<AdviceLine> lines = adviceLines(hardware.advice, model.platform, model.rtxVideoAvailable);
    if (!lines.empty()) {
        space(16.0f);
        label(TextStyle::Strong, changed ? t.hwSuits : t.hwChosen);
        space(8.0f);
        std::vector<std::pair<std::string, std::string>> rows;
        for (const AdviceLine& line : lines) rows.push_back(adviceText(line));
        factTable(rows);
    }
    if (!changed) {
        space(8.0f);
        paragraph(TextStyle::Caption, t.hwLaterHint, p.textTertiary);
    }

    // Footer: the other way on the left, the one this sheet is about on the right.
    space(20.0f);
    const char* other = changed ? t.hwKeep : t.hwShowSettings;
    const char* main = changed ? t.hwAdapt : t.hwOk;
    const bool otherPressed = button(other, ButtonKind::Secondary);
    ImGui::SameLine();
    alignRight(buttonSize(main).x);
    const bool mainPressed = button(main, ButtonKind::Primary);
    // Esc leaves things as they are: on other hardware that is "keep", on the first start "fine".
    const bool escape = cancelPressed();
    if (mainPressed || otherPressed || escape) {
        if (mainPressed && changed) actions_.applyHardwareSettings();
        else actions_.dismissHardwareNote();
        closeSheet();
        ImGui::CloseCurrentPopup();
        if (otherPressed && !changed) openSettings(SettingsTab::Picture);
    }
    endSheet();
}

std::pair<std::string, std::string> UiManager::adviceText(const AdviceLine& line) const {
    const Strings& t = *text_;
    using Setting = AdviceLine::Setting;
    const auto onOff = [&](int value) { return std::string(value != 0 ? t.hwOn : t.off); };
    switch (line.setting) {
        case Setting::FrameGeneration:
            return {t.frameGeneration, line.value == 0 ? std::string(t.automatic2)
                                       : line.value == 1 ? std::string(t.off)
                                                         : std::to_string(line.value) + "x"};
        case Setting::Upscaling:
            return {t.upscaling, line.value == 0 ? std::string(t.off) : line.value == 1 ? "Lanczos" : "RTX Video"};
        case Setting::Sharpness: return {t.sharpness, std::to_string(line.value) + " %"};
        case Setting::Deband: return {t.deband, onOff(line.value)};
        case Setting::Look:
            return {t.look, line.value == 1 ? t.lookVivid : line.value == 2 ? t.lookCinema : t.off};
        case Setting::AmdFrc: return {t.amdFrcUse, onOff(line.value)};
        case Setting::Vsync: return {t.vsync, onOff(line.value)};
        case Setting::StreamUpTo720p: return {t.inputUpTo720p, onOff(line.value)};
    }
    return {};
}

const char* UiManager::missingHere(const UiModel& model) const {
    return model.platform.os == HardwareInfo::Os::Linux ? text_->platformMissingLinux : text_->platformMissing;
}

void UiManager::drawPairing(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    if (!beginSheet("pairing-sheet", 520.0f)) return;

    // The account ID from an earlier pairing saves the user a step of typing.
    if (!accountPrefilled_ && model.config) {
        if (pairingAccount_.empty()) pairingAccount_ = model.config->accountId;
        accountPrefilled_ = true;
    }

    const bool busy = model.pairing.phase != PairingStatus::Phase::Idle;
    if (busy) pairingStep_ = PairingStep::Progress;
    else if (pairingStep_ == PairingStep::Progress) pairingStep_ = PairingStep::Pin;

    if (pairingStep_ == PairingStep::Progress) {
        drawPairingProgress(model);
        endSheet();
        return;
    }

    const int stepNumber = pairingStep_ == PairingStep::Console ? 1 : pairingStep_ == PairingStep::Account ? 2 : 3;
    label(TextStyle::Caption, format(t.stepOf, {std::to_string(stepNumber)}), p.textSecondary);
    space(6.0f);

    const auto address = net::parseIpv4(trim(pairingAddress_));
    const auto account = protocol::PsnAccountId::parse(pairingAccount_);
    const auto pin = protocol::parsePin(pairingPin_);
    bool canContinue = false;
    bool submit = false;

    if (pairingStep_ == PairingStep::Console) {
        label(TextStyle::Title, t.stepConsoleTitle);
        space(8.0f);
        paragraph(TextStyle::Body, t.stepConsoleBody, p.textSecondary);
        space(16.0f);

        bool anyListed = false;
        for (std::size_t i = 0; i < model.consoles.size(); ++i) {
            const ConsoleEntry& console = model.consoles[i];
            if (console.address.empty() || console.status == ConsoleStatus::Offline) continue;
            anyListed = true;
            ImGui::PushID(static_cast<int>(i));
            const bool chosen = trim(pairingAddress_) == console.address;
            const float width = ImGui::GetContentRegionAvail().x;
            const float height = px(48.0f);
            const ImVec2 min = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("pick", ImVec2(width, height), ImGuiButtonFlags_EnableNav)) pairingAddress_ = console.address;
            const float hover = context().animator.to(ImGui::GetItemID(), ImGui::IsItemHovered() ? 1.0f : 0.0f, 0.16f);
            const float picked = context().animator.to(ImGui::GetItemID() + 1, chosen ? 1.0f : 0.0f, 0.18f);
            ImDrawList* draw = ImGui::GetWindowDrawList();
            fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(mix(p.control, p.controlHover, hover)),
                                px(10.0f));
            if (picked > 0.01f) {
                draw->AddRect(min, ImVec2(min.x + width, min.y + height), toU32(p.accentHover, picked), px(10.0f), 0,
                              px(2.0f));
            }
            statusDot(draw, ImVec2(min.x + px(20.0f), min.y + height * 0.5f + px(1.0f)), statusColor(console), false);
            const ImVec2 nameSize = measure(TextStyle::Strong, console.name);
            drawText(draw, ImVec2(min.x + px(36.0f), min.y + (height - nameSize.y) * 0.5f), TextStyle::Strong, p.text,
                     console.name);
            const ImVec2 addressSize = measure(TextStyle::Body, console.address);
            drawText(draw, ImVec2(min.x + width - px(16.0f) - addressSize.x, min.y + (height - addressSize.y) * 0.5f),
                     TextStyle::Body, p.textSecondary, console.address);
            space(8.0f);
            ImGui::PopID();
        }
        if (!anyListed) {
            paragraph(TextStyle::Body, t.stepConsoleNone, p.textTertiary);
            space(8.0f);
        }
        space(8.0f);

        const bool typed = !trim(pairingAddress_).empty();
        submit = textField(t.addressLabel, pairingAddress_, "192.168.1.20",
                           !typed ? FieldState::Neutral : address ? FieldState::Valid : FieldState::Invalid,
                           typed && !address ? t.addressInvalid : "", ImGuiInputTextFlags_EnterReturnsTrue);
        canContinue = address.has_value();
    } else if (pairingStep_ == PairingStep::Account) {
        label(TextStyle::Title, t.stepAccountTitle);
        space(8.0f);
        paragraph(TextStyle::Body, t.stepAccountBody, p.textSecondary);
        space(16.0f);

        const bool typed = !trim(pairingAccount_).empty();
        submit = textField(t.accountLabel, pairingAccount_, "AbCdEfGhIjk=",
                           !typed ? FieldState::Neutral : account ? FieldState::Valid : FieldState::Invalid,
                           typed && !account ? t.accountInvalid : t.accountPrivacy, ImGuiInputTextFlags_EnterReturnsTrue);
        // The address Sony sends the browser to can be pasted here as well;
        // it is traded for the account ID right away.
        if (protocol::psnCodeFromRedirect(pairingAccount_)) {
            actions_.submitAccountRedirect(pairingAccount_);
            pairingAccount_.clear();
        }
        const AccountLookup& lookup = model.accountLookup;
        if (lookup.phase == AccountLookup::Phase::Succeeded) {
            pairingAccount_ = lookup.accountId;
            actions_.dismissAccountLookup();
        }

        space(12.0f);
        const bool busy = lookup.phase == AccountLookup::Phase::SigningIn || lookup.phase == AccountLookup::Phase::Fetching;
        if (busy) {
            const ImVec2 start = ImGui::GetCursorScreenPos();
            spinner(8.0f);
            ImGui::SetCursorScreenPos(ImVec2(start.x + px(26.0f), start.y));
            paragraph(TextStyle::Caption,
                      lookup.phase == AccountLookup::Phase::Fetching ? t.accountFetching : t.accountSigningIn,
                      p.textSecondary);
            space(8.0f);
            if (button(t.cancel, ButtonKind::Quiet)) actions_.dismissAccountLookup();
        } else if (model.accountLoginAvailable && !model.platform.embeddedSignIn) {
            // No window of its own for Sony's page: the browser it is, and the address comes back by hand.
            if (button(t.accountSignInBrowserOnly, ButtonKind::Secondary)) actions_.startAccountLogin();
            space(6.0f);
            if (lookup.phase == AccountLookup::Phase::Failed) {
                paragraph(TextStyle::Caption, t.accountLookupFailed, p.danger);
                if (!lookup.errorDetail.empty()) paragraph(TextStyle::Caption, lookup.errorDetail, p.textTertiary);
            } else {
                paragraph(TextStyle::Caption, t.accountSignInBrowserHint, p.textSecondary);
            }
        } else if (model.accountLoginAvailable) {
            if (button(t.accountSignIn, ButtonKind::Secondary)) actions_.startAccountLogin();
            space(6.0f);
            if (lookup.phase == AccountLookup::Phase::Failed) {
                paragraph(TextStyle::Caption, t.accountLookupFailed, p.danger);
                if (!lookup.errorDetail.empty()) paragraph(TextStyle::Caption, lookup.errorDetail, p.textTertiary);
            } else {
                paragraph(TextStyle::Caption, t.accountSignInHint, p.textSecondary);
            }
            // Sony's page in the embedded window knows no passkey of the user's own browser.
            if (edgeButton(t.accountSignInBrowser, ButtonKind::Link)) actions_.startAccountLoginInBrowser();
        }
        space(8.0f);
        if (edgeButton(t.accountHelp, ButtonKind::Link)) actions_.openHelp("account-id");
        canContinue = account.has_value();
    } else {
        label(TextStyle::Title, t.stepPinTitle);
        space(12.0f);
        int number = 1;
        for (const char* line : {t.stepPinOpen, t.stepPinEnter}) {
            const ImVec2 start = ImGui::GetCursorScreenPos();
            drawText(ImGui::GetWindowDrawList(), start, TextStyle::Strong, p.textSecondary, std::to_string(number++) + ".");
            ImGui::Indent(px(22.0f));
            paragraph(TextStyle::Body, line, p.text);
            ImGui::Unindent(px(22.0f));
            space(8.0f);
        }
        space(8.0f);

        const bool typed = !trim(pairingPin_).empty();
        // Only complain once the user has typed enough digits to have meant it.
        const bool complain = typed && !pin && pairingPin_.size() >= 8;
        submit = textField(t.pinLabel, pairingPin_, "1234 5678",
                           !typed ? FieldState::Neutral : pin ? FieldState::Valid : complain ? FieldState::Invalid
                                                                                              : FieldState::Neutral,
                           complain ? t.pinInvalid : "",
                           ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsDecimal, px(190.0f),
                           TextStyle::Title);
        canContinue = pin.has_value();
    }

    // Footer: back or cancel on the left, the way forward on the right.
    space(24.0f);
    const char* leftText = pairingStep_ == PairingStep::Console ? t.cancel : t.back;
    const char* rightText = pairingStep_ == PairingStep::Pin ? t.pair : t.next;
    const bool goBack = edgeButton(leftText);
    ImGui::SameLine();
    alignRight(buttonSize(rightText).x);
    const bool goOn = button(rightText, ButtonKind::Primary, ImVec2(0, 0), canContinue) || (submit && canContinue);

    const bool escape = cancelPressed();
    if (goBack || escape) {
        if (pairingStep_ == PairingStep::Console || escape) closeSheet();
        else pairingStep_ = pairingStep_ == PairingStep::Pin ? PairingStep::Account : PairingStep::Console;
    } else if (goOn) {
        if (pairingStep_ == PairingStep::Console) pairingStep_ = PairingStep::Account;
        else if (pairingStep_ == PairingStep::Account) pairingStep_ = PairingStep::Pin;
        else actions_.startPairing(pairingAddress_, pairingAccount_, pairingPin_);
    }
    if (sheet_ == Sheet::None) ImGui::CloseCurrentPopup();
    endSheet();
}

void UiManager::drawPairingProgress(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const float titleHeight = measure(TextStyle::Title, "X").y;

    switch (model.pairing.phase) {
        case PairingStatus::Phase::Running: {
            const ImVec2 start = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + (titleHeight - px(22.0f)) * 0.5f + px(1.0f)));
            spinner(11.0f);
            ImGui::SetCursorScreenPos(ImVec2(start.x + px(34.0f), start.y));
            label(TextStyle::Title, t.pairingRunning);
            space(8.0f);
            paragraph(TextStyle::Body, t.pairingRunningBody, p.textSecondary);
            space(24.0f);
            if (edgeButton(t.cancel)) actions_.cancelPairing();
            break;
        }
        case PairingStatus::Phase::Succeeded: {
            const ImVec2 start = ImGui::GetCursorScreenPos();
            statusDot(ImGui::GetWindowDrawList(), ImVec2(start.x + px(6.0f), start.y + titleHeight * 0.5f + px(1.0f)),
                      p.ready, false);
            ImGui::Indent(px(24.0f));
            label(TextStyle::Title, format(t.pairingDoneTitle, {model.pairing.consoleName}));
            ImGui::Unindent(px(24.0f));
            space(8.0f);
            paragraph(TextStyle::Body, t.pairingDoneBody, p.textSecondary);
            space(24.0f);
            // Connecting is what comes next almost always; it is offered here, without going back first.
            const bool canConnect = !model.pairing.hostId.empty();
            const float doneWidth = buttonSize(t.done).x;
            const float connectWidth = canConnect ? buttonSize(t.connect).x + px(8.0f) : 0.0f;
            alignRight(doneWidth + connectWidth);
            const bool done = button(t.done, canConnect ? ButtonKind::Secondary : ButtonKind::Primary) || cancelPressed();
            bool connect = false;
            if (canConnect) {
                ImGui::SameLine(0.0f, px(8.0f));
                connect = button(t.connect, ButtonKind::Primary);
            }
            if (done || connect) {
                const std::string hostId = model.pairing.hostId;
                actions_.dismissPairing();
                closeSheet();
                ImGui::CloseCurrentPopup();
                if (connect) actions_.connect(hostId);
            }
            break;
        }
        case PairingStatus::Phase::Failed: {
            label(TextStyle::Title, t.pairingFailedTitle);
            space(8.0f);
            paragraph(TextStyle::Body, pairingFailureText(t, model.pairing.error), p.text);
            if (!model.pairing.errorDetail.empty()) {
                space(10.0f);
                paragraph(TextStyle::Caption, format(t.technicalDetail, {model.pairing.errorDetail}), p.textTertiary);
            }
            space(24.0f);
            const bool cancel = edgeButton(t.cancel);
            ImGui::SameLine();
            alignRight(buttonSize(t.retry).x);
            const bool retry = button(t.retry, ButtonKind::Primary);
            if (cancel) {
                actions_.dismissPairing();
                closeSheet();
                ImGui::CloseCurrentPopup();
            } else if (retry) {
                // A PIN is single-use, so the retry starts with an empty field.
                actions_.dismissPairing();
                pairingPin_.clear();
                pairingStep_ = PairingStep::Pin;
            }
            break;
        }
        case PairingStatus::Phase::Idle: break;
    }
}

// ---- connection check ----------------------------------------------------

void UiManager::drawConnection(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    if (!beginSheet("connection-sheet", 560.0f)) return;

    const ConnectionTest& test = model.connectionTest;
    const protocol::LatencySnapshot& stats = test.stats;
    using protocol::LinkQuality;

    label(TextStyle::Caption, t.checkConnection, p.textSecondary);
    space(6.0f);
    label(TextStyle::Title, format(t.connectionTitle, {test.consoleName}));
    space(16.0f);

    // The verdict first, in one word, then what it means for playing.
    const float displayHeight = measure(TextStyle::Display, "X").y;
    const ImVec2 verdictStart = ImGui::GetCursorScreenPos();
    if (test.quality == LinkQuality::Unknown) {
        ImGui::SetCursorScreenPos(ImVec2(verdictStart.x, verdictStart.y + (displayHeight - px(22.0f)) * 0.5f + px(1.0f)));
        spinner(11.0f);
        ImGui::SetCursorScreenPos(ImVec2(verdictStart.x + px(34.0f), verdictStart.y));
        label(TextStyle::Display, t.connectionMeasuring);
        space(6.0f);
        paragraph(TextStyle::Body, t.connectionMeasuringHint, p.textSecondary);
    } else {
        const char* word = test.quality == LinkQuality::Excellent ? t.qualityExcellent
                           : test.quality == LinkQuality::Good    ? t.qualityGood
                           : test.quality == LinkQuality::Fair    ? t.qualityFair
                                                                  : t.qualityPoor;
        const char* meaning = test.quality == LinkQuality::Excellent ? t.qualityExcellentHint
                              : test.quality == LinkQuality::Good    ? t.qualityGoodHint
                              : test.quality == LinkQuality::Fair    ? t.qualityFairHint
                                                                     : t.qualityPoorHint;
        statusDot(ImGui::GetWindowDrawList(),
                  ImVec2(verdictStart.x + px(6.0f), verdictStart.y + displayHeight * 0.5f + px(1.0f)),
                  qualityColor(test.quality), false);
        ImGui::Indent(px(24.0f));
        label(TextStyle::Display, word);
        ImGui::Unindent(px(24.0f));
        space(6.0f);
        paragraph(TextStyle::Body, stats.answered() == 0 ? t.connectionNoAnswer : meaning, p.textSecondary);
    }
    space(18.0f);

    // One bar per probe. Even bars are what a steady link looks like.
    {
        const float width = ImGui::GetContentRegionAvail().x;
        const float height = px(64.0f);
        const ImVec2 min = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.control, 0.5f), px(8.0f));

        constexpr int kBars = 60;
        const float gap = px(2.0f);
        const float inset = px(8.0f);
        const float barWidth = (width - 2.0f * inset - gap * (kBars - 1)) / kBars;
        const float usable = height - 2.0f * inset;
        const float scale = std::max(20.0f, stats.maximum * 1.15f); // ms at full height
        const int count = static_cast<int>(stats.history.size());
        const int first = std::max(0, count - kBars);
        for (int i = first; i < count; ++i) {
            const float x = min.x + inset + static_cast<float>(i - first) * (barWidth + gap);
            const float value = stats.history[static_cast<std::size_t>(i)];
            const float bottom = min.y + height - inset;
            if (value < 0.0f) {
                fill(draw, ImVec2(x, bottom - px(5.0f)), ImVec2(x + barWidth, bottom), toU32(p.danger), px(1.0f));
            } else {
                const float h = std::max(px(2.0f), usable * std::min(1.0f, value / scale));
                fill(draw, ImVec2(x, bottom - h), ImVec2(x + barWidth, bottom), toU32(p.accentHover), px(1.0f));
            }
        }
        ImGui::Dummy(ImVec2(width, height));
    }
    space(8.0f);
    paragraph(TextStyle::Caption, t.connectionGraphHint, p.textTertiary);
    space(16.0f);

    // Three figures side by side.
    {
        const bool any = stats.answered() > 0;
        const std::string response = any ? format(t.msValue, {number(stats.average, stats.average < 10.0f ? 1 : 0)}) : "-";
        const std::string jitter = any ? format(t.msValue, {number(stats.jitter, stats.jitter < 10.0f ? 1 : 0)}) : "-";
        const std::string loss = stats.sent > 0 ? format(t.percentValue, {number(stats.lossPercent(), 1)}) : "-";
        const std::pair<const char*, const std::string*> figures[] = {
            {t.statResponse, &response}, {t.statJitter, &jitter}, {t.statLoss, &loss}};

        const float column = ImGui::GetContentRegionAvail().x / 3.0f;
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float captionHeight = measure(TextStyle::Caption, "X").y;
        const float valueHeight = measure(TextStyle::Title, "X").y;
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (int i = 0; i < 3; ++i) {
            const float x = start.x + column * static_cast<float>(i);
            drawText(draw, ImVec2(x, start.y), TextStyle::Caption, p.textSecondary, figures[i].first);
            drawText(draw, ImVec2(x, start.y + captionHeight + px(4.0f)), TextStyle::Title, p.text, *figures[i].second);
        }
        ImGui::Dummy(ImVec2(column * 3.0f, captionHeight + px(4.0f) + valueHeight));
    }

    if (test.quality != LinkQuality::Unknown && stats.answered() > 0) {
        space(18.0f);
        hairline();
        space(14.0f);
        const protocol::StreamAdvice advice = protocol::adviceFor(test.quality);
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float width = ImGui::GetContentRegionAvail().x;
        label(TextStyle::Strong, t.adviceTitle);
        space(4.0f);
        label(TextStyle::Body,
              format(t.adviceText, {std::to_string(advice.bitrateKbps / 1000), advice.stableBuffer ? t.jitterStable : t.jitterLow}),
              p.textSecondary);
        const ImVec2 after = ImGui::GetCursorScreenPos();
        const char* applyText = adviceApplied_ ? t.adviceApplied : t.adviceApply;
        ImGui::SetCursorScreenPos(ImVec2(start.x + width - buttonSize(applyText).x, start.y + px(2.0f)));
        if (button(applyText, ButtonKind::Secondary, ImVec2(0, 0), !adviceApplied_)) {
            actions_.applyStreamAdvice();
            adviceApplied_ = true;
        }
        ImGui::SetCursorScreenPos(after);
        ImGui::Dummy(ImVec2(0.0f, 0.0f));

        if (test.quality == LinkQuality::Fair || test.quality == LinkQuality::Poor) {
            space(18.0f);
            label(TextStyle::Strong, t.tipsTitle);
            space(8.0f);
            pushText(TextStyle::Body);
            const float lineHeight = ImGui::GetFontSize();
            popText();
            for (const char* tip : {t.tipBridge, t.tipPowerline, t.tipBand, t.tipQuiet}) {
                const ImVec2 bullet = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddCircleFilled(
                    ImVec2(bullet.x + px(5.0f), bullet.y + lineHeight * 0.5f + px(1.0f)), px(2.0f), toU32(p.textTertiary));
                ImGui::Indent(px(18.0f));
                paragraph(TextStyle::Body, tip, p.text);
                ImGui::Unindent(px(18.0f));
                space(8.0f);
            }
        }
    }

    space(20.0f);
    alignRight(buttonSize(t.done).x);
    if (button(t.done, ButtonKind::Primary) || cancelPressed()) {
        actions_.stopConnectionTest();
        closeSheet();
        ImGui::CloseCurrentPopup();
    }
    endSheet();
}

// ---- in-stream display -----------------------------------------------------

void UiManager::drawStreamAlerts(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    Animator& animator = context().animator;

    // Every note has its place in the row and fades in and out there, so
    // one that leaves does not make the others jump at once.
    const std::array<std::pair<StreamAlert, const char*>, 8> notes = {{
        {StreamAlert::NoController, t.alertNoController},
        {StreamAlert::ConnectionStalls, t.alertConnection},
        {StreamAlert::PicturesLost, t.alertLost},
        {StreamAlert::DecoderBehind, t.alertDecoder},
        {StreamAlert::FewerPictures, t.alertFewer},
        {StreamAlert::BatteryLow, t.alertBattery},
        {StreamAlert::GraphicsRestored, t.alertGraphicsRestored},
        // From away the PS5's Wi-Fi is only one of the lines on the way: no advice that may not fit.
        {StreamAlert::UnsteadyLink, model.session.away ? t.alertUnsteadyAway : t.alertUnsteadyLink},
    }};
    const float padX = px(14.0f);
    const float padY = px(8.0f);
    const float dot = px(8.0f);
    const float gap = px(8.0f);
    float y = viewport->Pos.y + px(16.0f);
    for (const auto& [alert, text] : notes) {
        // Switched off in the settings: not shown, but still in the log and in the pause menu's tiles.
        const bool wanted = !model.config || alertShown(model.config->notes, alert);
        const bool on = wanted && std::find(model.alerts.begin(), model.alerts.end(), alert) != model.alerts.end();
        // No window is open here to take ids from; these only have to differ from each other.
        const ImGuiID id = static_cast<ImGuiID>(0x5A1E7000 + static_cast<int>(alert));
        const float shown = animator.to(id, on ? 1.0f : 0.0f, 0.22f, 0.0f);
        if (shown < 0.02f) continue;
        const ImVec2 size = measure(TextStyle::Body, text);
        const float width = padX * 2.0f + dot + gap + size.x;
        const float height = padY * 2.0f + size.y;
        const ImVec2 min(viewport->Pos.x + (viewport->Size.x - width) * 0.5f, y - (1.0f - shown) * px(6.0f));
        fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.background, shown), height * 0.5f);
        draw->AddCircleFilled(ImVec2(min.x + padX + dot * 0.5f, min.y + height * 0.5f), dot * 0.5f,
                              toU32(p.standby, shown));
        ImVec4 ink = p.text;
        ink.w *= shown;
        drawText(draw, ImVec2(min.x + padX + dot + gap, min.y + padY), TextStyle::Body, ink, text);
        y += (height + px(8.0f)) * shown;
    }
}

void UiManager::drawCaptureNote(const UiModel& model) {
    const Strings& t = *text_;
    if (ImGui::IsKeyPressed(ImGuiKey_F12, false)) actions_.takeScreenshot();
    if (ImGui::IsKeyPressed(ImGuiKey_F10, false)) actions_.toggleRecording();
    // A note that arrived while a menu was open is old news by the time it closes.
    if (model.captureNote.serial != captureNoteSeen_) {
        if (captureNoteSeen_ != 0 || model.captureNote.serial == 1) captureNoteFor_ = 3.0;
        captureNoteSeen_ = model.captureNote.serial;
    }
    if (captureNoteFor_ <= 0.0) return;
    captureNoteFor_ -= static_cast<double>(ImGui::GetIO().DeltaTime);

    const bool saved = model.captureNote.saved;
    const bool video = model.captureNote.video;
    const std::string title = saved ? format(video ? t.captureVideoSaved : t.captureSaved, {model.captureNote.where})
                                    : std::string(video ? t.captureVideoFailed : t.captureFailed);
    const std::string remark = saved ? std::string() : model.captureNote.detail;
    const Palette& p = palette();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const ImVec2 titleSize = measure(TextStyle::Body, title);
    const ImVec2 remarkSize = remark.empty() ? ImVec2(0.0f, 0.0f) : measure(TextStyle::Caption, remark);
    const float padX = px(16.0f);
    const float padY = px(10.0f);
    const float dot = px(8.0f);
    const float width = padX * 2.0f + dot + px(10.0f) + std::max(titleSize.x, remarkSize.x);
    const float height = padY * 2.0f + titleSize.y + (remark.empty() ? 0.0f : px(4.0f) + remarkSize.y);
    const float shown = static_cast<float>(std::clamp(captureNoteFor_ / 0.25, 0.0, 1.0));
    // Bottom right, or bottom left when the display sits there: the microphone sits at the top,
    // notes on the stream top centre, upscaling bottom centre.
    const bool displayThere = model.config && model.config->network.statsOverlay && model.config->network.statsCorner == 3;
    const ImVec2 min(displayThere ? viewport->Pos.x + px(24.0f) : viewport->Pos.x + viewport->Size.x - width - px(24.0f),
                     viewport->Pos.y + viewport->Size.y - height - px(24.0f));
    fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.background, shown), px(12.0f));
    draw->AddCircleFilled(ImVec2(min.x + padX + dot * 0.5f, min.y + padY + titleSize.y * 0.5f), dot * 0.5f,
                          toU32(saved ? p.ready : p.standby, shown));
    ImVec4 ink = p.text;
    ink.w *= shown;
    drawText(draw, ImVec2(min.x + padX + dot + px(10.0f), min.y + padY), TextStyle::Body, ink, title);
    if (!remark.empty()) {
        ImVec4 quiet = p.textSecondary;
        quiet.w *= shown;
        drawText(draw, ImVec2(min.x + padX + dot + px(10.0f), min.y + padY + titleSize.y + px(4.0f)), TextStyle::Caption,
                 quiet, remark);
    }
}

void UiManager::drawUpscalingNote(const UiModel& model) {
    if (!model.config || !model.stream) return;
    const Strings& t = *text_;
    int& level = model.config->graphics.superResolutionLevel;
    const int highest = model.rtxVideoAvailable ? 2 : 1;

    // F8 steps through the ways to enlarge the picture while the game runs,
    // so the difference can be seen where it matters: off, Lanczos, RTX Video.
    if (ImGui::IsKeyPressed(ImGuiKey_F8, false)) {
        level = level >= highest ? 0 : level + 1;
        actions_.configChanged();
        upscalingNoteFor_ = 4.0;
        lookNote_ = false;
    }
    // F7 does the same for the picture style: off, vivid, cinematic. Seeing it on the running
    // game is the only way to judge taste.
    int& look = model.config->graphics.look;
    if (ImGui::IsKeyPressed(ImGuiKey_F7, false)) {
        look = look >= 2 ? 0 : look + 1;
        actions_.configChanged();
        upscalingNoteFor_ = 4.0;
        lookNote_ = true;
    }
    if (upscalingNoteFor_ <= 0.0) return;
    upscalingNoteFor_ -= static_cast<double>(ImGui::GetIO().DeltaTime);

    // The first line says what was chosen, the second what happens if that is something else.
    const char* chosen = level <= 0 ? t.off : (level >= 2 && model.rtxVideoAvailable ? "RTX Video" : "Lanczos");
    const char* style = look == 1 ? t.lookVivid : look == 2 ? t.lookCinema : t.off;
    const std::string title = lookNote_ ? format(t.lookNote, {style}) : format(t.upscalingNote, {chosen});
    const char* remark = nullptr;
    if (lookNote_) {
        // nothing to add: the picture shows it
    } else if (level > 0 && model.stream->scaler.empty()) remark = t.upscalingNotEnlarged;
    else if (level >= 2 && model.stream->scaler == "Lanczos") remark = t.upscalingRtxRefused;

    const Palette& p = palette();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const ImVec2 titleSize = measure(TextStyle::Body, title.c_str());
    const ImVec2 remarkSize = remark ? measure(TextStyle::Caption, remark) : ImVec2(0.0f, 0.0f);
    const float padX = px(16.0f);
    const float padY = px(10.0f);
    const float width = padX * 2.0f + std::max(titleSize.x, remarkSize.x);
    const float height = padY * 2.0f + titleSize.y + (remark ? px(4.0f) + remarkSize.y : 0.0f);
    const float shown = static_cast<float>(std::clamp(upscalingNoteFor_ / 0.25, 0.0, 1.0));
    const ImVec2 min(viewport->Pos.x + (viewport->Size.x - width) * 0.5f, viewport->Pos.y + viewport->Size.y - height - px(72.0f));
    fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.background, shown), px(12.0f));
    ImVec4 ink = p.text;
    ink.w *= shown;
    drawText(draw, ImVec2(min.x + (width - titleSize.x) * 0.5f, min.y + padY), TextStyle::Body, ink, title.c_str());
    if (remark) {
        ImVec4 quiet = p.textSecondary;
        quiet.w *= shown;
        drawText(draw, ImVec2(min.x + (width - remarkSize.x) * 0.5f, min.y + padY + titleSize.y + px(4.0f)),
                 TextStyle::Caption, quiet, remark);
    }
}

/// The player's own keys over the running picture, for the moment one of
/// them is forgotten. The console only ever shows controller symbols.
void UiManager::drawKeyOverlay(const UiModel& model) {
    if (!model.config || !model.config->controller.keyboardMouse.enabled) {
        keyOverlay_ = false;
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F1, false)) keyOverlay_ = !keyOverlay_;
    const float shown = context().animator.to(static_cast<ImGuiID>(0x5A1E7200), keyOverlay_ ? 1.0f : 0.0f, 0.14f, 0.0f);
    if (shown < 0.02f) return;

    const Strings& t = *text_;
    const Palette& p = palette();
    const input::KeyboardMouseSettings& all = model.config->controller.keyboardMouse;
    const input::GameKeyLayout* game = input::gameLayout(all, model.currentGameId);
    const std::array<int, input::kPadControlCount>& keys = game ? game->keys : all.keys;
    const std::string title =
        format(t.kbmOverlayTitle, {game ? (game->name.empty() ? game->titleId : game->name) : std::string(t.kbmAllGames)});

    // Only what has a key is listed, in the two columns of the settings.
    struct Row {
        std::string key;
        std::string control;
    };
    const auto rowsOf = [&](std::span<const input::PadControl> controls) {
        std::vector<Row> rows;
        for (const input::PadControl control : controls) {
            const int code = keys[static_cast<std::size_t>(control)];
            if (code != input::key::None) rows.push_back({keyLabel(t, code), controlLabel(t, control)});
        }
        return rows;
    };
    const std::vector<Row> left = rowsOf(kLeftHand);
    const std::vector<Row> right = rowsOf(kRightHand);

    const float pad = px(18.0f);
    const float rowHeight = px(26.0f);
    const float chipWidth = px(104.0f);
    const float columnWidth = px(300.0f);
    const float columnGap = px(24.0f);
    const float titleHeight = measure(TextStyle::Strong, title).y;
    const float noteHeight = measure(TextStyle::Caption, t.kbmOverlayClose).y;
    const float rows = static_cast<float>(std::max(left.size(), right.size()));
    const ImVec2 size(pad * 2.0f + columnWidth * 2.0f + columnGap,
                      pad + titleHeight + px(12.0f) + rows * rowHeight + px(8.0f) + noteHeight + pad);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 min(viewport->Pos.x + std::floor((viewport->Size.x - size.x) * 0.5f),
                     viewport->Pos.y + std::floor((viewport->Size.y - size.y) * 0.5f) + (1.0f - shown) * px(8.0f));
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    fill(draw, min, ImVec2(min.x + size.x, min.y + size.y), toU32(p.background, shown), px(14.0f));
    drawText(draw, ImVec2(min.x + pad, min.y + pad), TextStyle::Strong, p.text, title, shown);
    const float top = min.y + pad + titleHeight + px(12.0f);
    const auto column = [&](const std::vector<Row>& list, float x) {
        for (std::size_t i = 0; i < list.size(); ++i) {
            const ImVec2 chipMin(x, top + static_cast<float>(i) * rowHeight);
            const ImVec2 chipMax(x + chipWidth, chipMin.y + rowHeight - px(4.0f));
            fill(draw, chipMin, chipMax, toU32(p.control, shown), px(6.0f));
            const ImVec2 keySize = measure(TextStyle::Caption, list[i].key);
            draw->PushClipRect(chipMin, chipMax, true);
            drawText(draw, ImVec2(chipMin.x + std::max(px(6.0f), (chipWidth - keySize.x) * 0.5f),
                                  chipMin.y + (chipMax.y - chipMin.y - keySize.y) * 0.5f),
                     TextStyle::Caption, p.text, list[i].key, shown);
            draw->PopClipRect();
            const float textY = chipMin.y + (chipMax.y - chipMin.y - measure(TextStyle::Body, "X").y) * 0.5f;
            drawText(draw, ImVec2(chipMax.x + px(10.0f), textY), TextStyle::Body, p.textSecondary, list[i].control, shown);
        }
    };
    column(left, min.x + pad);
    column(right, min.x + pad + columnWidth + columnGap);
    drawText(draw, ImVec2(min.x + pad, top + rows * rowHeight + px(8.0f)), TextStyle::Caption, p.textTertiary,
             t.kbmOverlayClose, shown);
}

/// While the microphone is sent to the console, that is said in the corner
/// for as long as it lasts: nobody should be heard without knowing it.
void UiManager::drawMicrophoneBadge(const UiModel& model) {
    const bool on = model.microphoneLive || model.microphoneMissing;
    const float shown = context().animator.to(static_cast<ImGuiID>(0x5A1E7300), on ? 1.0f : 0.0f, 0.18f, 0.0f);
    if (shown < 0.02f) return;
    const Strings& t = *text_;
    const Palette& p = palette();
    const char* text = model.microphoneMissing ? t.micMissing : t.micLive;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const ImVec2 size = measure(TextStyle::Caption, text);
    const float padX = px(12.0f);
    const float padY = px(6.0f);
    const float dot = px(8.0f);
    const float width = padX * 2.0f + dot + px(8.0f) + size.x;
    const float height = padY * 2.0f + size.y;
    // Top right, or top left when the display sits top right.
    const bool displayThere = model.config && model.config->network.statsOverlay && model.config->network.statsCorner == 1;
    const ImVec2 min(displayThere ? viewport->Pos.x + px(16.0f) : viewport->Pos.x + viewport->Size.x - width - px(16.0f),
                     viewport->Pos.y + px(16.0f));
    fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.background, shown), height * 0.5f);
    draw->AddCircleFilled(ImVec2(min.x + padX + dot * 0.5f, min.y + height * 0.5f), dot * 0.5f,
                          toU32(model.microphoneMissing ? p.standby : p.danger, shown));
    drawText(draw, ImVec2(min.x + padX + dot + px(8.0f), min.y + padY), TextStyle::Caption, p.text, text, shown);
}

/// While a recording runs, the corner says so, with its length. Below the
/// microphone's badge when that one shows, so both can be seen.
void UiManager::drawRecordingBadge(const UiModel& model) {
    const bool on = model.recording.running || model.recording.starting;
    const float shown = context().animator.to(static_cast<ImGuiID>(0x5A1E7301), on ? 1.0f : 0.0f, 0.18f, 0.0f);
    if (shown < 0.02f) return;
    const Strings& t = *text_;
    const Palette& p = palette();
    char clock[32] = {};
    const int seconds = std::max(0, static_cast<int>(model.recording.seconds));
    if (seconds >= 3600) std::snprintf(clock, sizeof(clock), "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    else std::snprintf(clock, sizeof(clock), "%d:%02d", seconds / 60, seconds % 60);
    const std::string text = model.recording.running ? format(t.recordingBadge, {clock}) : std::string(t.recordingStarting);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const ImVec2 size = measure(TextStyle::Caption, text);
    const float padX = px(12.0f);
    const float padY = px(6.0f);
    const float dot = px(8.0f);
    const float width = padX * 2.0f + dot + px(8.0f) + size.x;
    const float height = padY * 2.0f + size.y;
    const bool displayThere = model.config && model.config->network.statsOverlay && model.config->network.statsCorner == 1;
    const bool micShown = model.microphoneLive || model.microphoneMissing;
    const ImVec2 min(displayThere ? viewport->Pos.x + px(16.0f) : viewport->Pos.x + viewport->Size.x - width - px(16.0f),
                     viewport->Pos.y + px(16.0f) + (micShown ? height + px(8.0f) : 0.0f));
    fill(draw, min, ImVec2(min.x + width, min.y + height), toU32(p.background, shown), height * 0.5f);
    // The dot breathes while it records, as a recorder's light does.
    const double now = ImGui::GetTime();
    const float pulse = model.recording.running ? 0.65f + 0.35f * static_cast<float>(0.5 + 0.5 * std::cos(now * 3.0)) : 0.5f;
    draw->AddCircleFilled(ImVec2(min.x + padX + dot * 0.5f, min.y + height * 0.5f), dot * 0.5f,
                          toU32(p.danger, shown * pulse));
    drawText(draw, ImVec2(min.x + padX + dot + px(8.0f), min.y + padY), TextStyle::Caption, p.text, text, shown);
}

/// The window's own bar: mark and name on the left, the time and the
/// buttons for the window on the right. Windows draws no title bar for this
/// window; whatever part of the bar is no button is where it is dragged by.
void UiManager::drawWindowBar(const UiModel& model, float shown) {
    windowBarHeight_ = 0.0f;
    windowBarButtonsWidth_ = 0.0f;
    if (!model.ownWindowBar) return;
    const Palette& p = palette();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float height = px(kWindowBarHeight);
    const float slide = std::round((1.0f - shown) * height);
    const float buttonWidth = px(kWindowBarButton);
    // Full screen has nothing to maximise.
    std::vector<WindowAction> buttons = {WindowAction::ToggleFullscreen, WindowAction::Minimize};
    if (!model.windowFullscreen) buttons.push_back(WindowAction::ToggleMaximize);
    buttons.push_back(WindowAction::Close);
    const float buttonsWidth = buttonWidth * static_cast<float>(buttons.size());

    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x, viewport->Pos.y - slide));
    ImGui::SetNextWindowSize(ImVec2(viewport->Size.x, height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1.0f, 1.0f));
    ImGui::Begin("window-bar", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    // Over the picture it lies over everything, the display and the notes too, which are drawn in front.
    ImDrawList* draw = pictureOwnsInput_ ? ImGui::GetForegroundDrawList() : ImGui::GetWindowDrawList();
    const ImVec2 min(viewport->Pos.x, viewport->Pos.y - slide);
    fill(draw, min, ImVec2(min.x + viewport->Size.x, min.y + height), toU32(p.background));

    const float mark = px(18.0f);
    drawLogo(draw, ImVec2(min.x + px(12.0f), min.y + (height - mark) * 0.5f), mark);
    const ImVec2 nameSize = measure(TextStyle::Strong, "VeloPlay");
    drawText(draw, ImVec2(min.x + px(12.0f) + mark + px(8.0f), min.y + (height - nameSize.y) * 0.5f), TextStyle::Strong, p.text,
             "VeloPlay");

    const float buttonsLeft = min.x + viewport->Size.x - buttonsWidth;
    if (!model.clock.empty()) {
        const ImVec2 clockSize = measure(TextStyle::Body, model.clock);
        drawText(draw, ImVec2(buttonsLeft - px(14.0f) - clockSize.x, min.y + (height - clockSize.y) * 0.5f), TextStyle::Body,
                 p.textSecondary, model.clock);
    }

    Animator& animator = context().animator;
    for (std::size_t i = 0; i < buttons.size(); ++i) {
        const WindowAction action = buttons[i];
        const ImVec2 at(buttonsLeft + buttonWidth * static_cast<float>(i), min.y);
        ImGui::SetCursorScreenPos(at);
        ImGui::PushID(static_cast<int>(action));
        // For the mouse only: with a controller there is nothing to do up here.
        const bool clicked = ImGui::InvisibleButton("window-button", ImVec2(buttonWidth, height));
        const bool hovered = ImGui::IsItemHovered();
        const float lit = animator.to(ImGui::GetID("lit"), hovered ? 1.0f : 0.0f, 0.10f, 0.0f);
        ImGui::PopID();
        const bool closing = action == WindowAction::Close;
        if (lit > 0.01f) {
            fill(draw, at, ImVec2(at.x + buttonWidth, at.y + height), toU32(closing ? p.danger : p.controlHover, lit));
        }
        // The signs are the ones every window on this system has, drawn with thin lines.
        const ImU32 ink = toU32(closing ? mix(p.text, p.onAccent, lit) : p.text);
        const ImVec2 c(std::floor(at.x + buttonWidth * 0.5f) + 0.5f, std::floor(at.y + height * 0.5f) + 0.5f);
        const float r = std::floor(px(5.0f));
        const float line = std::max(1.0f, px(1.0f));
        switch (action) {
            case WindowAction::Minimize: draw->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), ink, line); break;
            case WindowAction::ToggleMaximize:
                if (model.windowMaximized) {
                    // Two sheets, one behind the other: back to the size before.
                    const float o = std::floor(px(2.0f));
                    draw->AddRect(ImVec2(c.x - r + o, c.y - r), ImVec2(c.x + r, c.y + r - o), ink, 0.0f, 0, line);
                    fill(draw, ImVec2(c.x - r, c.y - r + o), ImVec2(c.x + r - o, c.y + r), toU32(p.background));
                    if (lit > 0.01f) fill(draw, ImVec2(c.x - r, c.y - r + o), ImVec2(c.x + r - o, c.y + r), toU32(p.controlHover, lit));
                    draw->AddRect(ImVec2(c.x - r, c.y - r + o), ImVec2(c.x + r - o, c.y + r), ink, 0.0f, 0, line);
                } else {
                    draw->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ink, 0.0f, 0, line);
                }
                break;
            case WindowAction::ToggleFullscreen: {
                // Four corners: pointing out to fill the screen, pointing in to leave it.
                const float k = std::floor(px(3.0f));
                const float e = model.windowFullscreen ? r - k : r;
                for (const float sx : {-1.0f, 1.0f}) {
                    for (const float sy : {-1.0f, 1.0f}) {
                        const ImVec2 corner(c.x + sx * e, c.y + sy * e);
                        const float dir = model.windowFullscreen ? 1.0f : -1.0f;
                        draw->AddLine(corner, ImVec2(corner.x + sx * dir * k, corner.y), ink, line);
                        draw->AddLine(corner, ImVec2(corner.x, corner.y + sy * dir * k), ink, line);
                    }
                }
                break;
            }
            case WindowAction::Close:
                draw->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ink, line);
                draw->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), ink, line);
                break;
        }
        if (clicked) actions_.windowAction(action);
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    windowBarHeight_ = height - slide;
    windowBarButtonsWidth_ = buttonsWidth;
}

ImVec2 UiManager::statsCornerAt(const UiModel& model, ImVec2 size) const {
    const int corner = model.config ? model.config->network.statsCorner : 0;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float margin = px(16.0f);
    const float x = (corner == 1 || corner == 3) ? viewport->Pos.x + viewport->Size.x - size.x - margin : viewport->Pos.x + margin;
    // At the bottom it stays above the line with the keys, which shows for the first seconds.
    const float y = corner >= 2 ? viewport->Pos.y + viewport->Size.y - size.y - margin - px(40.0f) : viewport->Pos.y + margin;
    return ImVec2(x, y);
}

void UiManager::drawStreamOverlay(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const StreamStats& stats = *model.stream;

    // F9 steps through the display without leaving the game: off, the small one, all figures.
    if (model.config && ImGui::IsKeyPressed(ImGuiKey_F9, false)) {
        NetworkSettings& network = model.config->network;
        if (!network.statsOverlay) {
            network.statsOverlay = true;
            network.statsCompact = true;
        } else if (network.statsCompact) {
            network.statsCompact = false;
        } else {
            network.statsOverlay = false;
        }
        actions_.configChanged();
    }
    if (model.config && !model.config->network.statsOverlay) return;

    if (model.config && model.config->network.statsCompact) {
        // The small one: what everybody wants to know, on one line. A dot
        // says whether the link is steady. The ground is solid: with a
        // see-through one the picture behind it showed as a flicker.
        const bool rough = stats.packetLossPercent > 0.5f || stats.unevenMs >= 6.0f ||
                           std::any_of(model.alerts.begin(), model.alerts.end(), [](StreamAlert alert) {
                               return alert == StreamAlert::ConnectionStalls || alert == StreamAlert::PicturesLost || alert == StreamAlert::UnsteadyLink;
                           });
        std::string line = format(t.fpsValue, {number(stats.presenting ? stats.outputFps : stats.streamFps, 0)});
        line += "  ·  " + format(t.msValue, {number(stats.roundTripMs, 0)});
        line += "  ·  " + format(t.bitrateValue, {number(stats.bitrateMbps, 1)});
        const ImVec2 textSize = measure(TextStyle::Caption, line);
        const float padX = px(12.0f);
        const float padY = px(7.0f);
        const float dot = px(8.0f);
        const ImVec2 boxSize(padX * 2.0f + dot + px(8.0f) + textSize.x, padY * 2.0f + textSize.y);
        const ImVec2 min = statsCornerAt(model, boxSize);
        const ImVec2 max(min.x + boxSize.x, min.y + boxSize.y);
        ImDrawList* draw = ImGui::GetForegroundDrawList();
        fill(draw, min, max, toU32(p.background), (max.y - min.y) * 0.5f);
        draw->AddCircleFilled(ImVec2(min.x + padX + dot * 0.5f, (min.y + max.y) * 0.5f), dot * 0.5f,
                              toU32(rough ? p.standby : p.ready));
        drawText(draw, ImVec2(min.x + padX + dot + px(8.0f), min.y + padY), TextStyle::Caption, p.text, line);
        return;
    }

    std::string frameGeneration = t.off;
    if (stats.frameGenerationFactor > 1) {
        frameGeneration = std::to_string(stats.frameGenerationFactor) + "x";
        if (!stats.frameGenerationEngine.empty()) frameGeneration += "  ·  " + stats.frameGenerationEngine;
        if (!stats.frameGenerationAvailable) frameGeneration += std::string("  ·  ") + t.hudUnavailable;
        else if (!stats.frameGenerationActive) frameGeneration += std::string("  ·  ") + t.hudPaused;
    }
    // Rows about the picture only make sense once a picture is shown.
    std::vector<std::pair<const char*, std::string>> rows;
    // What arrives: the size the decoder found and the rate that was counted, not what was asked for.
    std::string arriving = format(t.fpsValue, {number(stats.streamFps, 1)});
    if (stats.presenting && stats.inputWidth > 0) {
        arriving = std::to_string(stats.inputWidth) + " x " + std::to_string(stats.inputHeight) + "  ·  " + arriving;
    }
    rows.emplace_back(t.hudConsole, arriving);
    // A game that runs slower than the stream: the console sends each of its pictures twice.
    if (stats.presenting && stats.gameFps > 0) {
        rows.emplace_back(t.hudGame, format(t.fpsValue, {std::to_string(stats.gameFps)}));
    }
    if (stats.presenting) {
        std::string shown = format(t.fpsValue, {number(stats.outputFps, 1)});
        if (stats.outputWidth > 0) {
            shown = std::to_string(stats.outputWidth) + " x " + std::to_string(stats.outputHeight) + "  ·  " + shown;
        }
        rows.emplace_back(t.hudDisplay, shown);
        rows.emplace_back(t.hudFrameGeneration, frameGeneration);
        rows.emplace_back(t.hudAddedDelay, format(t.msValue, {number(stats.addedLatencyMs, 0)}));
        if (!stats.scaler.empty()) rows.emplace_back(t.upscaling, stats.scaler);
    }
    rows.emplace_back(t.hudBitrate, format(t.bitrateValue, {number(stats.bitrateMbps, 1)}));
    rows.emplace_back(t.hudResponse, format(t.msValue, {number(stats.roundTripMs, 1)}));
    rows.emplace_back(t.hudLoss, format(t.percentValue, {number(stats.packetLossPercent, 1)}));
    if (stats.presenting && !stats.decoder.empty()) {
        rows.emplace_back(t.hudDecoder, stats.decoder + "  ·  " + format(t.msValue, {number(stats.decodeMs, 1)}));
        // The slowest picture says more about stutter than the average does.
        rows.emplace_back(t.hudDecodeSlowest, format(t.msValue, {number(stats.decodeMaxMs, 1)}));
        // The whole way through this PC: waiting, decoding, waiting for its turn, drawing.
        if (stats.insidePcMs > 0.0f) rows.emplace_back(t.hudInsidePc, format(t.msValue, {number(stats.insidePcMs, 0)}));
    }
    // Only worth a row when it happens: the decoder could not keep up.
    if (stats.presenting && stats.droppedFrames > 0) rows.emplace_back(t.hudDropped, std::to_string(stats.droppedFrames));

    const float pad = px(14.0f);
    const float lineHeight = measure(TextStyle::Caption, "X").y;
    const float rowHeight = lineHeight + px(6.0f);
    float labelWidth = 0.0f, valueWidth = 0.0f;
    for (const auto& [name, value] : rows) {
        labelWidth = std::max(labelWidth, measure(TextStyle::Caption, name).x);
        valueWidth = std::max(valueWidth, measure(TextStyle::Caption, value).x);
    }
    const float inner = std::max(labelWidth + px(20.0f) + valueWidth, px(220.0f));
    const float graphHeight = px(34.0f);
    const float rowsHeight = rowHeight * static_cast<float>(rows.size());
    const float graphBlock = stats.presenting ? px(8.0f) + lineHeight + px(4.0f) + graphHeight : -px(6.0f);
    const ImVec2 size(inner + 2.0f * pad, pad + rowsHeight + graphBlock + pad);

    const ImVec2 min = statsCornerAt(model, size);
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    // Solid: a see-through ground let the picture behind it show, and where computed pictures
    // alternate with real ones that read as a flicker under the figures.
    fill(draw, min, ImVec2(min.x + size.x, min.y + size.y), toU32(p.background), px(12.0f));

    float y = min.y + pad;
    for (const auto& [name, value] : rows) {
        drawText(draw, ImVec2(min.x + pad, y), TextStyle::Caption, p.textSecondary, name);
        const float width = measure(TextStyle::Caption, value).x;
        drawText(draw, ImVec2(min.x + pad + inner - width, y), TextStyle::Caption, p.text, value);
        y += rowHeight;
    }

    if (!stats.presenting) return;

    // Time between shown frames. A flat line of bars is what smooth looks like.
    y += px(8.0f);
    drawText(draw, ImVec2(min.x + pad, y), TextStyle::Caption, p.textSecondary, t.hudFrameTimes);
    y += lineHeight + px(4.0f);
    fill(draw, ImVec2(min.x + pad, y), ImVec2(min.x + pad + inner, y + graphHeight), toU32(p.control, 0.6f), px(6.0f));
    if (!stats.frameTimes.empty()) {
        const float target = stats.outputFps > 1.0f ? 1000.0f / stats.outputFps : 16.7f;
        const float scale = target * 2.0f; // the ideal frame time sits at half height
        const int count = static_cast<int>(stats.frameTimes.size());
        const int bars = std::min(count, 90);
        const float barWidth = inner / 90.0f;
        for (int i = 0; i < bars; ++i) {
            const float value = stats.frameTimes[static_cast<std::size_t>(count - bars + i)];
            const float h = std::max(px(1.0f), graphHeight * std::min(1.0f, value / scale));
            const bool late = value > target * 1.5f;
            const float x = min.x + pad + static_cast<float>(i) * barWidth;
            fill(draw, ImVec2(x, y + graphHeight - h), ImVec2(x + std::max(1.0f, barWidth - 1.0f), y + graphHeight),
                                toU32(late ? p.standby : p.accentHover));
        }
    }
}

// ---- session -----------------------------------------------------------

/// The menu over the running picture. Three tiles say how picture, link and
/// controls are doing right now; a click on one leads to its settings. Below
/// them, what is changed most often can be changed on the spot.
void UiManager::drawPauseMenu(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const SessionView& session = model.session;
    const StreamStats& stats = *model.stream;
    Animator& animator = context().animator;
    const float width = ImGui::GetContentRegionAvail().x;

    // Who is on the other end, what runs there, and for how long.
    std::string title = session.consoleName;
    for (const ConsoleEntry& console : model.consoles) {
        if (console.hostId == session.hostId && !console.runningApp.empty()) title += "  ·  " + console.runningApp;
    }
    {
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float titleHeight = measure(TextStyle::Display, title).y;
        statusDot(ImGui::GetWindowDrawList(), ImVec2(start.x + px(5.0f), start.y + titleHeight * 0.5f + px(1.0f)), p.ready, false);
        ImGui::SetCursorScreenPos(ImVec2(start.x + px(22.0f), start.y));
        label(TextStyle::Display, title);
    }
    space(4.0f);
    char clock[32] = {};
    const int seconds = std::max(0, session.connectedSeconds);
    if (seconds >= 3600) std::snprintf(clock, sizeof(clock), "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    else std::snprintf(clock, sizeof(clock), "%d:%02d", seconds / 60, seconds % 60);
    label(TextStyle::Caption, format(t.pauseSince, {clock}) + "  ·  " + t.pauseBody, p.textSecondary);
    space(20.0f);

    // ---- the three tiles
    struct Tile {
        const char* name;
        std::string value;
        std::string detail;
        ImVec4 dot;
        SettingsTab tab;
    };
    // Held up on the way for long (the same mark as the note over the picture) is rough too, also after the note.
    const bool rough = stats.packetLossPercent > 0.5f || stats.unevenMs >= 6.0f ||
                       std::any_of(model.alerts.begin(), model.alerts.end(), [](StreamAlert alert) {
                           return alert == StreamAlert::ConnectionStalls || alert == StreamAlert::PicturesLost || alert == StreamAlert::UnsteadyLink;
                       });
    std::string pictureDetail;
    if (stats.inputWidth > 0) pictureDetail = std::to_string(stats.inputWidth) + " x " + std::to_string(stats.inputHeight);
    if (stats.frameGenerationFactor > 1 && stats.frameGenerationAvailable) {
        pictureDetail += std::string(pictureDetail.empty() ? "" : "  ·  ") + t.hudFrameGeneration + " " +
                         std::to_string(stats.frameGenerationFactor) + "x";
    }
    const bool keys = model.config && model.config->controller.keyboardMouse.enabled;
    std::string controlValue = model.controllerConnected ? model.controller.name : keys ? t.kbmTitle : t.pauseNoController;
    std::string controlDetail;
    if (model.controllerConnected) {
        if (model.controller.connection == input::ConnectionType::Usb) controlDetail = t.viaUsb;
        if (model.controller.connection == input::ConnectionType::Bluetooth) controlDetail = t.viaBluetooth;
        if (const std::string battery = batteryText(t, model.controller); !battery.empty()) {
            controlDetail += (controlDetail.empty() ? "" : "  ·  ") + battery;
        }
        if (keys) controlDetail += std::string(controlDetail.empty() ? "" : "  ·  ") + t.kbmTitle;
    }
    const bool lowBattery = model.controllerConnected && model.controller.batteryPercent >= 0 &&
                            model.controller.batteryPercent <= 15 && !model.controller.charging;
    // A capture card: no network to judge, and the controller is plugged into the console.
    const bool fromCard = session.capture;
    const std::array<Tile, 3> tiles = {{
        {t.pauseTilePicture, format(t.pausePictureValue, {number(stats.outputFps, 0)}), pictureDetail, p.ready,
         SettingsTab::Picture},
        fromCard ? Tile{t.pauseTileLink, t.captureCards, t.pauseCaptureLink, p.ready, SettingsTab::Picture}
                 : Tile{t.pauseTileLink, rough ? t.pauseLinkRough : t.pauseLinkGood,
                        std::string(session.away ? std::string(t.pauseAway) + "  ·  " : std::string()) +
                            format(t.pauseLinkDetail, {number(stats.bitrateMbps, 1), number(stats.roundTripMs, 0),
                                                       number(stats.packetLossPercent, 1)}),
                        rough ? p.standby : p.ready, SettingsTab::Network},
        fromCard ? Tile{t.pauseTileControl, t.pauseCaptureControl, std::string(), p.ready, SettingsTab::Controller}
                 : Tile{t.pauseTileControl, controlValue, controlDetail,
                        !model.controllerConnected && !keys ? p.standby : lowBattery ? p.standby : p.ready,
                        keys && !model.controllerConnected ? SettingsTab::Keyboard : SettingsTab::Controller},
    }};
    const float gap = px(12.0f);
    const float tileWidth = std::floor((width - 2.0f * gap) / 3.0f);
    const float tileHeight = px(96.0f);
    const float pad = px(14.0f);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const Tile& tile = tiles[i];
        const ImVec2 min(origin.x + static_cast<float>(i) * (tileWidth + gap), origin.y);
        const ImVec2 max(min.x + tileWidth, min.y + tileHeight);
        ImGui::SetCursorScreenPos(min);
        ImGui::PushID(static_cast<int>(i));
        const bool clicked = ImGui::InvisibleButton("tile", ImVec2(tileWidth, tileHeight), ImGuiButtonFlags_EnableNav);
        const bool hovered = ImGui::IsItemHovered();
        const bool held = ImGui::IsItemActive();
        const float lit = animator.to(ImGui::GetID("lit"), held ? 1.0f : hovered ? 0.6f : 0.0f, 0.12f, 0.0f);
        ImGui::PopID();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        fill(draw, min, max, toU32(mix(p.control, p.controlHover, lit)), px(12.0f));
        draw->AddCircleFilled(ImVec2(min.x + pad + px(4.0f), min.y + pad + px(7.0f)), px(4.0f), toU32(tile.dot));
        drawText(draw, ImVec2(min.x + pad + px(16.0f), min.y + pad), TextStyle::Caption, p.textSecondary, tile.name);
        // Long names (a controller's, say) end at the tile's edge instead of running into the next one.
        draw->PushClipRect(ImVec2(min.x + pad, min.y), ImVec2(max.x - pad, max.y), true);
        drawText(draw, ImVec2(min.x + pad, min.y + pad + px(24.0f)), TextStyle::Strong, p.text, tile.value);
        drawText(draw, ImVec2(min.x + pad, min.y + pad + px(48.0f)), TextStyle::Caption, p.textSecondary, tile.detail);
        draw->PopClipRect();
        if (clicked) showSettingsInGame(tile.tab);
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + tileHeight));
    space(24.0f);

    // ---- what is changed most often
    if (model.config) {
        AppConfig& config = *model.config;
        const AppConfig before = config;
        label(TextStyle::Caption, t.pauseQuick, p.textTertiary);
        space(10.0f);
        const float half = std::floor((width + gap) * 0.5f);
        const float controlWidth = half - gap;
        ImGui::BeginGroup();
        label(TextStyle::Strong, t.frameGeneration);
        space(8.0f);
        const std::array<const char*, 5> factors = {t.automatic2, t.off, "2x", "3x", "4x"};
        // What the platform lacks stands on "off", greyed out; the settings say why.
        if (!model.platform.frameGeneration) {
            unavailableChoice("pause-fg", factors, 1, controlWidth);
        } else {
            config.graphics.frameGenerationFactor =
                segmented("pause-fg", factors, config.graphics.frameGenerationFactor, controlWidth);
        }
        ImGui::EndGroup();
        ImGui::SameLine(half);
        ImGui::BeginGroup();
        label(TextStyle::Strong, t.upscaling);
        space(8.0f);
        if (!model.platform.upscaling) {
            const std::array<const char*, 2> methods = {t.off, "Lanczos"};
            unavailableChoice("pause-upscaling", methods, 0, controlWidth);
        } else if (model.rtxVideoAvailable) {
            const std::array<const char*, 3> methods = {t.off, "Lanczos", "RTX Video"};
            config.graphics.superResolutionLevel =
                segmented("pause-upscaling", methods, config.graphics.superResolutionLevel, controlWidth);
        } else {
            const std::array<const char*, 2> methods = {t.off, "Lanczos"};
            config.graphics.superResolutionLevel =
                segmented("pause-upscaling", methods, config.graphics.superResolutionLevel > 0 ? 1 : 0, controlWidth);
        }
        ImGui::EndGroup();
        space(16.0f);

        // Second row: the display with its three steps on the left, the picture style on the right.
        const ImVec2 row = ImGui::GetCursorScreenPos();
        ImGui::BeginGroup();
        label(TextStyle::Strong, t.pauseOverlay);
        space(8.0f);
        const std::array<const char*, 3> displays = {t.off, t.pauseOverlaySmall, t.pauseOverlayAll};
        const int display = !config.network.statsOverlay ? 0 : config.network.statsCompact ? 1 : 2;
        const int chosenDisplay = segmented("pause-display", displays, display, controlWidth);
        config.network.statsOverlay = chosenDisplay != 0;
        if (chosenDisplay != 0) config.network.statsCompact = chosenDisplay == 1;
        ImGui::EndGroup();
        ImGui::SameLine(half);
        ImGui::BeginGroup();
        label(TextStyle::Strong, t.look);
        space(8.0f);
        {
            const std::array<const char*, 3> looks = {t.off, t.lookVivid, t.lookCinema};
            if (!model.platform.looks) unavailableChoice("pause-look", looks, 0, controlWidth);
            else config.graphics.look = segmented("pause-look", looks, std::clamp(config.graphics.look, 0, 2), controlWidth);
        }
        ImGui::EndGroup();
        space(16.0f);

        // Third row: the switches, side by side. Keys, mouse and microphone go to a console over the
        // network; a capture card has no way back. AMD FRC only on an AMD card: anywhere else it could
        // not do anything.
        const bool amdCard = model.gpuVendor == UiModel::GpuVendor::Amd && model.platform.amdFrc;
        const ImVec2 switches = ImGui::GetCursorScreenPos();
        float switchesBottom = switches.y;
        if (!session.capture) {
        ImGui::BeginChild("pause-left", ImVec2(controlWidth, px(amdCard ? 84.0f : 36.0f)), ImGuiChildFlags_NavFlattened,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        pushExplicitSpacing();
        toggleRow(t.kbmTitle, &config.controller.keyboardMouse.enabled);
        if (amdCard) {
            space(8.0f);
            toggleRow(t.amdFrcUse, &config.graphics.amdFrc);
        }
        popExplicitSpacing();
        ImGui::EndChild();
        switchesBottom = ImGui::GetCursorScreenPos().y;
        if (model.microphoneAvailable) {
            ImGui::SetCursorScreenPos(ImVec2(switches.x + half, switches.y));
            ImGui::BeginChild("pause-right", ImVec2(controlWidth, px(36.0f)), ImGuiChildFlags_NavFlattened,
                              ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
            pushExplicitSpacing();
            // What the microphone is doing stands in its label, so nobody has to guess.
            const char* state = !config.audio.microphone ? nullptr
                                : model.microphoneLive   ? t.micLiveHint
                                : model.microphoneMissing ? t.micMissing
                                                          : nullptr;
            const std::string name = state ? std::string(t.micTitle) + "  ·  " + state : std::string(t.micTitle);
            toggleRow((name + "###pause-mic").c_str(), &config.audio.microphone);
            popExplicitSpacing();
            ImGui::EndChild();
        }
        }
        ImGui::SetCursorScreenPos(ImVec2(row.x, std::max(switchesBottom, ImGui::GetCursorScreenPos().y)));
        ImGui::Dummy(ImVec2(1.0f, 1.0f));
        if (!(config == before)) actions_.configChanged();
        space(24.0f);
    }

    // ---- what to do next. Leaving sits apart on the right, away from the button pressed most.
    const ImVec2 buttons = ImGui::GetCursorScreenPos();
    if (button(t.resume, ButtonKind::Primary)) pauseMenu_ = false;
    // Where a controller starts: the one choice that changes nothing.
    ImGui::SetItemDefaultFocus();
    if (std::exchange(menuOpenedByPad_, false)) ImGui::SetNavCursorVisible(true);
    ImGui::SameLine(0.0f, px(8.0f));
    if (button(t.settings, ButtonKind::Secondary)) showSettingsInGame(SettingsTab::Picture);
    if (keys) {
        ImGui::SameLine(0.0f, px(8.0f));
        if (button(t.pauseLayout, ButtonKind::Secondary)) {
            showSettingsInGame(SettingsTab::Keyboard);
            scrollSettingsTo(1.0f);
        }
    }
    // A capture card has no console on the line to send to rest.
    const bool capture = session.capture;
    const float sleepWidth = capture ? 0.0f : buttonSize(t.sleepConsole).x + px(8.0f);
    const float leaveWidth = buttonSize(capture ? t.captureStop : t.disconnect).x;
    ImGui::SetCursorScreenPos(ImVec2(buttons.x + width - sleepWidth - leaveWidth, buttons.y));
    if (button(capture ? t.captureStop : t.disconnect, ButtonKind::Secondary)) actions_.disconnect();
    if (!capture) {
        ImGui::SameLine(0.0f, px(8.0f));
        if (button(t.sleepConsole, ButtonKind::Quiet)) actions_.sleepAndDisconnect();
    }
    space(16.0f);
    label(TextStyle::Caption, t.pauseKeys, p.textTertiary);
    if (model.controllerConnected && !session.capture) {
        space(6.0f);
        label(TextStyle::Caption, format(t.pausePadKeys, {padMenuButton(model)}), p.textTertiary);
    }
}

namespace {

/// The way to the console while connecting: this PC, the router, through Sony's servers the way across the
/// internet and the router at home, then the PS5. The station the connection has reached lights up, a dot runs
/// along the stretch it is on, and a line below says what happens there (`stage` is session::ConnectStage).
void drawConnectionPath(const Strings& t, bool throughSony, int stage, bool reducedMotion) {
    const Palette& p = palette();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float radius = px(22.0f);
    const float labelGap = px(8.0f);
    const float labelHeight = measure(TextStyle::Caption, "Ag").y;
    const float height = radius * 2.0f + labelGap + labelHeight;

    enum class Icon { Pc, Router, Cloud, Console };
    struct Node {
        Icon icon;
        const char* name;
    };
    std::vector<Node> nodes{{Icon::Pc, t.pathThisPc}, {Icon::Router, t.pathRouter}};
    if (throughSony) {
        nodes.push_back({Icon::Cloud, t.pathSony});
        nodes.push_back({Icon::Router, t.pathHome});
    }
    nodes.push_back({Icon::Console, "PS5"});
    const int last = static_cast<int>(nodes.size()) - 1;
    // Which station the connection is at. Leaving this PC it is on its way to the router; at home Sony's steps
    // do not exist, and the console is reached when it answers.
    int current = 1;
    if (stage >= 3) current = last;
    else if (throughSony && stage == 2) current = 3;
    else if (throughSony && stage == 1) current = 2;
    const bool arrived = stage >= 4; // the console let us in: the way is complete

    // The first and last station need room for their outline and for the ring that pulses around the one the
    // connection is at; without it the window cuts both at its edge.
    const float ring = radius + px(5.0f);
    const float edge = std::max(ring, std::max(measure(TextStyle::Caption, nodes.front().name).x,
                                               measure(TextStyle::Caption, nodes.back().name).x) * 0.5f);
    const float step = (width - 2.0f * edge) / static_cast<float>(last);
    const float y = start.y + radius;
    std::vector<ImVec2> centres;
    for (int i = 0; i <= last; ++i) centres.emplace_back(start.x + edge + step * static_cast<float>(i), y);

    // Stretches already crossed are solid, the rest dotted.
    for (int i = 0; i < last; ++i) {
        const float from = centres[i].x + radius + px(6.0f);
        const float to = centres[i + 1].x - radius - px(6.0f);
        if (i + 1 < current || (arrived && i + 1 <= current)) {
            draw->AddLine(ImVec2(from, y), ImVec2(to, y), toU32(p.accent, 0.8f), px(2.0f));
        } else {
            for (float x = from; x <= to; x += px(7.0f)) draw->AddCircleFilled(ImVec2(x, y), px(1.4f), toU32(p.textTertiary, 0.6f));
        }
    }
    // The dot on the stretch the connection is on now, running towards the station it is trying to reach.
    if (!arrived) {
        const float from = centres[current - 1].x + radius;
        const float to = centres[current].x - radius;
        const float phase = reducedMotion ? 0.5f : static_cast<float>(std::fmod(ImGui::GetTime() / 1.2, 1.0));
        const ImVec2 dot(from + (to - from) * phase, y);
        draw->AddCircleFilled(dot, px(7.0f), toU32(p.accent, 0.25f));
        draw->AddCircleFilled(dot, px(4.0f), toU32(p.accent));
    }

    const ImU32 ink = toU32(p.text);
    const ImU32 dim = toU32(p.textTertiary);
    const float s = px(1.0f);
    for (int i = 0; i <= last; ++i) {
        const ImVec2 c = centres[i];
        const bool reached = i < current || (arrived && i == current);
        const bool here = i == current && !arrived;
        const ImU32 icon = reached || here ? ink : dim;
        draw->AddCircleFilled(c, radius, toU32(p.surfaceRaised));
        if (here && !reducedMotion) {
            const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0f);
            draw->AddCircle(c, radius + px(3.0f) * pulse, toU32(p.accent, 0.35f + 0.35f * pulse), 0, px(2.0f));
        }
        draw->AddCircle(c, radius, reached || here ? toU32(p.accent) : toU32(p.hairline), 0, px(reached || here ? 2.0f : 1.0f));
        switch (nodes[i].icon) {
            case Icon::Pc: // a laptop: screen and base
                draw->AddRect(ImVec2(c.x - 10 * s, c.y - 8 * s), ImVec2(c.x + 10 * s, c.y + 5 * s), icon, 2 * s, 0, 1.8f * s);
                draw->AddLine(ImVec2(c.x - 13 * s, c.y + 8 * s), ImVec2(c.x + 13 * s, c.y + 8 * s), icon, 2.2f * s);
                break;
            case Icon::Router: // a box with two aerials and its lights
                draw->AddRect(ImVec2(c.x - 12 * s, c.y), ImVec2(c.x + 12 * s, c.y + 8 * s), icon, 2 * s, 0, 1.8f * s);
                draw->AddLine(ImVec2(c.x - 7 * s, c.y), ImVec2(c.x - 9 * s, c.y - 10 * s), icon, 1.8f * s);
                draw->AddLine(ImVec2(c.x + 7 * s, c.y), ImVec2(c.x + 9 * s, c.y - 10 * s), icon, 1.8f * s);
                for (int light = -1; light <= 1; ++light) {
                    draw->AddCircleFilled(ImVec2(c.x + static_cast<float>(light) * 5 * s, c.y + 4 * s), 1.4f * s,
                                          reached || here ? toU32(p.ready) : dim);
                }
                break;
            case Icon::Cloud: { // the internet and Sony's servers
                const ImU32 cloud = reached || here ? toU32(p.textSecondary) : dim;
                draw->AddCircleFilled(ImVec2(c.x - 6 * s, c.y + 2 * s), 6 * s, cloud);
                draw->AddCircleFilled(ImVec2(c.x + 1 * s, c.y - 3 * s), 8 * s, cloud);
                draw->AddCircleFilled(ImVec2(c.x + 8 * s, c.y + 2 * s), 5.5f * s, cloud);
                fill(draw, ImVec2(c.x - 6 * s, c.y + 2 * s), ImVec2(c.x + 8 * s, c.y + 7.5f * s), cloud);
                break;
            }
            case Icon::Console: // standing upright, a light band down the middle
                draw->AddRectFilled(ImVec2(c.x - 6 * s, c.y - 12 * s), ImVec2(c.x + 6 * s, c.y + 12 * s), icon, 4 * s);
                draw->AddRectFilled(ImVec2(c.x - 1.5f * s, c.y - 10 * s), ImVec2(c.x + 1.5f * s, c.y + 10 * s),
                                    toU32(p.surfaceRaised));
                break;
        }
        const float labelWidth = measure(TextStyle::Caption, nodes[i].name).x;
        drawText(draw, ImVec2(std::floor(c.x - labelWidth * 0.5f), y + radius + labelGap), TextStyle::Caption,
                 reached || here ? p.text : p.textTertiary, nodes[i].name);
    }
    ImGui::Dummy(ImVec2(width, height));
    space(12.0f);
    const char* steps[] = {t.stageStarting, t.stageAtSony, t.stageRouters, t.stageAtConsole, t.stageLoggedIn, t.stageMeasuring};
    label(TextStyle::Body, steps[std::clamp(stage, 0, 5)], p.textSecondary);
}

} // namespace

void UiManager::drawSession(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const SessionView& session = model.session;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const bool presenting = model.stream && model.stream->presenting;
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    // The picture stays visible behind the menu, which fades in over it.
    const float shown = presenting && model.state == AppState::Streaming ? menuShown_ : 1.0f;
    // Nearly solid: where computed pictures alternate with real ones, a picture that shows through reads as a flicker.
    if (presenting) ImGui::SetNextWindowBgAlpha(0.94f * shown);
    // Steering with a controller or the keyboard needs a window that has the
    // focus. Nothing gives this one the focus by itself: it is no pop-up and
    // nobody has clicked it yet.
    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow) &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        ImGui::SetNextWindowFocus();
    }
    ImGui::Begin("session", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);

    // One short column, a little above the middle: the place the eye rests.
    const float margin = px(kPageMargin);
    // The menu over the picture has more to show than the waiting screens and gets more room.
    const bool menu = presenting && model.state == AppState::Streaming;
    const float column = std::min(px(menu ? 760.0f : 520.0f), viewport->Size.x - 2.0f * margin);
    const float top = menu ? std::max(margin, std::floor((viewport->Size.y - px(470.0f)) * 0.42f))
                           : std::floor(viewport->Size.y * 0.30f);
    ImGui::SetCursorPos(ImVec2(std::floor((viewport->Size.x - column) * 0.5f), top + std::floor((1.0f - shown) * px(10.0f))));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * std::max(shown, 0.02f));
    ImGui::BeginChild("session-column", ImVec2(column, 0.0f), ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    pushExplicitSpacing();

    // A title with a spinner or a status dot in front of it.
    const auto heading = [&](const std::string& text, bool busy) {
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float titleHeight = measure(TextStyle::Display, text).y;
        if (busy) {
            ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + (titleHeight - px(22.0f)) * 0.5f + px(1.0f)));
            spinner(11.0f);
            ImGui::SetCursorScreenPos(ImVec2(start.x + px(34.0f), start.y));
        } else {
            statusDot(ImGui::GetWindowDrawList(), ImVec2(start.x + px(5.0f), start.y + titleHeight * 0.5f + px(1.0f)),
                      p.ready, false);
            ImGui::SetCursorScreenPos(ImVec2(start.x + px(22.0f), start.y));
        }
        label(TextStyle::Display, text);
    };
    const std::string attempt = std::to_string(session.attempt);
    const std::string attempts = std::to_string(session.attempts);

    if (model.state == AppState::Connecting && session.loginPinRequested) {
        label(TextStyle::Display, format(t.loginPinTitle, {session.consoleName}));
        space(8.0f);
        paragraph(TextStyle::Body, t.loginPinBody, p.textSecondary);
        space(16.0f);
        const bool complete = loginPin_.size() >= 4;
        const bool enter = textField(t.loginPinLabel, loginPin_, "0000",
                                     session.loginPinWrong && loginPin_.empty() ? FieldState::Invalid : FieldState::Neutral,
                                     session.loginPinWrong && loginPin_.empty() ? t.loginPinWrong : "",
                                     ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_Password |
                                         ImGuiInputTextFlags_EnterReturnsTrue,
                                     px(200.0f), TextStyle::Title);
        space(20.0f);
        const bool submit = button(t.loginPinSubmit, ButtonKind::Primary, ImVec2(0, 0), complete);
        ImGui::SameLine();
        if (button(t.cancel, ButtonKind::Quiet) || cancelPressed()) actions_.disconnect();
        if ((submit || enter) && complete) {
            actions_.submitLoginPin(loginPin_);
            loginPin_.clear();
        }
    } else if (model.state == AppState::Connecting) {
        heading(format(t.connecting, {session.consoleName}), true);
        space(8.0f);
        paragraph(TextStyle::Body,
                  session.waitingForRelease   ? std::string(t.waitingForRelease)
                  : session.pairingThroughSony ? std::string(t.pairingThroughSonyHint)
                  : session.attempt > 1       ? format(t.connectingAttempt, {attempt, attempts})
                  : session.throughSony       ? std::string(t.connectingSonyHint)
                                              : std::string(t.connectingHint),
                  p.textSecondary);
        if (!session.capture) {
            space(24.0f);
            drawConnectionPath(t, session.throughSony, session.connectStage, model.reducedMotion);
        }
        space(24.0f);
        if (button(t.cancel, ButtonKind::Secondary) || cancelPressed()) actions_.disconnect();
    } else if (model.state == AppState::Reconnecting) {
        heading(format(t.reconnectingTitle, {session.consoleName}), true);
        space(8.0f);
        paragraph(TextStyle::Body,
                  session.waitingForRelease ? std::string(t.waitingForRelease) : format(t.reconnectingBody, {attempt, attempts}),
                  p.textSecondary);
        if (!session.capture) {
            space(24.0f);
            drawConnectionPath(t, session.throughSony, session.connectStage, model.reducedMotion);
        }
        space(24.0f);
        if (button(t.cancel, ButtonKind::Secondary) || cancelPressed()) actions_.disconnect();
    } else if (model.state == AppState::Disconnecting) {
        heading(t.disconnecting, true);
    } else if (menu) {
        drawPauseMenu(model);
    } else {
        heading(format(t.streamingTitle, {session.consoleName}), false);
        space(8.0f);
        const char* body = presenting ? t.pauseBody
                           : session.connectedSeconds > 5 ? t.streamingNoPicture
                                                          : t.streamingBody;
        paragraph(TextStyle::Body, body, p.textSecondary);
        if (!model.controllerConnected) {
            space(8.0f);
            paragraph(TextStyle::Body, t.streamingNoController, p.standby);
        }
        space(16.0f);
        label(TextStyle::Caption,
              format(t.streamingReceived, {std::to_string(session.videoFrames), std::to_string(session.audioPackets),
                                           number(static_cast<float>(session.receivedMegabytes), 1)}),
              p.textTertiary);
        if (session.framesLost > 0) {
            space(4.0f);
            label(TextStyle::Caption, format(t.streamingLost, {std::to_string(session.framesLost)}), p.textTertiary);
        }
        space(24.0f);
        // The controller is busy playing, so these are for mouse and keyboard.
        if (presenting) {
            if (button(t.resume, ButtonKind::Primary)) pauseMenu_ = false;
            ImGui::SameLine();
        }
        if (button(t.disconnect, presenting ? ButtonKind::Secondary : ButtonKind::Primary)) actions_.disconnect();
        ImGui::SameLine();
        if (button(t.sleepConsole, ButtonKind::Secondary)) actions_.sleepAndDisconnect();

        if (presenting && model.config) {
            // What can be changed without leaving the game.
            space(24.0f);
            hairline();
            space(12.0f);
            bool overlay = model.config->network.statsOverlay;
            toggleRow(t.pauseOverlay, &overlay);
            if (overlay != model.config->network.statsOverlay) {
                model.config->network.statsOverlay = overlay;
                actions_.configChanged();
            }
            space(12.0f);
            // The gear sits in front of the label; the blanks keep its place free.
            const float blank = measure(TextStyle::Strong, " ").x;
            const float gear = px(16.0f);
            const int blanks = static_cast<int>(std::ceil((gear + px(8.0f)) / std::max(blank, 1.0f)));
            const std::string caption = std::string(static_cast<std::size_t>(blanks), ' ') + t.settings + "##in-game";
            if (button(caption.c_str(), ButtonKind::Secondary)) showSettingsInGame(SettingsTab::Picture);
            const ImVec2 min = ImGui::GetItemRectMin();
            const ImVec2 max = ImGui::GetItemRectMax();
            const float textWidth = measure(TextStyle::Strong, std::string(static_cast<std::size_t>(blanks), ' ') + t.settings).x;
            drawGear(ImGui::GetWindowDrawList(),
                     ImVec2(min.x + ((max.x - min.x) - textWidth) * 0.5f + gear * 0.5f, (min.y + max.y) * 0.5f),
                     gear * 0.5f, toU32(p.text));
        }
    }

    popExplicitSpacing();
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::End();
}

// ---- settings ----------------------------------------------------------

void UiManager::drawSettings(const UiModel& model) {
    const Strings& t = *text_;
    if (!beginSheet("settings-sheet", 600.0f)) return;
    if (!model.config) {
        endSheet();
        return;
    }
    AppConfig& config = *model.config;
    const AppConfig before = config;

    label(TextStyle::Title, t.settings);
    space(14.0f);
    // Five pages on top. Everything one steers with shares "Controls", which has its own row below.
    constexpr std::array<SettingsTab, 5> kTop = {SettingsTab::Stream, SettingsTab::Picture, SettingsTab::Controller,
                                                 SettingsTab::Capture, SettingsTab::Advanced};
    const auto controls = [](SettingsTab tab) {
        return tab == SettingsTab::Controller || tab == SettingsTab::Keyboard || tab == SettingsTab::Wheel;
    };
    const auto input = [](SettingsTab tab) { return tab == SettingsTab::Stream || tab == SettingsTab::Network; };
    const auto advanced = [](SettingsTab tab) {
        return tab == SettingsTab::Advanced || tab == SettingsTab::Sound || tab == SettingsTab::Connection ||
               tab == SettingsTab::Extras;
    };
    const auto topOf = [&](SettingsTab tab) {
        if (controls(tab)) return 2;
        if (input(tab)) return 0;
        if (advanced(tab)) return 4;
        return static_cast<int>(std::find(kTop.begin(), kTop.end(), tab) - kTop.begin());
    };
    const std::array<const char*, 5> tabs = {t.tabStream, t.tabPicture, t.tabControls, t.tabCapture, t.tabAdvanced};
    const int top = topOf(settingsTab_);
    int chosen = segmented("tabs", tabs, top, ImGui::GetContentRegionAvail().x);
    // On a controller the shoulder buttons turn the pages, as they do on the console.
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) chosen = (chosen + 1) % 5;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) chosen = (chosen + 4) % 5;
    if (chosen != top) {
        settingsTab_ = chosen == 2   ? controlsTab_
                       : chosen == 0 ? inputTab_
                       : chosen == 4 ? advancedTab_
                                     : kTop[static_cast<std::size_t>(chosen)];
    }
    // The row under "Controls" takes its height from the list below, so the sheet keeps its size.
    float rowHeight = 0.0f;
    if (controls(settingsTab_)) {
        const float rowTop = ImGui::GetCursorScreenPos().y;
        space(10.0f);
        const std::array<const char*, 3> pages = {t.tabController, t.tabKeyboard, t.tabWheel};
        const int page = static_cast<int>(settingsTab_) - static_cast<int>(SettingsTab::Controller);
        const int picked = segmented("controls-tabs", pages, page, ImGui::GetContentRegionAvail().x * 0.75f);
        settingsTab_ = static_cast<SettingsTab>(static_cast<int>(SettingsTab::Controller) + picked);
        controlsTab_ = settingsTab_;
        rowHeight = ImGui::GetCursorScreenPos().y - rowTop;
    } else if (input(settingsTab_)) {
        // "Input": what is asked of the console, and how the link to it went.
        const float rowTop = ImGui::GetCursorScreenPos().y;
        space(10.0f);
        const std::array<const char*, 2> pages = {t.tabInputStream, t.tabNetwork};
        const int picked = segmented("input-tabs", pages, settingsTab_ == SettingsTab::Network ? 1 : 0,
                                     ImGui::GetContentRegionAvail().x * 0.5f);
        settingsTab_ = picked == 1 ? SettingsTab::Network : SettingsTab::Stream;
        inputTab_ = settingsTab_;
        rowHeight = ImGui::GetCursorScreenPos().y - rowTop;
    } else if (advanced(settingsTab_)) {
        // "Advanced" grew long; four pages keep each of them short. The order of the enum is the order here.
        const float rowTop = ImGui::GetCursorScreenPos().y;
        space(10.0f);
        const std::array<const char*, 4> pages = {t.tabAdvancedGeneral, t.tabAdvancedSound, t.tabAdvancedConnection,
                                                  t.tabAdvancedExtras};
        const int page = static_cast<int>(settingsTab_) - static_cast<int>(SettingsTab::Advanced);
        const int picked = segmented("advanced-tabs", pages, page, ImGui::GetContentRegionAvail().x * 0.75f);
        settingsTab_ = static_cast<SettingsTab>(static_cast<int>(SettingsTab::Advanced) + picked);
        if (settingsTab_ != SettingsTab::Advanced) hardwareResetAsking_ = false;
        advancedTab_ = settingsTab_;
        rowHeight = ImGui::GetCursorScreenPos().y - rowTop;
    }
    space(18.0f);

    // A fixed height keeps the sheet from jumping when the tab changes. The
    // scrollbar lives in the sheet's right margin, so controls keep their edge.
    const float contentWidth = ImGui::GetContentRegionAvail().x;
    const float bodyHeight = std::min(px(440.0f), ImGui::GetMainViewport()->Size.y - px(260.0f)) - rowHeight;
    const ImVec2 bodyMin = ImGui::GetCursorScreenPos();
    // One window, not one in another: from the sheet a controller only finds what lies in a direct
    // child, and with two of them it went from the tabs straight to "Done", past the whole list.
    ImGui::SetNextWindowContentSize(ImVec2(contentWidth, 0.0f));
    ImGui::BeginChild("settings-body", ImVec2(contentWidth + px(12.0f), bodyHeight), ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoBackground);
    if (settingsScrollTo_ >= 0.0f) ImGui::SetScrollY(ImGui::GetScrollMaxY() * settingsScrollTo_);
    const float scrollY = ImGui::GetScrollY();
    const float scrollMax = ImGui::GetScrollMaxY();
    switch (settingsTab_) {
        case SettingsTab::Stream: drawStreamTab(model, config); break;
        case SettingsTab::Network: drawNetworkTab(model); break;
        case SettingsTab::Picture: drawPictureTab(model, config); break;
        case SettingsTab::Controller: drawControllerTab(model, config); break;
        case SettingsTab::Keyboard: drawKeyboardMouse(model, config); break;
        case SettingsTab::Wheel: drawWheel(model, config); break;
        case SettingsTab::Capture: drawCaptureTab(model); break;
        case SettingsTab::Advanced: drawAdvancedTab(model, config); break;
        case SettingsTab::Sound: drawSoundTab(model, config); break;
        case SettingsTab::Connection: drawConnectionTab(model, config); break;
        case SettingsTab::Extras: drawExtrasTab(model, config); break;
    }
    space(4.0f);
    ImGui::EndChild();

    // Content that continues beyond the visible part fades out instead of being cut. The fade is a
    // window of its own, made after the list: drawn into the sheet itself it lay underneath the list,
    // which is a window too, and rows were cut hard in the middle.
    const ImU32 solid = toU32(palette().surfaceRaised);
    const ImU32 clear = toU32(palette().surfaceRaised, 0.0f);
    const float fade = px(24.0f);
    const ImVec2 afterBody = ImGui::GetCursorScreenPos();
    const auto fadeOver = [&](const char* id, float top, ImU32 upper, ImU32 lower) {
        ImGui::SetCursorScreenPos(ImVec2(bodyMin.x, top));
        ImGui::BeginChild(id, ImVec2(contentWidth, fade), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoScrollbar);
        ImGui::GetWindowDrawList()->AddRectFilledMultiColor(ImVec2(bodyMin.x, top), ImVec2(bodyMin.x + contentWidth, top + fade),
                                                           upper, upper, lower, lower);
        ImGui::EndChild();
    };
    if (scrollY > 1.0f) fadeOver("fade-top", bodyMin.y, solid, clear);
    if (scrollY < scrollMax - 1.0f) fadeOver("fade-bottom", bodyMin.y + bodyHeight - fade, clear, solid);
    ImGui::SetCursorScreenPos(afterBody);

    space(18.0f);
    alignRight(buttonSize(t.done).x);
    const bool done = button(t.done, ButtonKind::Primary) || cancelPressed();

    // Changes apply as they are made; there is nothing to confirm or discard.
    if (!(config == before)) actions_.configChanged();
    if (done) {
        closeSheet();
        ImGui::CloseCurrentPopup();
    }
    endSheet();
}

void UiManager::drawStreamTab(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;
    flowStrip(t, model, config, false);
    space(12.0f);
    paragraph(TextStyle::Caption, t.inputIntro, palette().textSecondary);
    if (model.state == AppState::Streaming && model.session.settingsChanged) {
        // Opened from inside the game: the console keeps sending what it was
        // asked for until the session is started again.
        space(12.0f);
        paragraph(TextStyle::Caption, t.inputApplyHint, palette().standby);
        space(8.0f);
        if (button(t.inputApply, ButtonKind::Secondary)) {
            actions_.applyStreamSettings();
            closeSheet();
            pauseMenu_ = false;
        }
    }
    space(16.0f);

    // One switch instead of five choices. The values below stay stored and
    // come back when it is switched off.
    bool automatic = isAutomatic(config);
    if (toggleRow(t.inputAuto, &automatic)) {
        // Switched off, sanitize() names the profile the stored values match.
        config.activeProfile = std::string(automatic ? kProfileAuto : kProfileCustom);
    }
    paragraph(TextStyle::Caption, t.inputAutoHint, palette().textSecondary);
    if (automatic) {
        space(8.0f);
        paragraph(TextStyle::Caption, t.inputAutoHdr, palette().textSecondary);
        // Only where the processor unpacks the video, or where it is on: elsewhere it would be one more
        // switch without a reason.
        const bool softwareDecoding = model.hardware.known && !model.hardware.info.hardwareVideoDecoding;
        if (softwareDecoding || config.autoUpTo720p) {
            space(14.0f);
            toggleRow(t.inputUpTo720p, &config.autoUpTo720p);
            hint(t.inputUpTo720pHint);
        }
        return;
    }
    space(18.0f);

    // Frame rate and resolution side by side: two short choices of the same kind.
    const float half = ImGui::GetContentRegionAvail().x * 0.5f;
    ImGui::BeginGroup();
    sectionTitle(t.frameRate, true);
    const std::array<const char*, 2> rates = {"30 fps", "60 fps"};
    config.stream.fps = segmented("fps", rates, config.stream.fps >= 60 ? 1 : 0) == 1 ? 60 : 30;
    ImGui::EndGroup();
    ImGui::SameLine(half);
    ImGui::BeginGroup();
    sectionTitle(t.resolution, true);
    const std::array<const char*, 2> resolutions = {"1080p", "720p"};
    const bool hd = segmented("resolution", resolutions, config.stream.height == 720 ? 1 : 0) == 1;
    config.stream.width = hd ? 1280 : 1920;
    config.stream.height = hd ? 720 : 1080;
    ImGui::EndGroup();

    sectionTitle(t.codec);
    const std::array<const char*, 2> codecs = {"HEVC", "H.264"};
    config.stream.codec = segmented("codec", codecs, config.stream.codec == VideoCodec::H264 ? 1 : 0) == 1
                              ? VideoCodec::H264
                              : VideoCodec::Hevc;
    hint(t.codecHint);

    space(14.0f);
    toggleRow(t.hdr, &config.stream.hdr, config.stream.codec == VideoCodec::Hevc);
    paragraph(TextStyle::Caption, t.hdrHint, palette().textSecondary);

    space(18.0f);
    float mbit = static_cast<float>(config.stream.bitrateKbps) / 1000.0f;
    const std::string value = format(t.bitrateValue, {std::to_string(static_cast<int>(std::lround(mbit)))});
    if (sliderRow(t.bitrate, &mbit, kMinBitrateKbps / 1000.0f, kMaxBitrateKbps / 1000.0f, value)) {
        config.stream.bitrateKbps = static_cast<int>(std::lround(mbit)) * 1000;
    }
    hint(t.bitrateHint);
}

void UiManager::drawPictureTab(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;
    flowStrip(t, model, config, true);
    space(12.0f);
    paragraph(TextStyle::Caption, t.outputIntro, palette().textSecondary);
    space(16.0f);

    sectionTitle(t.frameGeneration, true);
    // The position on the control is the stored value: 0 is automatic, 1 is off.
    const std::array<const char*, 5> factors = {t.automatic2, t.off, "2x", "3x", "4x"};
    if (!model.platform.frameGeneration) {
        unavailableChoice("fg", factors, 1);
        hint(missingHere(model));
    } else {
        config.graphics.frameGenerationFactor = segmented("fg", factors, config.graphics.frameGenerationFactor);
        const int streamFps = isAutomatic(config) ? model.requestedStream.fps : config.stream.fps;
        const std::string fps = std::to_string(streamFps);
        const bool automatic = config.graphics.frameGenerationFactor == 0;
        const int factor = media::frameGenerationFactorFor(config.graphics.frameGenerationFactor, streamFps, model.displayHz);
        // The real picture is shown this long after it arrived, so the ones before it fit in.
        const std::string delay = std::to_string(static_cast<int>(std::lround(1000.0 / streamFps * (factor - 1) / factor)));
        const std::string shown = std::to_string(streamFps * factor);
        if (!automatic && factor < config.graphics.frameGenerationFactor) {
            // The screen has fewer refreshes than the chosen factor needs.
            hint(format(t.frameGenerationCapped,
                        {std::to_string(static_cast<int>(std::lround(model.displayHz))), std::to_string(factor), fps}));
        } else if (factor > 1) {
            hint(format(automatic ? t.frameGenerationAutoOn : t.frameGenerationHint, {fps, shown, delay}));
        } else {
            hint(format(automatic ? t.frameGenerationAutoOff : t.frameGenerationOffHint, {fps}));
        }
    }

    // AMD's method, beta. Greyed out on other cards, so it is clear it exists and why it cannot be chosen.
    {
        space(14.0f);
        const bool amd = model.gpuVendor == UiModel::GpuVendor::Amd && model.platform.amdFrc;
        const ImVec2 start = ImGui::GetCursorScreenPos();
        toggleRow(t.amdFrcUse, &config.graphics.amdFrc, amd);
        const ImVec2 after = ImGui::GetCursorScreenPos();
        const ImVec2 labelSize = measure(TextStyle::Body, t.amdFrcUse);
        const float pillHeight = measure(TextStyle::Caption, t.beta).y + px(4.0f);
        ImGui::SetCursorScreenPos(ImVec2(start.x + labelSize.x + px(10.0f), start.y + (px(36.0f) - pillHeight) * 0.5f));
        pill(t.beta, palette().beta);
        ImGui::SetCursorScreenPos(after);
        if (!model.platform.amdFrc) {
            hint(missingHere(model));
        } else if (!amd) {
            hint(t.amdFrcOnlyAmd);
        } else {
            hint(t.amdFrcHint);
            if (config.graphics.amdFrc && !model.amdFrcActive && !model.amdFrcError.empty()) {
                space(4.0f);
                paragraph(TextStyle::Caption, model.amdFrcError, palette().textTertiary);
            }
        }
    }

    space(18.0f);
    // RTX Video is NVIDIA's. On other cards it stays in the list, greyed out, so it is clear what the
    // choice would be; the menu in the game leaves it out there.
    sectionTitle(t.upscaling, true);
    const std::array<const char*, 3> methods = {t.off, "Lanczos", "RTX Video"};
    if (!model.platform.upscaling) {
        // Enlarging and sharpening are one step; without it neither happens, and there is no slider either.
        unavailableChoice("upscaling", methods, 0);
        hint(missingHere(model));
    } else if (model.rtxVideoAvailable) {
        config.graphics.superResolutionLevel = segmented("upscaling", methods, config.graphics.superResolutionLevel);
        hint(config.graphics.superResolutionLevel >= 2 ? t.upscalingRtxHint : t.upscalingHint);
    } else {
        // A file from a PC with an NVIDIA card keeps its choice; here it means Lanczos.
        const int shown = std::min(config.graphics.superResolutionLevel, 1);
        const int chosen = segmented("upscaling", methods, shown, 0.0f, 1u << 2);
        if (chosen != shown) config.graphics.superResolutionLevel = chosen;
        hint(t.upscalingHint);
        space(4.0f);
        const char* why = model.platform.os == HardwareInfo::Os::Linux          ? t.upscalingRtxOnlyWindows
                          : model.gpuVendor == UiModel::GpuVendor::Nvidia ? t.upscalingRtxMissing
                                                                          : t.upscalingRtxOnlyNvidia;
        paragraph(TextStyle::Caption, why, palette().textTertiary);
    }

    if (model.platform.upscaling) {
        space(18.0f);
        float sharpness = config.graphics.sharpness * 100.0f;
        if (sliderRow(t.sharpness, &sharpness, 0.0f, 100.0f, std::to_string(static_cast<int>(std::lround(sharpness))) + " %")) {
            config.graphics.sharpness = std::round(sharpness) / 100.0f;
        }
        hint(t.sharpnessHint);
    }

    space(14.0f);
    if (model.platform.deband) {
        toggleRow(t.deband, &config.graphics.deband);
        paragraph(TextStyle::Caption, t.debandHint, palette().textSecondary);
    } else {
        bool off = false;
        toggleRow(t.deband, &off, false);
        hint(missingHere(model));
    }

    space(18.0f);
    label(TextStyle::Strong, t.look);
    space(8.0f);
    const std::array<const char*, 3> looks = {t.off, t.lookVivid, t.lookCinema};
    if (!model.platform.looks) {
        unavailableChoice("look", looks, 0);
        hint(missingHere(model));
    } else {
        config.graphics.look = segmented("look", looks, std::clamp(config.graphics.look, 0, 2));
        hint(t.lookHint);
    }
    if (model.platform.looks && config.graphics.look != 0) {
        space(10.0f);
        float strength = config.graphics.lookStrength * 100.0f;
        if (sliderRow(t.lookStrength, &strength, 0.0f, 100.0f, std::to_string(static_cast<int>(std::lround(strength))) + " %")) {
            config.graphics.lookStrength = std::round(strength) / 100.0f;
        }
    }

    space(14.0f);
    toggleRow(t.vsync, &config.graphics.vsync);
    paragraph(TextStyle::Caption, t.vsyncHint, palette().textSecondary);
}

void UiManager::drawControllerTab(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;

    sectionTitle(t.activeController, true);
    const std::string current = config.controller.preferredName.empty() ? t.automatic : config.controller.preferredName;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(px(8.0f)), std::round(px(8.0f))));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8.0f), px(6.0f)));
    if (ImGui::BeginCombo("##controller", current.c_str())) {
        if (ImGui::Selectable(t.automatic, config.controller.preferredName.empty())) config.controller.preferredName.clear();
        for (const input::ControllerInfo& info : model.controllers) {
            if (ImGui::Selectable(info.name.c_str(), info.name == config.controller.preferredName)) {
                config.controller.preferredName = info.name;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::PopStyleVar(2);
    hint(model.controllerConnected ? t.controllerAutoHint : t.controllerNone);

    drawControllerTest(model);

    space(20.0f);
    float deadzone = config.controller.deadzone * 100.0f;
    if (sliderRow(t.deadzone, &deadzone, 0.0f, 30.0f, std::to_string(static_cast<int>(std::lround(deadzone))) + " %")) {
        config.controller.deadzone = std::round(deadzone) / 100.0f;
    }
    hint(t.deadzoneHint);

    space(14.0f);
    toggleRow(t.rumble, &config.controller.rumble);
    space(2.0f);
    toggleRow(t.adaptiveTriggers, &config.controller.adaptiveTriggers);
    hint(t.adaptiveTriggersHint);

    if (model.controllerTouchpad.offered) {
        const UiModel::ControllerTouchpadView& touchpad = model.controllerTouchpad;
        sectionTitle(t.touchpadTitle);
        paragraph(TextStyle::Caption, t.touchpadHint, palette().textSecondary);
        space(10.0f);
        if (touchpad.kept) {
            paragraph(TextStyle::Body, t.touchpadKept, palette().ready);
        } else {
            if (button(touchpad.working ? t.touchpadWorking : t.touchpadKeep, ButtonKind::Secondary, ImVec2(0, 0),
                       !touchpad.working)) {
                actions_.keepControllerTouchpadFromDesktop();
            }
            if (!touchpad.error.empty()) {
                space(6.0f);
                paragraph(TextStyle::Caption, t.touchpadFailed, palette().danger);
            }
        }
    }
}

/// A steering wheel with pedals, beta: nobody has tried one on real hardware yet. The axes are shown by
/// moving them, never guessed; each row shows live what the wheel does.
void UiManager::drawWheel(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;
    const Palette& p = palette();
    input::WheelSettings& wheel = config.controller.wheel;
    const UiModel::WheelView& view = model.wheel;

    {
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const ImVec2 title = measure(TextStyle::Strong, t.wheelTitle);
        label(TextStyle::Strong, t.wheelTitle);
        const float pillHeight = measure(TextStyle::Caption, t.beta).y + px(4.0f);
        ImGui::SetCursorScreenPos(ImVec2(start.x + title.x + px(10.0f), start.y + (title.y - pillHeight) * 0.5f));
        pill(t.beta, p.beta);
        ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + std::max(title.y, pillHeight)));
    }
    space(8.0f);
    if (view.devices.empty()) {
        paragraph(TextStyle::Caption, t.wheelNone, p.textSecondary);
        return;
    }
    const std::string current = wheel.device.empty() ? std::string(t.wheelChoose) : wheel.device;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(px(8.0f)), std::round(px(8.0f))));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8.0f), px(6.0f)));
    if (ImGui::BeginCombo("##wheel", current.c_str())) {
        for (const input::JoystickInfo& device : view.devices) {
            if (ImGui::Selectable(device.name.c_str(), device.name == wheel.device)) actions_.chooseWheel(device.name);
        }
        ImGui::EndCombo();
    }
    ImGui::PopStyleVar(2);
    if (wheel.device.empty()) {
        hint(t.wheelChooseHint);
        return;
    }
    if (!view.present) {
        hint(t.wheelMissing);
        return;
    }
    space(10.0f);
    toggleRow(t.wheelUse, &wheel.enabled);
    hint(t.wheelHint);
    space(12.0f);

    // One row per part: name, what it does now, which axis or button, and the button to show it.
    const float width = ImGui::GetContentRegionAvail().x;
    const auto row = [&](int target, const std::string& name, const std::string& assigned, float level, bool centred,
                         bool lit, bool bar) {
        ImGui::PushID(target);
        const float height = px(36.0f);
        const ImVec2 min = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 nameSize = measure(TextStyle::Body, name);
        drawText(draw, ImVec2(min.x, min.y + (height - nameSize.y) * 0.5f), TextStyle::Body, lit ? p.accent : p.text, name);
        // The live bar: from the middle for steering, from the left for pedals.
        const float barX = min.x + width * 0.30f;
        const float barWidth = width * 0.22f;
        const float barY = min.y + height * 0.5f - px(3.0f);
        const bool waiting = view.capturing == target;
        // While waiting, the instruction takes the bar's place: it needs the room, and the bar says nothing yet.
        bar = bar && !waiting;
        if (bar) fill(draw, ImVec2(barX, barY), ImVec2(barX + barWidth, barY + px(6.0f)), toU32(p.control), px(3.0f));
        if (bar && level != 0.0f) {
            const float from = centred ? barX + barWidth * 0.5f : barX;
            const float to = centred ? from + barWidth * 0.5f * std::clamp(level, -1.0f, 1.0f)
                                     : barX + barWidth * std::clamp(level, 0.0f, 1.0f);
            fill(draw, ImVec2(std::min(from, to), barY), ImVec2(std::max(from, to), barY + px(6.0f)), toU32(p.accent),
                 px(3.0f));
        }
        const std::string status = waiting ? std::string(target <= static_cast<int>(input::WheelTarget::Brake)
                                                             ? (target == 0 ? t.wheelTurnNow : t.wheelPressPedalNow)
                                                             : t.wheelPressButtonNow)
                                           : assigned;
        const ImVec2 statusSize = measure(TextStyle::Caption, status);
        drawText(draw, ImVec2(bar ? barX + barWidth + px(14.0f) : barX, min.y + (height - statusSize.y) * 0.5f), TextStyle::Caption,
                 waiting ? p.accent : p.textSecondary, status);
        const char* action = waiting ? t.cancel : t.wheelAssign;
        ImGui::SetCursorScreenPos(ImVec2(min.x + width - buttonSize(action).x, min.y));
        if (button(action, ButtonKind::Secondary)) {
            if (waiting) actions_.endWheelCapture();
            else actions_.captureWheel(target);
        }
        ImGui::SetCursorScreenPos(ImVec2(min.x, min.y + height));
        space(6.0f);
        ImGui::PopID();
    };
    const auto axisText = [&](int axis) {
        return axis < 0 ? std::string(t.wheelNotAssigned) : format(t.wheelAxis, {std::to_string(axis + 1)});
    };
    const auto buttonText = [&](int index) {
        return index < 0 ? std::string(t.wheelNotAssigned) : format(t.wheelButton, {std::to_string(index + 1)});
    };
    row(static_cast<int>(input::WheelTarget::Steer), t.wheelSteer, axisText(wheel.steerAxis), view.steer, true, false, true);
    row(static_cast<int>(input::WheelTarget::Gas), t.wheelGas, axisText(wheel.gas.axis), view.gas, false, false, true);
    row(static_cast<int>(input::WheelTarget::Brake), t.wheelBrake, axisText(wheel.brake.axis), view.brake, false, false, true);
    static constexpr std::array<std::pair<input::PadControl, input::Button>, input::kWheelButtonTargets> kButtons = {{
        {input::PadControl::Cross, input::Button::Cross},     {input::PadControl::Circle, input::Button::Circle},
        {input::PadControl::Square, input::Button::Square},   {input::PadControl::Triangle, input::Button::Triangle},
        {input::PadControl::L1, input::Button::L1},           {input::PadControl::R1, input::Button::R1},
        {input::PadControl::L3, input::Button::L3},           {input::PadControl::R3, input::Button::R3},
        {input::PadControl::Options, input::Button::Options}, {input::PadControl::Create, input::Button::Create},
        {input::PadControl::Touchpad, input::Button::Touchpad}, {input::PadControl::Ps, input::Button::Ps},
    }};
    for (int i = 0; i < input::kWheelButtonTargets; ++i) {
        const auto& [control, pressedAs] = kButtons[static_cast<std::size_t>(i)];
        row(static_cast<int>(input::WheelTarget::Cross) + i, controlLabel(t, control),
            buttonText(wheel.buttons[static_cast<std::size_t>(i)]), 0.0f, false,
            (view.pressed & input::mask(pressedAs)) != 0, false);
    }
    hint(t.wheelDpadHint);

    space(16.0f);
    float steering = wheel.steering;
    const std::string value = number(steering, 1) + "x";
    if (sliderRow(t.wheelSteering, &steering, 0.5f, 3.0f, value)) wheel.steering = std::round(steering * 10.0f) / 10.0f;
    hint(t.wheelSteeringHint);
    if (view.force) {
        space(14.0f);
        float centering = wheel.centering * 100.0f;
        if (sliderRow(t.wheelCentering, &centering, 0.0f, 100.0f,
                      std::to_string(static_cast<int>(std::lround(centering))) + " %")) {
            wheel.centering = std::round(centering) / 100.0f;
        }
        hint(t.wheelCenteringHint);
    }
}

namespace {

/// What a key is called on its cap.
std::string keyLabel(const Strings& t, int code) {
    namespace key = input::key;
    if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9')) return std::string(1, static_cast<char>(code));
    if (code >= key::F1 && code <= key::F1 + 23) return "F" + std::to_string(code - key::F1 + 1);
    if (code >= 0x60 && code <= 0x69) return "Num " + std::to_string(code - 0x60);
    switch (code) {
        case key::None: return t.kbmUnassigned;
        case key::MouseLeft: return t.keyMouseLeft;
        case key::MouseRight: return t.keyMouseRight;
        case key::MouseMiddle: return t.keyMouseMiddle;
        case key::MouseBack: return format(t.keyMouseSide, {"4"});
        case key::MouseForward: return format(t.keyMouseSide, {"5"});
        case key::WheelUp: return t.keyWheelUp;
        case key::WheelDown: return t.keyWheelDown;
        case key::Space: return t.keySpace;
        case key::Shift: return t.keyShift;
        case key::Ctrl: return t.keyCtrl;
        case key::Alt: return "Alt";
        case key::Tab: return "Tab";
        case key::Enter: return t.keyEnter;
        case key::Backspace: return t.keyBackspace;
        case key::Up: return format(t.keyArrow, {t.padUp});
        case key::Down: return format(t.keyArrow, {t.padDown});
        case key::Left: return format(t.keyArrow, {t.padLeft});
        case key::Right: return format(t.keyArrow, {t.padRight});
        case key::Home: return "Pos1 / Home";
        case 0x23: return "Ende / End";
        case 0x21: return "Bild auf / PgUp";
        case 0x22: return "Bild ab / PgDn";
        case 0x2D: return "Einfg / Ins";
        case 0x14: return "Caps Lock";
        default: return format(t.keyOther, {std::to_string(code)});
    }
}

std::string controlLabel(const Strings& t, input::PadControl control) {
    using input::PadControl;
    switch (control) {
        case PadControl::Cross: return t.padCross;
        case PadControl::Circle: return t.padCircle;
        case PadControl::Square: return t.padSquare;
        case PadControl::Triangle: return t.padTriangle;
        case PadControl::DpadUp: return format(t.padDpad, {t.padUp});
        case PadControl::DpadDown: return format(t.padDpad, {t.padDown});
        case PadControl::DpadLeft: return format(t.padDpad, {t.padLeft});
        case PadControl::DpadRight: return format(t.padDpad, {t.padRight});
        case PadControl::L1: return "L1";
        case PadControl::R1: return "R1";
        case PadControl::L2: return "L2";
        case PadControl::R2: return "R2";
        case PadControl::L3: return "L3";
        case PadControl::R3: return "R3";
        case PadControl::Options: return "Options";
        case PadControl::Create: return "Create";
        case PadControl::Touchpad: return t.padTouchpad;
        case PadControl::Ps: return t.padPs;
        case PadControl::LeftStickUp: return format(t.padLeftStick, {t.padUp});
        case PadControl::LeftStickDown: return format(t.padLeftStick, {t.padDown});
        case PadControl::LeftStickLeft: return format(t.padLeftStick, {t.padLeft});
        case PadControl::LeftStickRight: return format(t.padLeftStick, {t.padRight});
        case PadControl::RightStickUp: return format(t.padRightStick, {t.padUp});
        case PadControl::RightStickDown: return format(t.padRightStick, {t.padDown});
        case PadControl::RightStickLeft: return format(t.padRightStick, {t.padLeft});
        case PadControl::RightStickRight: return format(t.padRightStick, {t.padRight});
        case PadControl::Count: break;
    }
    return {};
}

/// A controller, drawn from above, with one of its parts lit. `lit` is how
/// strongly, per control; the shapes follow the DualSense loosely.
void drawGamepad(ImDrawList* draw, ImVec2 origin, float scale, const std::array<float, input::kPadControlCount>& lit) {
    using input::PadControl;
    const Palette& p = palette();
    const auto at = [&](float x, float y) { return ImVec2(origin.x + x * scale, origin.y + y * scale); };
    const auto glow = [&](PadControl control) { return lit[static_cast<std::size_t>(control)]; };
    const auto mix = [&](const ImVec4& base, float amount) {
        return toU32(ImVec4(base.x + (p.accent.x - base.x) * amount, base.y + (p.accent.y - base.y) * amount,
                            base.z + (p.accent.z - base.z) * amount, 1.0f));
    };
    const ImU32 body = toU32(p.control);
    const ImVec4 part = p.controlHover;
    const ImVec4 ink = p.textTertiary;

    // Triggers and shoulder buttons sit behind the body.
    fill(draw, at(70, 6), at(128, 40), mix(part, glow(PadControl::L2)), 10.0f * scale);
    fill(draw, at(292, 6), at(350, 40), mix(part, glow(PadControl::R2)), 10.0f * scale);
    fill(draw, at(56, 30), at(140, 52), mix(part, glow(PadControl::L1)), 8.0f * scale);
    fill(draw, at(280, 30), at(364, 52), mix(part, glow(PadControl::R1)), 8.0f * scale);
    // The body with its two grips.
    fill(draw, at(40, 44), at(380, 170), body, 44.0f * scale);
    draw->AddCircleFilled(at(82, 172), 46.0f * scale, body, 48);
    draw->AddCircleFilled(at(338, 172), 46.0f * scale, body, 48);

    fill(draw, at(152, 50), at(268, 104), mix(part, glow(PadControl::Touchpad)), 10.0f * scale);
    fill(draw, at(132, 58), at(144, 76), mix(part, glow(PadControl::Create)), 5.0f * scale);
    fill(draw, at(276, 58), at(288, 76), mix(part, glow(PadControl::Options)), 5.0f * scale);
    draw->AddCircleFilled(at(210, 136), 9.0f * scale, mix(part, glow(PadControl::Ps)), 24);

    // Directional buttons.
    const auto dpad = [&](PadControl control, float x, float y) {
        fill(draw, at(x - 9, y - 9), at(x + 9, y + 9), mix(part, glow(control)), 4.0f * scale);
    };
    dpad(PadControl::DpadUp, 92, 80);
    dpad(PadControl::DpadDown, 92, 118);
    dpad(PadControl::DpadLeft, 73, 99);
    dpad(PadControl::DpadRight, 111, 99);

    // The four buttons, each with its sign.
    const float sign = 5.0f * scale;
    const float line = std::max(1.0f, 1.6f * scale);
    const auto face = [&](PadControl control, float x, float y) {
        draw->AddCircleFilled(at(x, y), 12.0f * scale, mix(part, glow(control)), 24);
        return at(x, y);
    };
    const ImU32 mark = toU32(ink, 1.0f);
    ImVec2 c = face(PadControl::Triangle, 328, 76);
    draw->AddTriangle(ImVec2(c.x, c.y - sign), ImVec2(c.x - sign, c.y + sign * 0.8f), ImVec2(c.x + sign, c.y + sign * 0.8f), mark, line);
    c = face(PadControl::Circle, 351, 99);
    draw->AddCircle(c, sign, mark, 20, line);
    c = face(PadControl::Cross, 328, 122);
    draw->AddLine(ImVec2(c.x - sign, c.y - sign), ImVec2(c.x + sign, c.y + sign), mark, line);
    draw->AddLine(ImVec2(c.x - sign, c.y + sign), ImVec2(c.x + sign, c.y - sign), mark, line);
    c = face(PadControl::Square, 305, 99);
    draw->AddRect(ImVec2(c.x - sign, c.y - sign), ImVec2(c.x + sign, c.y + sign), mark, 0.0f, 0, line);

    // The sticks: the ring lights up towards the side that is meant, the cap for a press.
    const auto stick = [&](float x, float y, PadControl up, PadControl press) {
        const ImVec2 centre = at(x, y);
        draw->AddCircleFilled(centre, 24.0f * scale, toU32(part), 32);
        const PadControl sides[4] = {up, static_cast<PadControl>(static_cast<int>(up) + 1),
                                     static_cast<PadControl>(static_cast<int>(up) + 2),
                                     static_cast<PadControl>(static_cast<int>(up) + 3)};
        // Up, down, left, right as quarter arcs of the ring.
        const float middles[4] = {-1.5708f, 1.5708f, 3.1416f, 0.0f};
        for (int i = 0; i < 4; ++i) {
            const float amount = glow(sides[i]);
            if (amount < 0.02f) continue;
            draw->PathArcTo(centre, 21.0f * scale, middles[i] - 0.7f, middles[i] + 0.7f, 16);
            draw->PathStroke(toU32(p.accent, amount), 0, 5.0f * scale);
        }
        draw->AddCircleFilled(centre, 15.0f * scale, mix(p.control, glow(press)), 28);
    };
    stick(150, 142, PadControl::LeftStickUp, PadControl::L3);
    stick(270, 142, PadControl::RightStickUp, PadControl::R3);
}

} // namespace

/// The controller as it is right now: every press, both sticks, both
/// triggers, drawn on the controller itself. Below it, vibration and the
/// adaptive triggers can be tried without a console.
void UiManager::drawControllerTest(const UiModel& model) {
    using input::Button;
    using input::PadControl;
    const Strings& t = *text_;
    const Palette& p = palette();
    controllerTabDrawn_ = true;
    if (!model.controllerConnected) return;
    const bool streaming = model.state == AppState::Streaming || model.state == AppState::Connecting ||
                           model.state == AppState::Reconnecting;

    sectionTitle(t.padTestTitle);
    const input::ControllerState& s = model.controllerState;
    std::array<float, input::kPadControlCount> lit{};
    const auto set = [&](PadControl control, float value) { lit[static_cast<std::size_t>(control)] = std::clamp(value, 0.0f, 1.0f); };
    static constexpr std::pair<PadControl, Button> kButtons[] = {
        {PadControl::Cross, Button::Cross},       {PadControl::Circle, Button::Circle},     {PadControl::Square, Button::Square},
        {PadControl::Triangle, Button::Triangle}, {PadControl::DpadUp, Button::DpadUp},     {PadControl::DpadDown, Button::DpadDown},
        {PadControl::DpadLeft, Button::DpadLeft}, {PadControl::DpadRight, Button::DpadRight}, {PadControl::L1, Button::L1},
        {PadControl::R1, Button::R1},             {PadControl::L3, Button::L3},             {PadControl::R3, Button::R3},
        {PadControl::Options, Button::Options},   {PadControl::Create, Button::Create},     {PadControl::Touchpad, Button::Touchpad},
        {PadControl::Ps, Button::Ps},
    };
    for (const auto& [control, pressed] : kButtons) set(control, s.pressed(pressed) ? 1.0f : 0.0f);
    set(PadControl::L2, static_cast<float>(s.l2) / 255.0f);
    set(PadControl::R2, static_cast<float>(s.r2) / 255.0f);
    const float lx = static_cast<float>(s.leftX) / 32767.0f, ly = static_cast<float>(s.leftY) / 32767.0f;
    const float rx = static_cast<float>(s.rightX) / 32767.0f, ry = static_cast<float>(s.rightY) / 32767.0f;
    set(PadControl::LeftStickUp, -ly);
    set(PadControl::LeftStickDown, ly);
    set(PadControl::LeftStickLeft, -lx);
    set(PadControl::LeftStickRight, lx);
    set(PadControl::RightStickUp, -ry);
    set(PadControl::RightStickDown, ry);
    set(PadControl::RightStickLeft, -rx);
    set(PadControl::RightStickRight, rx);

    const float width = ImGui::GetContentRegionAvail().x;
    const float scale = std::min(1.0f, width / px(520.0f)) * px(1.0f);
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const ImVec2 origin(start.x + (width - 420.0f * scale) * 0.5f, start.y);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    drawGamepad(draw, origin, scale, lit);
    // Where each stick stands, as a dot on its cap.
    const auto stickDot = [&](float x, float y, float dx, float dy) {
        draw->AddCircleFilled(ImVec2(origin.x + (x + dx * 11.0f) * scale, origin.y + (y + dy * 11.0f) * scale), 3.5f * scale,
                              toU32(p.text));
    };
    stickDot(150.0f, 142.0f, lx, ly);
    stickDot(270.0f, 142.0f, rx, ry);
    ImGui::Dummy(ImVec2(width, 226.0f * scale));

    // The figures that a drawing cannot show.
    std::string figures = "L2 " + std::to_string(static_cast<int>(std::lround(s.l2 / 2.55f))) + " %  ·  R2 " +
                          std::to_string(static_cast<int>(std::lround(s.r2 / 2.55f))) + " %";
    if (model.controller.reportsPerSecond > 1.0f) {
        figures += "  ·  " + format(t.padTestRate, {number(model.controller.reportsPerSecond, 0),
                                                    number(1000.0f / model.controller.reportsPerSecond, 0)});
    }
    label(TextStyle::Caption, figures, p.textSecondary);
    space(12.0f);

    if (button(t.padTestVibration, ButtonKind::Secondary, ImVec2(0, 0), !streaming)) actions_.testVibration();
    const bool dualSense = model.controller.type == input::ControllerType::DualSense ||
                           model.controller.type == input::ControllerType::DualSenseEdge;
    if (dualSense) {
        space(14.0f);
        label(TextStyle::Strong, t.padTestTriggers);
        space(8.0f);
        const std::array<const char*, 4> effects = {t.off, t.padTestResistance, t.padTestPoint, t.padTestShake};
        const int chosen = segmented("trigger-test", effects, streaming ? 0 : triggerTest_);
        if (!streaming && chosen != triggerTest_) {
            triggerTest_ = chosen;
            actions_.testTriggers(chosen);
        }
    }
    hint(streaming ? t.padTestBusy : dualSense ? t.padTestHint : t.padTestHintPlain);
}

void UiManager::drawKeyboardMouse(const UiModel& model, AppConfig& config) {
    using input::PadControl;
    const Strings& t = *text_;
    const Palette& p = palette();
    input::KeyboardMouseSettings& settings = config.controller.keyboardMouse;
    Animator& animator = context().animator;

    // A page of its own since 0.18.0. Under the controller's settings it made that page three screens long,
    // and what belongs to the controller and what to the keyboard was hard to tell apart.
    // No heading: the page's own name on the tab says it.
    toggleRow(t.kbmEnable, &settings.enabled);
    paragraph(TextStyle::Caption, t.kbmHint, p.textSecondary);
    if (!settings.enabled) {
        if (bindingControl_ >= 0) {
            bindingControl_ = -1;
            actions_.endKeyCapture();
        }
        return;
    }

    // Which layout the fields below belong to: the one for all games, or a
    // game's own. When the settings open, that is the one in use right now.
    if (!editedGameChosen_) {
        editedGameChosen_ = true;
        editedGameId_ = input::gameLayout(settings, model.currentGameId) ? model.currentGameId : std::string{};
    }
    if (!editedGameId_.empty() && !input::gameLayout(settings, editedGameId_)) editedGameId_.clear();
    const auto stopWaiting = [&] {
        if (bindingControl_ < 0) return;
        bindingControl_ = -1;
        actions_.endKeyCapture();
    };

    space(16.0f);
    label(TextStyle::Strong, t.kbmFor);
    space(8.0f);
    {
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        const float chipHeight = px(30.0f);
        ImVec2 at = ImGui::GetCursorScreenPos();
        const float left = at.x;
        ImDrawList* chips = ImGui::GetWindowDrawList();
        const auto chip = [&](const std::string& name, const std::string& id, int index) {
            const ImVec2 size = measure(TextStyle::Body, name);
            const float chipWidth = size.x + px(28.0f);
            if (at.x + chipWidth > right && at.x > left) {
                at.x = left;
                at.y += chipHeight + px(8.0f);
            }
            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(index);
            const bool clicked = ImGui::InvisibleButton("layout-chip", ImVec2(chipWidth, chipHeight), ImGuiButtonFlags_EnableNav);
            const bool over = ImGui::IsItemHovered();
            ImGui::PopID();
            const bool chosen = editedGameId_ == id;
            const ImVec2 max(at.x + chipWidth, at.y + chipHeight);
            fill(chips, at, max, toU32(chosen ? p.accent : over ? p.controlHover : p.control), chipHeight * 0.5f);
            drawText(chips, ImVec2(at.x + px(14.0f), at.y + (chipHeight - size.y) * 0.5f), TextStyle::Body,
                     chosen ? p.onAccent : p.text, name);
            if (clicked && !chosen) {
                editedGameId_ = id;
                stopWaiting();
            }
            at.x += chipWidth + px(8.0f);
        };
        chip(t.kbmAllGames, std::string{}, 0);
        // By index: choosing one must not disturb the list it is drawn from.
        for (std::size_t i = 0; i < settings.games.size(); ++i) {
            const std::string id = settings.games[i].titleId;
            chip(settings.games[i].name.empty() ? id : settings.games[i].name, id, static_cast<int>(i) + 1);
        }
        ImGui::SetCursorScreenPos(ImVec2(left, at.y + chipHeight));
        ImGui::Dummy(ImVec2(1.0f, 1.0f));
    }
    space(8.0f);
    const bool gameKnown = !model.currentGameId.empty();
    const std::string gameName = model.currentGameName.empty() ? model.currentGameId : model.currentGameName;
    if (gameKnown && !input::gameLayout(settings, model.currentGameId) && settings.games.size() < input::kMaxGameLayouts) {
        // A new one starts as a copy of the general layout, which is the nearest thing to what is wanted.
        if (button(format(t.kbmAddGame, {gameName}).c_str(), ButtonKind::Secondary)) {
            input::GameKeyLayout added;
            added.titleId = model.currentGameId;
            added.name = model.currentGameName;
            added.keys = settings.keys;
            added.mouseSensitivity = settings.mouseSensitivity;
            added.invertY = settings.invertY;
            settings.games.push_back(std::move(added));
            editedGameId_ = model.currentGameId;
            stopWaiting();
        }
        space(6.0f);
    } else if (!editedGameId_.empty()) {
        const input::GameKeyLayout* chosen = input::gameLayout(settings, editedGameId_);
        const std::string name = chosen && !chosen->name.empty() ? chosen->name : editedGameId_;
        if (edgeButton(format(t.kbmRemoveGame, {name}).c_str(), ButtonKind::Quiet)) {
            std::erase_if(settings.games, [&](const input::GameKeyLayout& game) { return game.titleId == editedGameId_; });
            editedGameId_.clear();
            stopWaiting();
        }
        space(6.0f);
    }
    paragraph(TextStyle::Caption, gameKnown || !settings.games.empty() ? t.kbmGamesHint : t.kbmNoGameHint, p.textSecondary);

    input::GameKeyLayout* edited = input::gameLayout(settings, editedGameId_);
    std::array<int, input::kPadControlCount>& keys = edited ? edited->keys : settings.keys;
    float& mouseSensitivity = edited ? edited->mouseSensitivity : settings.mouseSensitivity;
    bool& invertY = edited ? edited->invertY : settings.invertY;

    space(16.0f);
    float sensitivity = mouseSensitivity * 100.0f;
    if (sliderRow(t.kbmSensitivity, &sensitivity, 20.0f, 400.0f, std::to_string(static_cast<int>(std::lround(sensitivity))) + " %")) {
        mouseSensitivity = std::round(sensitivity / 5.0f) * 5.0f / 100.0f;
    }
    hint(t.kbmSensitivityHint);
    space(8.0f);
    toggleRow(t.kbmInvertY, &invertY);

    sectionTitle(t.kbmLayout);
    // Where to start from. The third field only says that the keys are neither of the two.
    {
        const std::optional<input::KeyPreset> preset = input::presetOf(keys);
        const int shown = preset ? static_cast<int>(*preset) : 2;
        const std::array<const char*, 3> presets = {t.kbmPresetStandard, t.kbmPresetOpenWorld, t.kbmPresetOwn};
        const int chosen = segmented("kbm-preset", presets, shown);
        if (chosen != shown && chosen < 2) {
            keys = input::presetKeyBindings(static_cast<input::KeyPreset>(chosen));
            stopWaiting();
        }
        hint(!preset ? t.kbmPresetOwnHint
                     : *preset == input::KeyPreset::OpenWorld ? t.kbmPresetOpenWorldHint : t.kbmPresetStandardHint);
    }
    space(10.0f);
    paragraph(TextStyle::Caption, t.kbmLayoutHint, p.textSecondary);
    space(12.0f);

    // The key that was waited for has come.
    if (bindingControl_ >= 0 && model.capturedKey != 0) {
        const int code = model.capturedKey;
        if (code == input::key::Delete) {
            keys[static_cast<std::size_t>(bindingControl_)] = input::key::None;
        } else if (code > 0 && !input::isReservedKey(code)) {
            // A key stands for one control: it leaves the one it stood for before.
            for (int& other : keys) {
                if (other == code) other = input::key::None;
            }
            keys[static_cast<std::size_t>(bindingControl_)] = code;
        }
        bindingControl_ = -1;
        actions_.endKeyCapture();
    }


    // The controller itself. Its parts light up for the row under the mouse and for the one that waits.
    const float width = ImGui::GetContentRegionAvail().x;
    const float scale = std::min(1.0f, width / px(520.0f)) * px(1.0f);
    const ImVec2 origin(ImGui::GetCursorScreenPos().x + (width - 420.0f * scale) * 0.5f, ImGui::GetCursorScreenPos().y);
    const ImVec2 padSpace(width, 226.0f * scale);
    const ImVec2 rowsStart(ImGui::GetCursorScreenPos().x, ImGui::GetCursorScreenPos().y + padSpace.y + px(8.0f));
    // The drawing can be clicked as well: a part of the controller stands for its row below.
    const bool padClicked = ImGui::InvisibleButton("kbm-pad", ImVec2(padSpace.x, padSpace.y + px(8.0f)));
    int hovered = -1;
    if (ImGui::IsItemHovered()) {
        struct Spot {
            PadControl control;
            float x, y, reach;
        };
        static constexpr Spot kSpots[] = {
            {PadControl::L2, 99, 18, 26},        {PadControl::R2, 321, 18, 26},      {PadControl::L1, 98, 44, 20},
            {PadControl::R1, 322, 44, 20},       {PadControl::Touchpad, 210, 77, 34}, {PadControl::Create, 138, 67, 11},
            {PadControl::Options, 282, 67, 11},  {PadControl::Ps, 210, 136, 12},     {PadControl::DpadUp, 92, 80, 11},
            {PadControl::DpadDown, 92, 118, 11}, {PadControl::DpadLeft, 73, 99, 11}, {PadControl::DpadRight, 111, 99, 11},
            {PadControl::Triangle, 328, 76, 13}, {PadControl::Circle, 351, 99, 13},  {PadControl::Cross, 328, 122, 13},
            {PadControl::Square, 305, 99, 13},
        };
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const float mx = (mouse.x - origin.x) / scale;
        const float my = (mouse.y - origin.y) / scale;
        for (const Spot& spot : kSpots) {
            if (std::hypot(mx - spot.x, my - spot.y) <= spot.reach) hovered = static_cast<int>(spot.control);
        }
        // A stick: the cap is its press, the ring around it the four directions.
        const auto stick = [&](float x, float y, PadControl up, PadControl press) {
            const float dx = mx - x;
            const float dy = my - y;
            const float away = std::hypot(dx, dy);
            if (away > 26.0f) return;
            if (away <= 13.0f) hovered = static_cast<int>(press);
            else if (std::abs(dy) >= std::abs(dx)) hovered = static_cast<int>(up) + (dy < 0.0f ? 0 : 1);
            else hovered = static_cast<int>(up) + (dx < 0.0f ? 2 : 3);
        };
        stick(150, 142, PadControl::LeftStickUp, PadControl::L3);
        stick(270, 142, PadControl::RightStickUp, PadControl::R3);
        if (padClicked && hovered >= 0) {
            bindingControl_ = hovered;
            actions_.captureKey();
        }
    }

    const float columnGap = px(24.0f);
    const float columnWidth = (width - columnGap) * 0.5f;
    const float rowHeight = px(30.0f);
    const float chipWidth = std::min(px(128.0f), columnWidth * 0.5f);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const auto column = [&](std::span<const PadControl> controls, float x) {
        for (std::size_t row = 0; row < controls.size(); ++row) {
            const PadControl control = controls[row];
            const int index = static_cast<int>(control);
            const ImVec2 min(x, rowsStart.y + static_cast<float>(row) * rowHeight);
            ImGui::SetCursorScreenPos(min);
            ImGui::PushID(index);
            const bool clicked = ImGui::InvisibleButton("bind", ImVec2(columnWidth, rowHeight - px(4.0f)), ImGuiButtonFlags_EnableNav);
            const bool over = ImGui::IsItemHovered() || hovered == index;
            ImGui::PopID();
            if (over) hovered = index;
            const bool waiting = bindingControl_ == index;
            if (clicked) {
                if (waiting) {
                    bindingControl_ = -1;
                    actions_.endKeyCapture();
                } else {
                    bindingControl_ = index;
                    actions_.captureKey();
                }
            }
            const float textY = min.y + (rowHeight - px(4.0f) - measure(TextStyle::Body, "X").y) * 0.5f;
            drawText(draw, ImVec2(min.x, textY), TextStyle::Body, over || waiting ? p.text : p.textSecondary,
                     controlLabel(t, control));
            // The key, on something that looks like its cap.
            const ImVec2 chipMin(min.x + columnWidth - chipWidth, min.y);
            const ImVec2 chipMax(min.x + columnWidth, min.y + rowHeight - px(4.0f));
            const float lit = animator.to(ImGui::GetID("kbm-chip") + static_cast<ImGuiID>(index), waiting ? 1.0f : over ? 0.35f : 0.0f, 0.18f, 0.0f);
            fill(draw, chipMin, chipMax, toU32(p.control), px(7.0f));
            if (lit > 0.02f) draw->AddRect(chipMin, chipMax, toU32(p.accent, lit), px(7.0f), 0, px(1.5f));
            const int code = keys[static_cast<std::size_t>(index)];
            const std::string text = waiting ? std::string(t.kbmPressKey) : keyLabel(t, code);
            const ImVec4& ink = waiting ? p.accent : code == input::key::None ? p.textTertiary : p.text;
            const ImVec2 size = measure(TextStyle::Caption, text);
            draw->PushClipRect(chipMin, chipMax, true);
            drawText(draw, ImVec2(chipMin.x + std::max(px(6.0f), (chipWidth - size.x) * 0.5f),
                                  chipMin.y + (chipMax.y - chipMin.y - size.y) * 0.5f),
                     TextStyle::Caption, ink, text);
            draw->PopClipRect();
        }
    };
    column(kLeftHand, rowsStart.x);
    column(kRightHand, rowsStart.x + columnWidth + columnGap);
    ImGui::SetCursorScreenPos(ImVec2(rowsStart.x, rowsStart.y + static_cast<float>(kLeftHand.size()) * rowHeight));
    ImGui::Dummy(ImVec2(width, px(1.0f)));

    std::array<float, input::kPadControlCount> lit{};
    for (std::size_t i = 0; i < lit.size(); ++i) {
        const bool on = static_cast<int>(i) == hovered || static_cast<int>(i) == bindingControl_;
        lit[i] = animator.to(ImGui::GetID("kbm-lit") + static_cast<ImGuiID>(i), on ? 1.0f : 0.0f, 0.2f, 0.0f);
    }
    drawGamepad(draw, origin, scale, lit);
    // The right stick is the mouse; that needs no field, only saying.
    {
        const ImVec2 size = measure(TextStyle::Caption, t.kbmMouseLooks);
        drawText(draw, ImVec2(origin.x + 270.0f * scale - size.x * 0.5f, origin.y + 174.0f * scale), TextStyle::Caption,
                 p.textSecondary, t.kbmMouseLooks);
    }

    space(4.0f);
}

// ---- page "Network": how the link went, second by second ------------------

namespace {

/// "4:07", or "1:04:07" past an hour.
std::string clockText(int seconds) {
    seconds = std::max(0, seconds);
    char buffer[24];
    if (seconds >= 3600) {
        std::snprintf(buffer, sizeof(buffer), "%d:%02d:%02d", seconds / 3600, seconds / 60 % 60, seconds % 60);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%d:%02d", seconds / 60, seconds % 60);
    }
    return buffer;
}

/// A step for the axis: 1, 2 or 5 times a power of ten, so that about three lines fit under `top`.
float niceStep(float top) {
    const float rough = std::max(top, 0.001f) / 3.0f;
    const float power = std::pow(10.0f, std::floor(std::log10(rough)));
    for (const float m : {1.0f, 2.0f, 5.0f, 10.0f}) {
        if (m * power >= rough) return m * power;
    }
    return 10.0f * power;
}

} // namespace

void UiManager::drawLinkChart(const char* id, const UiModel::LinkView& link, bool held, float height) {
    const Strings& t = *text_;
    const Palette& p = palette();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const auto& samples = link.samples;
    const float width = ImGui::GetContentRegionAvail().x;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float axisWidth = px(34.0f);
    const float labelHeight = measure(TextStyle::Caption, "0").y;
    const ImVec2 plotMin(origin.x + axisWidth, origin.y + px(4.0f));
    const ImVec2 plotMax(origin.x + width, origin.y + px(height));
    const float plotWidth = plotMax.x - plotMin.x;
    const float plotHeight = plotMax.y - plotMin.y;

    const auto valueOf = [held](const LinkSample& sample) { return held ? sample.unevenMs : sample.mbps; };
    float top = held ? kUnsteadyMs * 2.0f : 1.0f;
    for (const LinkSample& sample : samples) top = std::max(top, valueOf(sample));
    const float step = niceStep(top);
    top = std::ceil(top / step) * step;
    const auto yOf = [&](float value) { return plotMax.y - std::clamp(value / top, 0.0f, 1.0f) * plotHeight; };

    // Recessive grid: a hairline per step, the numbers on the left.
    for (float value = 0.0f; value <= top + step * 0.01f; value += step) {
        const float y = yOf(value);
        draw->AddLine(ImVec2(plotMin.x, y), ImVec2(plotMax.x, y), toU32(p.hairline), 1.0f);
        const std::string text = number(value, step < 1.0f ? 1 : 0);
        const ImVec2 size = measure(TextStyle::Caption, text);
        drawText(draw, ImVec2(plotMin.x - px(6.0f) - size.x, y - size.y * 0.5f), TextStyle::Caption, p.textTertiary, text);
    }

    const std::size_t count = samples.size();
    // Along the time of the stream, not along the samples: seconds without any (a reconnect for changed
    // settings) keep their width. One column per pixel at most; a long stream is drawn as the lowest,
    // mean and highest of each column.
    const int first = count > 0 ? samples.front().second : 0;
    const int last = count > 0 ? samples.back().second : 0;
    const int span = std::max(1, last - first);
    const int columns = std::max(1, std::min(span + 1, static_cast<int>(plotWidth)));
    const auto columnOf = [&](int second) { return (second - first) * (columns - 1) / span; };
    const auto xOfColumn = [&](float column) {
        return plotMin.x + (columns <= 1 ? 0.0f : column / static_cast<float>(columns - 1) * plotWidth);
    };
    const auto xOfSecond = [&](int second) {
        return plotMin.x + static_cast<float>(second - first) / static_cast<float>(span) * plotWidth;
    };
    struct Column {
        float low = 0.0f, high = 0.0f, sum = 0.0f;
        int n = 0;
        bool stalled = false;
        std::uint32_t lost = 0;
    };
    std::vector<Column> cols(static_cast<std::size_t>(columns));
    for (std::size_t i = 0; i < count; ++i) {
        Column& c = cols[static_cast<std::size_t>(std::clamp(columnOf(samples[i].second), 0, columns - 1))];
        const float v = valueOf(samples[i]);
        c.low = c.n == 0 ? v : std::min(c.low, v);
        c.high = c.n == 0 ? v : std::max(c.high, v);
        c.sum += v;
        ++c.n;
        c.stalled = c.stalled || samples[i].stalled;
        c.lost += samples[i].lost;
    }

    // Drop-outs as a band over the whole height, lost pictures as a tick at the foot: both named below the chart.
    const float columnWidth = std::max(px(2.0f), plotWidth / static_cast<float>(std::max(columns, 1)));
    for (int i = 0; i < columns; ++i) {
        const Column& c = cols[static_cast<std::size_t>(i)];
        const float x = xOfColumn(static_cast<float>(i));
        if (c.stalled) fill(draw, ImVec2(x - columnWidth * 0.5f, plotMin.y), ImVec2(x + columnWidth * 0.5f, plotMax.y), toU32(p.danger, 0.28f));
        if (!held && c.lost > 0) {
            fill(draw, ImVec2(x - px(1.0f), plotMax.y - px(8.0f)), ImVec2(x + px(1.0f), plotMax.y), toU32(p.standby));
        }
    }
    if (held) {
        // The mark from which a stream counts as unsteady, named on the line.
        const float y = yOf(kUnsteadyMs);
        for (float x = plotMin.x; x < plotMax.x; x += px(8.0f)) {
            draw->AddLine(ImVec2(x, y), ImVec2(std::min(x + px(4.0f), plotMax.x), y), toU32(p.standby), 1.0f);
        }
        const ImVec2 size = measure(TextStyle::Caption, t.netThreshold);
        drawText(draw, ImVec2(plotMax.x - size.x, y - size.y - px(2.0f)), TextStyle::Caption, p.textSecondary, t.netThreshold);
    }

    // Lowest to highest of each column as a faint band, the mean as the line.
    // A column without seconds breaks the line: nothing was measured there.
    std::vector<ImVec2> line;
    line.reserve(static_cast<std::size_t>(columns));
    const auto flush = [&] {
        if (line.size() >= 2) draw->AddPolyline(line.data(), static_cast<int>(line.size()), toU32(p.accent), ImDrawFlags_None, px(2.0f));
        else if (line.size() == 1) draw->AddCircleFilled(line.front(), px(2.0f), toU32(p.accent));
        line.clear();
    };
    const bool dense = static_cast<int>(count) > columns;
    for (int i = 0; i < columns; ++i) {
        const Column& c = cols[static_cast<std::size_t>(i)];
        if (c.n == 0) {
            flush();
            continue;
        }
        const float x = xOfColumn(static_cast<float>(i));
        if (c.high > c.low && dense) {
            fill(draw, ImVec2(x - columnWidth * 0.5f, yOf(c.high)), ImVec2(x + columnWidth * 0.5f, yOf(c.low)), toU32(p.accent, 0.18f));
        }
        line.emplace_back(x, yOf(c.sum / static_cast<float>(c.n)));
    }
    flush();

    // Time along the foot: start, middle, end.
    const float footY = plotMax.y + px(6.0f);
    if (count > 0) {
        const std::string left = clockText(first), middle = clockText((first + last) / 2), right = clockText(last);
        drawText(draw, ImVec2(plotMin.x, footY), TextStyle::Caption, p.textTertiary, left);
        const ImVec2 midSize = measure(TextStyle::Caption, middle);
        if (last - first >= 4) drawText(draw, ImVec2(plotMin.x + (plotWidth - midSize.x) * 0.5f, footY), TextStyle::Caption, p.textTertiary, middle);
        const ImVec2 rightSize = measure(TextStyle::Caption, right);
        if (last > first) drawText(draw, ImVec2(plotMax.x - rightSize.x, footY), TextStyle::Caption, p.textTertiary, right);
    }

    // Hover: a crosshair and the values of that second.
    ImGui::SetCursorScreenPos(plotMin);
    ImGui::InvisibleButton(id, ImVec2(plotWidth, plotHeight));
    if (ImGui::IsItemHovered() && count > 0) {
        // The second under the pointer, then the nearest one that was measured.
        const float share = std::clamp((ImGui::GetIO().MousePos.x - plotMin.x) / std::max(plotWidth, 1.0f), 0.0f, 1.0f);
        const int wanted = first + static_cast<int>(share * static_cast<float>(span) + 0.5f);
        auto it = std::lower_bound(samples.begin(), samples.end(), wanted,
                                   [](const LinkSample& sample, int second) { return sample.second < second; });
        if (it == samples.end()) --it;
        if (it != samples.begin() && wanted - std::prev(it)->second < it->second - wanted) --it;
        const LinkSample& sample = *it;
        const float x = xOfSecond(sample.second);
        draw->AddLine(ImVec2(x, plotMin.y), ImVec2(x, plotMax.y), toU32(p.textSecondary), 1.0f);
        draw->AddCircleFilled(ImVec2(x, yOf(valueOf(sample))), px(4.0f), toU32(p.accent));
        const std::string head = format(t.netHover, {clockText(sample.second), number(sample.mbps, 1), number(sample.fps, 0)});
        std::string more;
        if (sample.stalled) more = t.netHoverStall;
        if (sample.lost > 0) more += (more.empty() ? "" : "  ·  ") + format(t.netHoverLost, {std::to_string(sample.lost)});
        more += (more.empty() ? "" : "  ·  ") + format(t.netHoverHeld, {number(sample.unevenMs, 0)});
        ImDrawList* front = ImGui::GetForegroundDrawList();
        const ImVec2 headSize = measure(TextStyle::Caption, head);
        const ImVec2 moreSize = measure(TextStyle::Caption, more);
        const float pad = px(8.0f);
        const float boxWidth = std::max(headSize.x, moreSize.x) + pad * 2.0f;
        const float boxHeight = headSize.y + moreSize.y + px(4.0f) + pad * 2.0f;
        // Centred on the line, kept inside the chart's width as far as it fits (left edge wins if it does not).
        const float boxX = std::max(plotMin.x, std::min(x - boxWidth * 0.5f, plotMax.x - boxWidth));
        const ImVec2 boxMin(boxX, plotMin.y - boxHeight - px(4.0f));
        const ImVec2 boxMax(boxMin.x + boxWidth, boxMin.y + boxHeight);
        fill(front, boxMin, boxMax, toU32(p.surfaceRaised), px(8.0f));
        front->AddRect(boxMin, boxMax, toU32(p.hairline), px(8.0f));
        drawText(front, ImVec2(boxMin.x + pad, boxMin.y + pad), TextStyle::Caption, p.text, head);
        drawText(front, ImVec2(boxMin.x + pad, boxMin.y + pad + headSize.y + px(4.0f)), TextStyle::Caption, p.textSecondary, more);
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, footY + labelHeight));
}

void UiManager::drawNetworkTab(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const UiModel::LinkView& link = model.link;
    const bool streaming = model.state == AppState::Streaming;

    // The console to test: the one of the last stream, or else the first paired one that answers.
    std::string testHost = link.hostId;
    if (testHost.empty()) {
        for (const ConsoleEntry& console : model.consoles) {
            if (console.registered && console.status != ConsoleStatus::Offline) {
                testHost = console.hostId;
                break;
            }
        }
    }
    // As in the row of a console: the test only while nothing else talks to the console.
    const bool idle = model.state == AppState::Idle || model.state == AppState::Error;
    const auto testButton = [&] {
        if (streaming) {
            hint(t.netTestInGame);
            return;
        }
        if (testHost.empty() || !idle) return;
        space(16.0f);
        if (button(t.netTest, ButtonKind::Secondary)) openConnection(testHost);
        hint(t.netTestHint);
    };

    if (link.consoleName.empty() || link.samples.empty()) {
        paragraph(TextStyle::Body, t.netEmpty, p.textSecondary);
        testButton();
        return;
    }

    const LinkSummary& s = link.summary;
    // ---- headline: which stream, how long, and the verdict in one sentence
    label(TextStyle::Strong, format(link.live ? t.netLive : t.netLast, {link.consoleName}));
    space(4.0f);
    const int length = link.samples.back().second + 1;
    std::string sub = format(t.netLength, {clockText(length)});
    if (link.away) sub += std::string("  ·  ") + t.pauseAway;
    paragraph(TextStyle::Caption, sub, p.textSecondary);
    space(12.0f);
    const int steady = s.steadyPercent();
    const bool settled = s.seconds > 0;
    const char* verdict = !settled ? t.netSteady : steady >= 90 && s.stalls == 0 ? t.netSteady : steady >= 60 ? t.netSomewhat : t.netRough;
    const ImVec4 dot = !settled || (steady >= 90 && s.stalls == 0) ? p.ready : steady >= 60 ? p.standby : p.danger;
    {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float lineHeight = measure(TextStyle::Body, "X").y;
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + px(5.0f), at.y + lineHeight * 0.5f), px(5.0f), toU32(dot));
        ImGui::SetCursorScreenPos(ImVec2(at.x + px(18.0f), at.y));
        paragraph(TextStyle::Body, verdict, p.text);
    }
    if (settled && verdict != t.netSteady) {
        space(4.0f);
        paragraph(TextStyle::Caption, link.away ? t.netAdviceAway : t.netAdviceHome, p.textSecondary);
    }
    space(16.0f);

    // ---- four figures for the whole stream
    const auto tiles = [&](const std::array<std::pair<const char*, std::string>, 4>& items,
                           const std::array<std::string, 4>& notes) {
        const float gap = px(8.0f);
        const float width = ImGui::GetContentRegionAvail().x;
        const int perRow = width < px(460.0f) ? 2 : 4;
        const float tileWidth = std::floor((width - gap * static_cast<float>(perRow - 1)) / static_cast<float>(perRow));
        const float tileHeight = px(68.0f);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (std::size_t i = 0; i < items.size(); ++i) {
            const int row = static_cast<int>(i) / perRow;
            const int col = static_cast<int>(i) % perRow;
            const ImVec2 min(origin.x + static_cast<float>(col) * (tileWidth + gap), origin.y + static_cast<float>(row) * (tileHeight + gap));
            const ImVec2 max(min.x + tileWidth, min.y + tileHeight);
            fill(draw, min, max, toU32(p.control), px(10.0f));
            draw->PushClipRect(ImVec2(min.x + px(10.0f), min.y), ImVec2(max.x - px(10.0f), max.y), true);
            drawText(draw, ImVec2(min.x + px(12.0f), min.y + px(10.0f)), TextStyle::Caption, p.textSecondary, items[i].first);
            drawText(draw, ImVec2(min.x + px(12.0f), min.y + px(28.0f)), TextStyle::Strong, p.text, items[i].second);
            if (!notes[i].empty()) {
                const ImVec2 size = measure(TextStyle::Strong, items[i].second);
                drawText(draw, ImVec2(min.x + px(18.0f) + size.x, min.y + px(30.0f)), TextStyle::Caption, p.textTertiary, notes[i]);
            }
            draw->PopClipRect();
        }
        const int rows = (static_cast<int>(items.size()) + perRow - 1) / perRow;
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + static_cast<float>(rows) * (tileHeight + gap) - gap));
        ImGui::Dummy(ImVec2(width, 0.0f));
    };
    const std::string dash = "–";
    tiles({{{t.netAverage, settled ? format(t.netMbps, {number(s.averageMbps, 1)}) : dash},
            {t.netPeak, settled ? format(t.netMbps, {number(s.peakMbps, 1)}) : dash},
            {t.netLowest, s.lowestAt >= 0 ? format(t.netMbps, {number(s.lowestMbps, 1)}) : dash},
            {t.netSteadyShare, settled ? format(t.netPercent, {std::to_string(steady)}) : dash}}},
          {std::string(), std::string(), s.lowestAt >= 0 ? format(t.netLowestAt, {clockText(s.lowestAt)}) : std::string(),
           std::string()});
    space(22.0f);

    // ---- the bitrate, then how late the pictures were: two charts, each with its own scale
    label(TextStyle::Strong, t.netRateChart);
    space(10.0f);
    drawLinkChart("rate-chart", link, false, 150.0f);
    space(8.0f);
    {
        // What the marks mean, so the colour is never all that tells it.
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float h = measure(TextStyle::Caption, "X").y;
        fill(draw, ImVec2(at.x, at.y + h * 0.2f), ImVec2(at.x + px(10.0f), at.y + h * 0.8f), toU32(p.danger, 0.5f), px(2.0f));
        drawText(draw, ImVec2(at.x + px(16.0f), at.y), TextStyle::Caption, p.textSecondary, t.netStallMark);
        const float second = at.x + px(32.0f) + measure(TextStyle::Caption, t.netStallMark).x;
        fill(draw, ImVec2(second, at.y + h * 0.1f), ImVec2(second + px(2.0f), at.y + h * 0.9f), toU32(p.standby));
        drawText(draw, ImVec2(second + px(8.0f), at.y), TextStyle::Caption, p.textSecondary, t.netLostMark);
        ImGui::Dummy(ImVec2(1.0f, h));
    }
    space(22.0f);
    label(TextStyle::Strong, t.netHeldChart);
    space(10.0f);
    drawLinkChart("held-chart", link, true, 90.0f);
    space(22.0f);

    tiles({{{t.netFps, settled ? number(s.averageFps, 0) : dash},
            {t.netLostPictures, std::to_string(s.lostPictures)},
            {t.netStalls, std::to_string(s.stalls)},
            {t.netRoundTrip, link.roundTripMs > 0.0f ? format(t.netMs, {number(link.roundTripMs, 0)}) : dash}}},
          {std::string(), std::string(), std::string(), std::string()});
    space(10.0f);
    paragraph(TextStyle::Caption, t.netKept, p.textTertiary);
    testButton();
}

void UiManager::drawCaptureTab(const UiModel& model) {
    const Strings& t = *text_;
    const Palette& p = palette();

    sectionTitle(t.captureShots, true);
    paragraph(TextStyle::Caption, t.captureShotsHint, p.textSecondary);
    space(8.0f);
    if (!model.picturesFolder.empty()) {
        label(TextStyle::Body, model.picturesFolder, p.textSecondary);
        space(8.0f);
        if (edgeButton(t.captureOpenFolder, ButtonKind::Link)) actions_.openPicturesFolder();
    }

    sectionTitle(t.captureVideos);
    if (model.recording.available) {
        paragraph(TextStyle::Caption, t.captureVideosHint, p.textSecondary);
        space(8.0f);
        if (!model.videosFolder.empty()) {
            label(TextStyle::Body, model.videosFolder, p.textSecondary);
            space(8.0f);
            ImGui::PushID("videos");
            if (edgeButton(t.captureOpenFolder, ButtonKind::Link)) actions_.openVideosFolder();
            ImGui::PopID();
        }
    } else {
        paragraph(TextStyle::Caption,
                  model.platform.os == HardwareInfo::Os::Linux ? t.captureVideosMissingLinux : t.captureVideosMissing,
                  p.textSecondary);
        if (!model.recording.missing.empty()) {
            space(4.0f);
            paragraph(TextStyle::Caption, model.recording.missing, p.textTertiary);
        }
    }

    // Not built yet: said so, and nothing to switch (rule: no switch that does nothing).
    sectionTitle(t.captureClips);
    paragraph(TextStyle::Caption, t.captureLater, p.textTertiary);
}

void UiManager::drawAdvancedTab(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const bool onLinux = model.platform.os == HardwareInfo::Os::Linux;

    sectionTitle(t.language, true);
    const std::array<const char*, 3> languages = {onLinux ? t.languageAutoLinux : t.languageAuto, "Deutsch", "English"};
    const int language = config.language == "de" ? 1 : config.language == "en" ? 2 : 0;
    const int chosenLanguage = segmented("language", languages, language);
    config.language = chosenLanguage == 1 ? "de" : chosenLanguage == 2 ? "en" : "auto";

    sectionTitle(t.notesTitle);
    toggleRow(t.notesShow, &config.notes.enabled);
    paragraph(TextStyle::Caption, t.notesHint, p.textSecondary);
    if (config.notes.enabled) {
        space(4.0f);
        if (edgeButton(notesExpanded_ ? t.notesChooseLess : t.notesChoose, ButtonKind::Link)) {
            notesExpanded_ = !notesExpanded_;
        }
        if (notesExpanded_) {
            // Each note by its own words, so it is clear what goes.
            const std::array<std::pair<StreamAlert, const char*>, 8> kinds = {{
                {StreamAlert::UnsteadyLink, t.alertUnsteadyLink},
                {StreamAlert::ConnectionStalls, t.alertConnection},
                {StreamAlert::PicturesLost, t.alertLost},
                {StreamAlert::FewerPictures, t.alertFewer},
                {StreamAlert::DecoderBehind, t.alertDecoder},
                {StreamAlert::GraphicsRestored, t.alertGraphicsRestored},
                {StreamAlert::NoController, t.alertNoController},
                {StreamAlert::BatteryLow, t.alertBattery},
            }};
            for (const auto& [alert, label] : kinds) {
                space(6.0f);
                bool shown = alertShown(config.notes, alert);
                ImGui::PushID(static_cast<int>(alert));
                if (toggleRow(label, &shown)) {
                    const std::string key(alertKey(alert));
                    auto& hidden = config.notes.hidden;
                    hidden.erase(std::remove(hidden.begin(), hidden.end(), key), hidden.end());
                    if (!shown) hidden.push_back(key);
                }
                ImGui::PopID();
            }
        }
    }

    // The display over the picture, beside the notes over it. It used to stand under the network buffer,
    // which is about sound.
    sectionTitle(t.statsTitle);
    toggleRow(t.statsOverlay, &config.network.statsOverlay);
    space(8.0f);
    toggleRow(t.statsCompact, &config.network.statsCompact, config.network.statsOverlay);
    space(10.0f);
    label(TextStyle::Body, t.statsCorner);
    space(8.0f);
    {
        const std::array<const char*, 4> corners = {t.cornerTopLeft, t.cornerTopRight, t.cornerBottomLeft, t.cornerBottomRight};
        config.network.statsCorner = segmented("stats-corner", corners, config.network.statsCorner, ImGui::GetContentRegionAvail().x);
    }

    drawHardwareSection(model, config);

    if (model.updaterAvailable) {
        sectionTitle(t.updatesTitle);
        using Phase = update::UpdateStatus::Phase;
        const update::UpdateStatus& update = model.update;
        paragraph(TextStyle::Caption, format(t.updatesInstalled, {update.current.toString()}), p.textSecondary);
        space(6.0f);
        toggleRow(t.updatesAuto, &config.updates.checkAtStartup);
        paragraph(TextStyle::Caption, t.updatesAutoHint, p.textSecondary);
        space(10.0f);

        const bool busy = update.phase == Phase::Checking || update.phase == Phase::Downloading ||
                          update.phase == Phase::Installing;
        const ImVec2 start = ImGui::GetCursorScreenPos();
        if (button(t.updatesCheckNow, ButtonKind::Secondary, ImVec2(0, 0), !busy && update.phase != Phase::RestartNeeded)) {
            actions_.checkForUpdates();
        }
        std::string state;
        if (update.phase == Phase::Checking) state = t.updatesChecking;
        else if (update.phase == Phase::UpToDate) state = t.updatesCurrent;
        else if (update.phase == Phase::Available) state = format(t.updateAvailable, {update.latest.toString()});
        else if (update.phase == Phase::Failed && update.error == update::UpdateError::NoRelease) state = t.updatesNone;
        else if (update.phase == Phase::Failed && !update.failedDuringInstall) state = t.updatesOffline;
        if (!state.empty()) {
            const ImVec2 size = measure(TextStyle::Body, state);
            drawText(ImGui::GetWindowDrawList(),
                     ImVec2(start.x + buttonSize(t.updatesCheckNow).x + px(14.0f), start.y + (px(36.0f) - size.y) * 0.5f),
                     TextStyle::Body, p.textSecondary, state);
        }
    }

    if (model.install.available) {
        sectionTitle(t.installTitle);
        if (model.install.installed) {
            paragraph(TextStyle::Caption, onLinux ? t.installedHintLinux : t.installedHint, p.textSecondary);
        } else {
            paragraph(TextStyle::Caption, format(onLinux ? t.installHintLinux : t.installHint, {model.install.target}),
                      p.textSecondary);
            space(10.0f);
            const bool idle = !model.install.busy && model.state != AppState::Streaming;
            if (button(model.install.busy ? t.installBusy : t.installButton, ButtonKind::Secondary, ImVec2(0, 0), idle)) {
                actions_.installProgram();
            }
            if (!model.install.error.empty()) {
                space(8.0f);
                paragraph(TextStyle::Caption, t.installFailed, p.danger);
                paragraph(TextStyle::Caption, model.install.error, p.textTertiary);
            }
        }
    }
}

void UiManager::drawHardwareSection(const UiModel& model, const AppConfig& config) {
    if (!model.hardware.known) return;
    const Strings& t = *text_;
    const Palette& p = palette();
    sectionTitle(t.hwSection);
    std::string found;
    // One line; the screen is left out here, it is no part of what the settings are chosen for.
    for (const auto& [name, value] : hardwareFacts(t, model.hardware.info)) {
        if (name == t.hwScreen) continue;
        found += (found.empty() ? "" : "  ·  ") + value;
    }
    paragraph(TextStyle::Caption, found, p.textSecondary);
    space(6.0f);
    // What putting them back would change, as far as this platform has it. Nothing: they suit already.
    const std::vector<AdviceLine> changes = adviceLines(model.hardware.advice, model.platform, model.rtxVideoAvailable, &config);
    if (changes.empty()) hardwareResetAsking_ = false;
    paragraph(TextStyle::Caption, changes.empty() ? t.hwMatches : t.hwDiffers, p.textSecondary);
    space(10.0f);
    if (!hardwareResetAsking_) {
        if (button(t.hwReset, ButtonKind::Secondary, ImVec2(0, 0), !changes.empty())) hardwareResetAsking_ = true;
        return;
    }
    // The question names what changes, so nothing comes as a surprise.
    label(TextStyle::Body, t.hwResetQuestion, p.text);
    space(8.0f);
    std::vector<std::pair<std::string, std::string>> rows;
    for (const AdviceLine& line : changes) rows.push_back(adviceText(line));
    ImGui::Indent(px(12.0f));
    factTable(rows);
    ImGui::Unindent(px(12.0f));
    space(2.0f);
    paragraph(TextStyle::Caption, t.hwResetKeeps, p.textTertiary);
    space(10.0f);
    if (button(t.hwResetConfirm, ButtonKind::Secondary)) {
        actions_.applyHardwareSettings();
        hardwareResetAsking_ = false;
    }
    ImGui::SameLine();
    if (button(t.cancel, ButtonKind::Quiet)) hardwareResetAsking_ = false;
}

void UiManager::drawSoundTab(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;
    const Palette& p = palette();

    // Both are about sound: the buffer holds back sound only, the microphone sends it.
    sectionTitle(t.jitter, true);
    {
        const std::array<const char*, 3> jitter = {t.jitterAuto, t.jitterLow, t.jitterStable};
        const std::array<JitterMode, 3> modes = {JitterMode::Auto, JitterMode::LowLatency, JitterMode::Stable};
        const int current = config.network.jitter == JitterMode::Stable       ? 2
                            : config.network.jitter == JitterMode::LowLatency ? 1
                                                                              : 0;
        config.network.jitter = modes[static_cast<std::size_t>(segmented("jitter", jitter, current))];
    }
    hint(t.jitterHint);

    if (model.microphoneAvailable) {
        sectionTitle(t.micTitle);
        toggleRow(t.micEnable, &config.audio.microphone);
        paragraph(TextStyle::Caption, t.micHint, p.textSecondary);
    }
}

void UiManager::drawConnectionTab(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;
    const Palette& p = palette();
    const bool onLinux = model.platform.os == HardwareInfo::Os::Linux;

    if (model.psnRemote.available) {
        using Phase = UiModel::PsnRemoteView::Phase;
        const UiModel::PsnRemoteView& away = model.psnRemote;
        {
            // At the top of the page the pill must not reach above it: the row is as tall as the taller of the two.
            const ImVec2 start = ImGui::GetCursorScreenPos();
            const ImVec2 title = measure(TextStyle::Strong, t.awayTitle);
            const float pillHeight = measure(TextStyle::Caption, t.beta).y + px(4.0f);
            const float rowHeight = std::max(title.y, pillHeight);
            ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + (rowHeight - title.y) * 0.5f));
            label(TextStyle::Strong, t.awayTitle);
            ImGui::SetCursorScreenPos(ImVec2(start.x + title.x + px(10.0f), start.y + (rowHeight - pillHeight) * 0.5f));
            pill(t.beta, p.beta);
            ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + rowHeight));
        }
        space(8.0f);
        paragraph(TextStyle::Caption, t.awayHint, p.textSecondary);
        space(10.0f);
        const bool busy = away.phase == Phase::SigningIn || away.phase == Phase::Fetching;
        if (away.signedIn) {
            std::string state = t.awaySignedIn;
            if (away.listed) {
                std::string names;
                for (const std::string& name : away.consoles) names += (names.empty() ? "" : ", ") + name;
                state = names.empty() ? std::string(t.awayNoConsole) : format(t.awayConsoles, {names});
            }
            paragraph(TextStyle::Body, state, p.text);
            space(10.0f);
            // Trying the way at home is the only check it gets before the first evening away.
            bool tryAtHome = away.tryAtHome;
            const bool idle = model.state == AppState::Idle || model.state == AppState::Error;
            if (toggleRow(t.awayTryAtHome, &tryAtHome, idle)) actions_.tryRemoteAtHome(tryAtHome);
            hint(t.awayTryAtHomeHint);
            space(10.0f);
            if (button(t.awaySignOut, ButtonKind::Secondary, ImVec2(0, 0), model.state != AppState::Streaming)) {
                actions_.signOutRemote();
            }
        } else {
            if (away.expired) {
                paragraph(TextStyle::Caption, t.awayExpired, p.standby);
                space(8.0f);
            }
            // While signing in it can be started again: the browser may have been closed without signing in.
            if (button(busy ? t.awaySigningIn : t.awaySignIn, ButtonKind::Secondary, ImVec2(0, 0),
                       away.phase != Phase::Fetching)) {
                actions_.startRemoteLogin();
            }
            if (away.phase == Phase::SigningIn && !model.platform.embeddedSignIn) {
                // Without a sign-in window of our own (Linux) the user's browser
                // shows Sony's page, and the address it lands on comes back by hand. It carries the code that is traded for the sign-in.
                space(10.0f);
                textField(t.awayPasteLabel, awayPaste_, "https://remoteplay.dl.playstation.net/...", FieldState::Neutral,
                          t.awayPasteHint);
                if (protocol::psnCodeFromRedirect(awayPaste_)) {
                    actions_.submitAccountRedirect(awayPaste_);
                    awayPaste_.clear();
                }
            }
            space(6.0f);
            paragraph(TextStyle::Caption, onLinux ? t.awayKeptLinux : t.awayKept, p.textTertiary);
        }
        if (away.phase == Phase::Failed) {
            space(8.0f);
            paragraph(TextStyle::Caption, t.awayFailed, p.danger);
            if (!away.errorDetail.empty()) paragraph(TextStyle::Caption, away.errorDetail, p.textTertiary);
        }
    }

    sectionTitle(t.extraAddresses, !model.psnRemote.available);
    paragraph(TextStyle::Caption, t.extraAddressesHint, p.textSecondary);
    space(8.0f);
    for (std::size_t i = 0; i < config.manualHosts.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float rowHeight = px(36.0f);
        const ImVec2 size = measure(TextStyle::Body, config.manualHosts[i]);
        drawText(ImGui::GetWindowDrawList(), ImVec2(start.x, start.y + (rowHeight - size.y) * 0.5f), TextStyle::Body,
                 p.text, config.manualHosts[i]);
        alignRight(buttonSize(t.remove).x);
        const bool removed = button(t.remove, ButtonKind::Quiet);
        ImGui::PopID();
        if (removed) {
            config.manualHosts.erase(config.manualHosts.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    if (!config.manualHosts.empty()) space(6.0f);

    const bool addressTyped = !trim(newAddress_).empty();
    const bool addressValid = net::parseIpv4(trim(newAddress_)).has_value();
    const float addWidth = buttonSize(t.add).x;
    const bool enter = textField("##new-address", newAddress_, "192.168.1.20",
                                 addressTyped && !addressValid ? FieldState::Invalid : FieldState::Neutral, "",
                                 ImGuiInputTextFlags_EnterReturnsTrue,
                                 ImGui::GetContentRegionAvail().x - addWidth - px(8.0f));
    ImGui::SameLine();
    if (button(t.add, ButtonKind::Secondary, ImVec2(0, 0), addressValid) || (enter && addressValid)) {
        config.manualHosts.emplace_back(trim(newAddress_));
        newAddress_.clear();
    }
}

void UiManager::drawExtrasTab(const UiModel& model, AppConfig& config) {
    const Strings& t = *text_;
    const Palette& p = palette();

    if (model.discordAvailable) {
        sectionTitle(t.discordTitle, true);
        toggleRow(t.discordShow, &config.discord.enabled);
        paragraph(TextStyle::Caption, t.discordShowHint, p.textSecondary);
        space(6.0f);
        toggleRow(t.discordGame, &config.discord.showGame, config.discord.enabled);
        if (config.discord.enabled && config.discord.showGame) {
            space(8.0f);
            textField(t.discordGameName, config.discord.gameName, t.discordGameNamePlaceholder, FieldState::Neutral,
                      t.discordGameNameHint);
        }
    }

    sectionTitle(t.remoteTitle, !model.discordAvailable);
    paragraph(TextStyle::Caption, t.remoteHint, p.textSecondary);
    space(6.0f);
    toggleRow(t.remoteEnable, &config.remoteApi.enabled);
    if (config.remoteApi.enabled) {
        space(8.0f);
        const float half = ImGui::GetContentRegionAvail().x * 0.5f;
        ImGui::BeginGroup();
        label(TextStyle::Caption, t.remotePort, p.textSecondary);
        space(6.0f);
        // The port takes effect when the field loses focus. Applying every
        // keystroke would restart the listener on 9, 98, 987 on the way to 9876.
        if (!remotePortActive_) remotePortEdit_ = config.remoteApi.port;
        ImGui::SetNextItemWidth(px(120.0f));
        ImGui::InputInt("##port", &remotePortEdit_, 0, 0);
        remotePortActive_ = ImGui::IsItemActive();
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            config.remoteApi.port = static_cast<std::uint16_t>(std::clamp(remotePortEdit_, 1024, 65535));
        }
        ImGui::EndGroup();
        ImGui::SameLine(half);
        ImGui::BeginGroup();
        textField(t.remoteToken, config.remoteApi.token, "", FieldState::Neutral, "", ImGuiInputTextFlags_Password,
                  half - px(2.0f));
        ImGui::EndGroup();
        space(10.0f);
        if (model.remoteApiRunning) {
            const ImVec2 start = ImGui::GetCursorScreenPos();
            const float lineHeight = measure(TextStyle::Caption, "X").y;
            statusDot(ImGui::GetWindowDrawList(), ImVec2(start.x + px(5.0f), start.y + lineHeight * 0.5f + px(1.0f)),
                      p.ready, false);
            ImGui::Indent(px(18.0f));
            label(TextStyle::Caption, format(t.remoteRunning, {std::to_string(config.remoteApi.port)}), p.textSecondary);
            ImGui::Unindent(px(18.0f));
            space(4.0f);
        }
        if (edgeButton(t.remoteDocs, ButtonKind::Link)) actions_.openHelp("remote-control");
    }
}

} // namespace veloplay::ui
