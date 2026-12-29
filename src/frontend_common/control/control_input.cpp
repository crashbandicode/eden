// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A line-for-line port of the desktop's src/yuzu/control_input.cpp to the shared JSON (same names, ranges, texts,
// gates and replies), plus the chord: input.button {buttons:[..]} presses or releases several buttons in one call,
// under one lock, with one lease, and releases them in the same expiry pass.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>

#include "frontend_common/control/control_input.h"
#include "hid_core/frontend/emulated_controller.h"
#include "input_common/drivers/touch_screen.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"

import common.settings;
import common.types;

namespace Control {

namespace {
const std::array<const char*, 22> ButtonNames{"a",     "b",       "x",       "y",     "lstick",  "rstick",
                                              "l",     "r",       "zl",      "zr",    "plus",    "minus",
                                              "left",  "up",      "right",   "down",  "sl_left", "sr_left",
                                              "home",  "capture", "sl_right", "sr_right"};
constexpr std::size_t TouchBase = 0x10000;
constexpr s32 HidMax = 0x7fff;
constexpr int TriggerButtonBase = 32;
constexpr int TriggerAxisBase = 6;
constexpr int RingAxisX = 4;
constexpr float TriggerPress = 0.5f;

bool Number(const Json& value, double low, double high) {
    if (!value.is_number()) {
        return false;
    }
    const double number = value.get<double>();
    return std::isfinite(number) && number >= low && number <= high;
}
Json Default(const Json& object, const char* key, int value) {
    const auto it = object.find(key);
    return it != object.end() ? *it : Json(value);
}
std::string Text(const Json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
int ButtonIndex(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (name == "sl") name = "sl_left";
    if (name == "sr") name = "sr_left";
    for (std::size_t i = 0; i < ButtonNames.size(); ++i) {
        if (name == ButtonNames[i]) return static_cast<int>(i);
    }
    return -1;
}
PadIdentifier Identifier(std::size_t player) {
    return {.guid = Common::UUID{}, .port = player, .pad = 0};
}
bool Same(float left, float right) {
    return left == right;
}
bool NearStick(s32 got, float requested) {
    return std::abs(got - static_cast<s32>(requested * static_cast<float>(HidMax))) <= 2;
}
bool Near(float got, float requested) {
    return std::abs(got - requested) <= 0.02f;
}

std::string ButtonStyleGate(Core::HID::NpadStyleIndex style, int button) {
    using S = Core::HID::NpadStyleIndex;
    namespace B = Settings::NativeButton;
    if (button == B::Home || button == B::Screenshot) {
        return {};
    }
    if (style == S::GameCube && (button == B::ZL || button == B::ZR)) {
        return "gamecube_digital_trigger";
    }
    if (style == S::GameCube && button == B::L) {
        return "gamecube_l_overwritten";
    }
    const bool left_shoulder = button == B::SLLeft || button == B::SRLeft;
    const bool right_shoulder = button == B::SLRight || button == B::SRRight;
    if (left_shoulder && style != S::JoyconLeft && style != S::JoyconDual) {
        return "style_masked";
    }
    if (right_shoulder && style != S::JoyconRight && style != S::JoyconDual) {
        return "style_masked";
    }
    const bool right = button == B::A || button == B::B || button == B::X || button == B::Y ||
                       button == B::RStick || button == B::R || button == B::ZR || button == B::Plus;
    const bool left = button == B::DLeft || button == B::DUp || button == B::DRight || button == B::DDown ||
                      button == B::LStick || button == B::L || button == B::ZL || button == B::Minus;
    if (style == S::JoyconLeft && right) {
        return "style_masked";
    }
    if (style == S::JoyconRight && left) {
        return "style_masked";
    }
    return {};
}

bool MotionPublished(Core::HID::NpadStyleIndex style, int sensor) {
    using S = Core::HID::NpadStyleIndex;
    switch (style) {
    case S::Fullkey:
    case S::Handheld:
    case S::JoyconLeft:
    case S::Pokeball:
        return sensor == 0;
    case S::JoyconRight:
        return sensor == 1;
    case S::JoyconDual:
        return sensor == 0 || sensor == 1;
    default:
        return false;
    }
}

bool ButtonFrontend(const Core::HID::EmulatedController* controller, int button, bool pressed) {
    namespace B = Settings::NativeButton;
    if (button == B::Home) {
        return static_cast<bool>(controller->GetHomeButtons().home) == pressed;
    }
    if (button == B::Screenshot) {
        return static_cast<bool>(controller->GetCaptureButtons().capture) == pressed;
    }
    const auto state = controller->GetNpadButtons();
    bool got = false;
    switch (button) {
    case B::A: got = static_cast<bool>(state.a); break;
    case B::B: got = static_cast<bool>(state.b); break;
    case B::X: got = static_cast<bool>(state.x); break;
    case B::Y: got = static_cast<bool>(state.y); break;
    case B::LStick: got = static_cast<bool>(state.stick_l); break;
    case B::RStick: got = static_cast<bool>(state.stick_r); break;
    case B::L: got = static_cast<bool>(state.l); break;
    case B::R: got = static_cast<bool>(state.r); break;
    case B::ZL: got = static_cast<bool>(state.zl); break;
    case B::ZR: got = static_cast<bool>(state.zr); break;
    case B::Plus: got = static_cast<bool>(state.plus); break;
    case B::Minus: got = static_cast<bool>(state.minus); break;
    case B::DLeft: got = static_cast<bool>(state.left); break;
    case B::DUp: got = static_cast<bool>(state.up); break;
    case B::DRight: got = static_cast<bool>(state.right); break;
    case B::DDown: got = static_cast<bool>(state.down); break;
    case B::SLLeft: got = static_cast<bool>(state.left_sl); break;
    case B::SRLeft: got = static_cast<bool>(state.left_sr); break;
    case B::SLRight: got = static_cast<bool>(state.right_sl); break;
    case B::SRRight: got = static_cast<bool>(state.right_sr); break;
    default: break;
    }
    return got == pressed;
}

std::string GateDetail(const std::string& gate, int button, std::size_t player) {
    if (gate == "gamecube_digital_trigger") {
        return "Digital ZL and ZR do not reach a GameCube pad. Use input.trigger.";
    }
    if (gate == "gamecube_l_overwritten") {
        return "GameCube publishing replaces L with the analog trigger digital bit.";
    }
    if (gate == "style_masked") {
        return "This controller style does not publish that button or stick.";
    }
    if (gate == "style_sensor") {
        return "This controller style does not publish that motion sensor.";
    }
    if (gate == "motion_disabled") {
        return "Settings motion_enabled is false.";
    }
    if (gate == "not_gamecube") {
        return "Analog triggers are published only while the style is GameCube.";
    }
    if (gate == "ring_reads_player1") {
        return "The Ring-Con HID bus reads player 1 only.";
    }
    if (gate == "hid_unavailable") {
        return "The HID core is not available, so guest delivery cannot be judged.";
    }
    if (gate == "configuring") {
        return "The controller is configuring and suppresses published state.";
    }
    if (gate == "not_connected") {
        return "The emulated controller is not connected, so the pad poll skips it.";
    }
    if (gate == "style_none") {
        return "The controller style is none, so the pad poll skips it.";
    }
    if (gate == "system_button_player1") {
        if (player == 8) {
            return "Capture and home HID services read player 1. The applet poller also ORs handheld, which still "
                   "does not update those services.";
        }
        return "Capture and home HID services read player 1 only.";
    }
    if (gate == "frontend_unchanged") {
        if (button == Settings::NativeButton::Home || button == Settings::NativeButton::Screenshot) {
            return "Home and capture are stored only when system buttons are enabled and the virtual device is "
                   "loaded.";
        }
        return "The emulated controller did not take this sample. A centered stick or resting trigger will not "
               "steal another device, and virtual devices apply only after input is loaded.";
    }
    if (gate == "touch_unreadable") {
        return "Touch slots are internal. The engine drops a 17th finger with no status.";
    }
    return {};
}

Json Finish(bool accepted, bool observed, bool frontend, const std::string& gate, const std::vector<std::string>& unconfirmed,
            const std::string& detail, Json extra = Json::object()) {
    Json result = std::move(extra);
    result["accepted"] = accepted;
    result["observed"] = observed;
    result["frontend"] = frontend;
    result["gated"] = !gate.empty();
    result["gate"] = gate.empty() ? std::string{"none"} : gate;
    result["guest_delivery"] = "not_claimed";
    result["unconfirmed"] = unconfirmed;
    if (!detail.empty()) {
        result["detail"] = detail;
    }
    return Success(std::move(result));
}

std::string ConnectionGate(const Core::HID::EmulatedController* controller) {
    if (controller == nullptr) {
        return "hid_unavailable";
    }
    if (controller->IsConfiguring()) {
        return "configuring";
    }
    if (!controller->IsConnected()) {
        return "not_connected";
    }
    if (controller->GetNpadStyleIndex() == Core::HID::NpadStyleIndex::None) {
        return "style_none";
    }
    return {};
}

/// One button's reading after a press or release (the desktop's input.button body after the engine call).
struct ButtonReading {
    bool observed = false;
    bool frontend = false;
    std::string gate;
    std::vector<std::string> unconfirmed;
    Json extra = Json::object();
};

ButtonReading ReadButton(InputCommon::VirtualGamepad* gamepad, const Core::HID::EmulatedController* controller,
                         std::size_t player, int button, bool pressed) {
    ButtonReading reading;
    reading.observed = gamepad->GetButton(Identifier(player), button) == pressed;
    reading.unconfirmed = {"hid_poll", "enable_pad_input", "npad_active"};
    if (button == Settings::NativeButton::Home || button == Settings::NativeButton::Screenshot) {
        reading.unconfirmed = {"hid_poll", "system_button_service"};
        if (controller == nullptr) {
            reading.gate = "hid_unavailable";
        } else if (controller->IsConfiguring()) {
            reading.gate = "configuring";
        } else {
            reading.frontend = ButtonFrontend(controller, button, pressed);
            if (player != 0) {
                reading.gate = "system_button_player1";
            } else if (!reading.frontend) {
                reading.gate = "frontend_unchanged";
            }
        }
    } else {
        reading.gate = ConnectionGate(controller);
        if (reading.gate.empty()) {
            reading.frontend = ButtonFrontend(controller, button, pressed);
            reading.gate = ButtonStyleGate(controller->GetNpadStyleIndex(), button);
            if (reading.gate.empty() && !reading.frontend) {
                reading.gate = "frontend_unchanged";
            }
        }
    }
    if (controller && controller->GetNpadStyleIndex() == Core::HID::NpadStyleIndex::GameCube &&
        button == Settings::NativeButton::R) {
        reading.extra["guest_button"] = "zr";
    }
    return reading;
}
} // namespace

Input::Input(InputCommon::InputSubsystem& subsystem_, ControllerFor controller_for_, MotionEnabled motion_enabled_)
    : subsystem{subsystem_}, controller_for{std::move(controller_for_)}, motion_enabled{std::move(motion_enabled_)},
      started{Clock::now()} {}

Input::~Input() {
    Reset();
}

long long Input::NowMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
}

void Input::Reset() {
    std::scoped_lock lock{mutex};
    ResetLocked();
}

void Input::ResetLocked() {
    const auto release = [](auto& expiry) {
        if (expiry) expiry = 1;
    };
    for (auto& player : buttons) std::for_each(player.begin(), player.end(), release);
    for (auto& player : sticks) std::for_each(player.begin(), player.end(), release);
    for (auto& player : motions) std::for_each(player.begin(), player.end(), release);
    for (auto& player : triggers) std::for_each(player.begin(), player.end(), release);
    std::for_each(rings.begin(), rings.end(), release);
    std::for_each(touches.begin(), touches.end(), release);
    ExpireLocked();
}

void Input::ResetPlayer(int player) {
    std::scoped_lock lock{mutex};
    if (player < 0 || player >= static_cast<int>(buttons.size())) return;
    const auto index = static_cast<std::size_t>(player);
    for (auto& expiry : buttons[index]) if (expiry) expiry = 1;
    for (auto& expiry : sticks[index]) if (expiry) expiry = 1;
    for (auto& expiry : motions[index]) if (expiry) expiry = 1;
    for (auto& expiry : triggers[index]) if (expiry) expiry = 1;
    if (rings[index]) rings[index] = 1;
    ExpireLocked();
}

void Input::Expire() {
    std::scoped_lock lock{mutex};
    ExpireLocked();
}

void Input::ExpireLocked() {
    const auto now = std::max<long long>(1, NowMs());
    auto* gamepad = subsystem.GetVirtualGamepad();
    if (gamepad == nullptr || subsystem.GetTouchScreen() == nullptr) {
        return; // input not initialized yet: nothing was injected
    }
    for (std::size_t player = 0; player < buttons.size(); ++player) {
        for (std::size_t button = 0; button < buttons[player].size(); ++button) {
            if (buttons[player][button] && buttons[player][button] <= now) {
                gamepad->SetButtonState(player, static_cast<int>(button), false);
                buttons[player][button] = 0;
            }
        }
        for (std::size_t stick = 0; stick < sticks[player].size(); ++stick) {
            if (sticks[player][stick] && sticks[player][stick] <= now) {
                gamepad->SetStickPosition(player, static_cast<int>(stick), 0.0f, 0.0f);
                sticks[player][stick] = 0;
            }
        }
        for (std::size_t sensor = 0; sensor < motions[player].size(); ++sensor) {
            if (motions[player][sensor] && motions[player][sensor] <= now) {
                gamepad->SetMotionSensor(player, static_cast<int>(sensor), 10000, 0, 0, 0, 0, 0, -1);
                motions[player][sensor] = 0;
            }
        }
        for (std::size_t trigger = 0; trigger < triggers[player].size(); ++trigger) {
            if (triggers[player][trigger] && triggers[player][trigger] <= now) {
                gamepad->SetTriggerAxis(player, static_cast<int>(trigger), 0.0f);
                triggers[player][trigger] = 0;
            }
        }
        if (rings[player] && rings[player] <= now) {
            gamepad->SetRingAxis(player, 0.0f);
            rings[player] = 0;
        }
    }
    for (std::size_t finger = 0; finger < touches.size(); ++finger) {
        if (touches[finger] && touches[finger] <= now) {
            subsystem.GetTouchScreen()->TouchReleased(TouchBase + finger);
            touches[finger] = 0;
        }
    }
}

Json Input::Button(std::size_t player, long long deadline, const Json& params) {
    const auto state = Text(params, "state");
    const auto duration = Default(params, "duration_ms", 100);
    std::vector<int> pressed_buttons;
    const bool chord = params.contains("buttons");
    if (chord) {
        const auto& list = params.at("buttons");
        bool valid = !params.contains("button") && list.is_array() && !list.empty() &&
                     list.size() <= ButtonNames.size();
        for (const auto& entry : valid ? list : Json::array()) {
            const int index = entry.is_string() ? ButtonIndex(entry.get<std::string>()) : -1;
            if (index < 0 || std::find(pressed_buttons.begin(), pressed_buttons.end(), index) != pressed_buttons.end()) {
                valid = false;
                break;
            }
            pressed_buttons.push_back(index);
        }
        if (!valid) {
            return Error("invalid_params", "buttons must be a nonempty list of distinct buttons from input.schema, "
                                           "without button");
        }
    } else {
        pressed_buttons.push_back(ButtonIndex(Text(params, "button")));
    }
    if (pressed_buttons.front() < 0 || (state != "press" && state != "release" && state != "tap") ||
        !Integer(duration, 1, 10000)) {
        return Error("invalid_params", "Use a button from input.schema, state press/release/tap, duration_ms 1..10000");
    }
    const bool pressed = state != "release";
    const long long expiry = state == "release" ? 0 : state == "tap" ? NowMs() + duration.get<long long>() : deadline;
    auto* gamepad = subsystem.GetVirtualGamepad();
    // All engine calls first, then every reading: the chord's buttons change together.
    for (const int button : pressed_buttons) {
        gamepad->SetButtonState(player, button, pressed);
        buttons[player][static_cast<std::size_t>(button)] = expiry;
    }
    const auto* controller = controller_for(player);
    if (!chord) {
        const int button = pressed_buttons.front();
        auto reading = ReadButton(gamepad, controller, player, button, pressed);
        return Finish(true, reading.observed, reading.frontend, reading.gate, reading.unconfirmed,
                      GateDetail(reading.gate, button, player), std::move(reading.extra));
    }
    Json each = Json::array();
    bool observed = true;
    bool frontend = true;
    std::vector<std::string> gates;
    std::vector<std::string> unconfirmed;
    for (const int button : pressed_buttons) {
        auto reading = ReadButton(gamepad, controller, player, button, pressed);
        observed = observed && reading.observed;
        frontend = frontend && reading.frontend;
        if (!reading.gate.empty() && std::find(gates.begin(), gates.end(), reading.gate) == gates.end()) {
            gates.push_back(reading.gate);
        }
        for (auto& flag : reading.unconfirmed) {
            if (std::find(unconfirmed.begin(), unconfirmed.end(), flag) == unconfirmed.end()) {
                unconfirmed.push_back(flag);
            }
        }
        Json item{{"button", ButtonNames[static_cast<std::size_t>(button)]},
                  {"observed", reading.observed},
                  {"frontend", reading.frontend},
                  {"gate", reading.gate.empty() ? std::string{"none"} : reading.gate}};
        item.update(reading.extra);
        each.push_back(std::move(item));
    }
    std::string gate;
    for (const auto& name : gates) {
        gate += (gate.empty() ? "" : ",") + name;
    }
    return Finish(true, observed, frontend, gate, unconfirmed,
                  gates.empty() ? std::string{} : GateDetail(gates.front(), pressed_buttons.front(), player),
                  Json{{"buttons", std::move(each)}});
}

Json Input::Handle(const std::string& method, const Json& params) {
    std::scoped_lock lock{mutex};
    if (method == "input.schema") {
        return Success(Json{
            {"methods", Json::array({"input.schema", "input.reset", "input.state", "input.button", "input.stick",
                                     "input.motion", "input.trigger", "input.ring", "input.touch"})},
            {"buttons", ButtonNames},
            {"players", "0..7 player 1..8, 8 handheld, 9 other"},
            {"button", "{player:0,button:a,state:press|release|tap,duration_ms:100,lease_ms:1000}"},
            {"chord", "{player:0,buttons:[l,r],state:press|release|tap,duration_ms:100,lease_ms:1000}; input.button "
                      "with buttons in place of button: every button changes in one call under one lease and is "
                      "released in the same expiry pass; result.buttons has each one's reading"},
            {"stick", "{player:0,stick:left|right,x:-1..1,y:-1..1,lease_ms:1000}; positive Y is up"},
            {"motion", "{player:0,sensor:left|right|both,gyro:[x,y,z],accel:[x,y,z],delta_us:10000,lease_ms:1000}; "
                       "default sensor both writes one sample to each IMU. gyro radians/s, accel G, dt "
                       "microseconds. Player 8 sensor left is also the console IMU."},
            {"trigger", "{player:0,trigger:left|right,value:0..1,lease_ms:1000}; GameCube analog. Values at or "
                        "above 0.5 also press the digital bit. Digital zl/zr do not drive GameCube triggers."},
            {"ring", "{player:0,value:-1..1,lease_ms:1000}; normalized flex. The guest Ring-Con bus reads player 1 "
                     "only."},
            {"touch", "{finger:0..15,state:press|move|release,x:0..1,y:0..1,lease_ms:1000}; top-left origin"},
            {"status", "accepted means the engine call returned. observed means engine readback matches. frontend "
                       "means the emulated controller matches. gated and gate name a known reason the guest will "
                       "not publish. guest_delivery is always not_claimed because the HID poll happens later. "
                       "unconfirmed lists guest flags this call cannot see."},
            {"lease", "Every held input expires after lease_ms (1..10000, default 1000). Renew that input to hold it "
                      "longer. Tap duration_ms 1..10000. Expiry is serviced every 20 ms on the GUI thread; external "
                      "watchdog covers a GUI hang."}});
    }
    if (subsystem.GetVirtualGamepad() == nullptr || subsystem.GetTouchScreen() == nullptr) {
        return Error("not_ready", "The input subsystem is not initialized yet");
    }
    if (method == "input.reset") {
        ResetLocked();
        bool observed = true;
        const auto clear = [&observed](const auto& expiry) { observed = observed && expiry == 0; };
        for (const auto& player : buttons) std::for_each(player.begin(), player.end(), clear);
        for (const auto& player : sticks) std::for_each(player.begin(), player.end(), clear);
        for (const auto& player : motions) std::for_each(player.begin(), player.end(), clear);
        for (const auto& player : triggers) std::for_each(player.begin(), player.end(), clear);
        std::for_each(rings.begin(), rings.end(), clear);
        std::for_each(touches.begin(), touches.end(), clear);
        return Finish(true, observed, false, {}, {"hid_poll"},
                      "Active leases were released to neutral. Controls this session was not holding are left "
                      "unchanged.");
    }
    if (method == "input.state") {
        ExpireLocked();
        Json players = Json::array();
        for (std::size_t player = 0; player < buttons.size(); ++player) {
            Json pressed = Json::array();
            for (std::size_t button = 0; button < buttons[player].size(); ++button) {
                if (buttons[player][button]) pressed.push_back(ButtonNames[button]);
            }
            players.push_back(Json{{"player", static_cast<int>(player)},
                                   {"pressed", std::move(pressed)},
                                   {"left_stick_active", sticks[player][0] != 0},
                                   {"right_stick_active", sticks[player][1] != 0},
                                   {"motion_active", motions[player][0] != 0 || motions[player][1] != 0},
                                   {"motion_left_active", motions[player][0] != 0},
                                   {"motion_right_active", motions[player][1] != 0},
                                   {"trigger_left_active", triggers[player][0] != 0},
                                   {"trigger_right_active", triggers[player][1] != 0},
                                   {"ring_active", rings[player] != 0}});
        }
        Json fingers = Json::array();
        for (std::size_t finger = 0; finger < touches.size(); ++finger) {
            if (touches[finger]) fingers.push_back(static_cast<int>(finger));
        }
        return Success(Json{{"injected", std::move(players)},
                            {"touches", std::move(fingers)},
                            {"bookkeeping_only", true},
                            {"guest_delivery", "not_claimed"}});
    }
    const auto player_value = Default(params, "player", 0);
    const auto lease = Default(params, "lease_ms", 1000);
    if (!Integer(player_value, 0, 9) || !Integer(lease, 1, 10000)) {
        return Error("invalid_params", "player must be an integer 0..9 and lease_ms 1..10000");
    }
    const auto player = static_cast<std::size_t>(player_value.get<double>());
    const auto deadline = NowMs() + static_cast<long long>(lease.get<double>());
    auto* gamepad = subsystem.GetVirtualGamepad();
    const auto id = Identifier(player);
    if (method == "input.button") {
        return Button(player, deadline, params);
    }
    if (method == "input.stick") {
        const auto stick = Text(params, "stick");
        if ((stick != "left" && stick != "right") || !Number(params.value("x", Json()), -1, 1) ||
            !Number(params.value("y", Json()), -1, 1)) {
            return Error("invalid_params", "stick must be left/right and x/y finite numbers in [-1,1]");
        }
        const int index = stick == "left" ? 0 : 1;
        const float x = params.at("x").get<float>();
        const float y = params.at("y").get<float>();
        gamepad->SetStickPosition(player, index, x, y);
        sticks[player][static_cast<std::size_t>(index)] = deadline;
        const bool observed = Same(gamepad->GetAxis(id, index * 2), x) && Same(gamepad->GetAxis(id, index * 2 + 1), y);
        const auto* controller = controller_for(player);
        std::string gate = ConnectionGate(controller);
        bool frontend = false;
        if (gate.empty()) {
            const auto sticks_now = controller->GetSticks();
            const auto& side = index == 0 ? sticks_now.left : sticks_now.right;
            frontend = NearStick(side.x, x) && NearStick(side.y, y);
            const auto style = controller->GetNpadStyleIndex();
            if ((style == Core::HID::NpadStyleIndex::JoyconLeft && index == 1) ||
                (style == Core::HID::NpadStyleIndex::JoyconRight && index == 0)) {
                gate = "style_masked";
            } else if (!frontend) {
                gate = "frontend_unchanged";
            }
        }
        return Finish(true, observed, frontend, gate, {"hid_poll", "enable_pad_input", "npad_active"},
                      GateDetail(gate, -1, player));
    }
    if (method == "input.motion") {
        const auto gyro = params.value("gyro", Json::array());
        const auto accel = params.value("accel", Json::array());
        const auto delta = Default(params, "delta_us", 10000);
        std::string sensor_name = "both";
        if (params.contains("sensor")) {
            sensor_name = Text(params, "sensor");
        }
        if (!gyro.is_array() || !accel.is_array() || gyro.size() != 3 || accel.size() != 3 ||
            !Integer(delta, 1, 100000) || (sensor_name != "left" && sensor_name != "right" && sensor_name != "both")) {
            return Error("invalid_params", "gyro/accel need three components, delta_us must be 1..100000, sensor is "
                                           "left, right, or both");
        }
        for (std::size_t axis = 0; axis < 3; ++axis) {
            if (!Number(gyro[axis], -5, 5) || !Number(accel[axis], -7, 7)) {
                return Error("invalid_params", "gyro range is +/-5 radians/s; accel range is +/-7 G");
            }
        }
        const float values[6] = {gyro[0].get<float>(),  gyro[1].get<float>(),  gyro[2].get<float>(),
                                 accel[0].get<float>(), accel[1].get<float>(), accel[2].get<float>()};
        const auto delta_us = static_cast<u64>(delta.get<double>());
        const int first = sensor_name == "right" ? 1 : 0;
        const int last = sensor_name == "left" ? 0 : 1;
        if (sensor_name == "both") {
            gamepad->SetMotionState(player, delta_us, values[0], values[1], values[2], values[3], values[4],
                                    values[5]);
        }
        const auto* controller = controller_for(player);
        const bool enabled = motion_enabled();
        Json sensors = Json::array();
        std::vector<std::string> gates;
        bool observed_all = true;
        bool frontend_all = true;
        bool console = false;
        for (int sensor = first; sensor <= last; ++sensor) {
            if (sensor_name != "both") {
                gamepad->SetMotionSensor(player, sensor, delta_us, values[0], values[1], values[2], values[3],
                                         values[4], values[5]);
            }
            motions[player][static_cast<std::size_t>(sensor)] = deadline;
            const auto motion = gamepad->GetMotion(id, sensor);
            const bool observed = Same(motion.gyro_x, values[0]) && Same(motion.gyro_y, values[1]) &&
                                  Same(motion.gyro_z, values[2]) && Same(motion.accel_x, values[3]) &&
                                  Same(motion.accel_y, values[4]) && Same(motion.accel_z, values[5]);
            std::string gate = ConnectionGate(controller);
            // Configuring does not suppress GetMotions. Keep the connection and style gates.
            if (gate == "configuring") {
                gate.clear();
                if (controller && !controller->IsConnected()) {
                    gate = "not_connected";
                } else if (controller && controller->GetNpadStyleIndex() == Core::HID::NpadStyleIndex::None) {
                    gate = "style_none";
                }
            }
            bool frontend = false;
            if (controller && gate != "hid_unavailable") {
                const auto sample = controller->GetMotions()[static_cast<std::size_t>(sensor)];
                frontend = Near(sample.gyro[0], values[0]) && Near(sample.gyro[1], values[1]) &&
                           Near(sample.gyro[2], values[2]) && Near(sample.accel[0], values[3]) &&
                           Near(sample.accel[1], values[4]) && Near(sample.accel[2], values[5]);
            }
            if (gate.empty() && !enabled) {
                gate = "motion_disabled";
            } else if (gate.empty() && controller && !MotionPublished(controller->GetNpadStyleIndex(), sensor)) {
                gate = "style_sensor";
            } else if (gate.empty() && !frontend) {
                gate = "frontend_unchanged";
            }
            if (!gate.empty() && std::find(gates.begin(), gates.end(), gate) == gates.end()) {
                gates.push_back(gate);
            }
            observed_all = observed_all && observed;
            frontend_all = frontend_all && frontend;
            const bool aliases_console = player == 8 && sensor == 0;
            console = console || aliases_console;
            sensors.push_back(Json{{"sensor", sensor == 0 ? "left" : "right"},
                                   {"observed", observed},
                                   {"frontend", frontend},
                                   {"gate", gate.empty() ? std::string{"none"} : gate},
                                   {"console_imu", aliases_console}});
        }
        std::string detail;
        if (console) {
            detail = "Player 8 sensor left is also the console IMU.";
        }
        if (!gates.empty()) {
            const auto gate_detail = GateDetail(gates.front(), -1, player);
            if (!gate_detail.empty()) {
                detail += (detail.empty() ? "" : " ") + gate_detail;
            }
        }
        std::string joined;
        for (const auto& name : gates) {
            joined += (joined.empty() ? "" : ",") + name;
        }
        return Finish(true, observed_all, frontend_all, joined,
                      {"hid_poll", "enable_six_axis_sensor", "sixaxis_sensor_enabled"}, detail,
                      Json{{"sensors", std::move(sensors)}, {"console_imu", console}});
    }
    if (method == "input.trigger") {
        const auto trigger_name = Text(params, "trigger");
        if ((trigger_name != "left" && trigger_name != "right") || !Number(params.value("value", Json()), 0, 1)) {
            return Error("invalid_params", "trigger must be left/right and value a finite number in [0,1]");
        }
        const int index = trigger_name == "left" ? 0 : 1;
        const float value = params.at("value").get<float>();
        gamepad->SetTriggerAxis(player, index, value);
        triggers[player][static_cast<std::size_t>(index)] = value > 0.0f ? deadline : 0;
        const bool digital = value >= TriggerPress;
        const bool observed = Same(gamepad->GetAxis(id, TriggerAxisBase + index), value) &&
                              gamepad->GetButton(id, TriggerButtonBase + index) == digital;
        const auto* controller = controller_for(player);
        std::string gate = ConnectionGate(controller);
        bool frontend = false;
        if (gate.empty() && controller->GetNpadStyleIndex() != Core::HID::NpadStyleIndex::GameCube) {
            gate = "not_gamecube";
        } else if (gate.empty()) {
            const auto triggers_now = controller->GetTriggers();
            const s32 got = index == 0 ? triggers_now.left : triggers_now.right;
            const auto npad_buttons = controller->GetNpadButtons();
            const bool bit = index == 0 ? static_cast<bool>(npad_buttons.zl) : static_cast<bool>(npad_buttons.zr);
            frontend = NearStick(got, value) && bit == digital;
            if (!frontend) {
                gate = "frontend_unchanged";
            }
        }
        return Finish(true, observed, frontend, gate, {"hid_poll", "enable_pad_input", "npad_active"},
                      GateDetail(gate, -1, player));
    }
    if (method == "input.ring") {
        if (!Number(params.value("value", Json()), -1, 1)) {
            return Error("invalid_params", "value must be a finite number in [-1,1]");
        }
        const float value = params.at("value").get<float>();
        gamepad->SetRingAxis(player, value);
        rings[player] = value != 0.0f ? deadline : 0;
        const bool observed = Same(gamepad->GetAxis(id, RingAxisX), value) && Same(gamepad->GetAxis(id, RingAxisX + 1), 0.0f);
        const auto* controller = controller_for(player);
        std::string gate;
        bool frontend = false;
        if (controller == nullptr) {
            gate = "hid_unavailable";
        } else if (controller->IsConfiguring()) {
            gate = "configuring";
        } else {
            frontend = Near(controller->GetRingSensorForce().force, value);
            if (player != 0) {
                gate = "ring_reads_player1";
            } else if (!frontend) {
                gate = "frontend_unchanged";
            }
        }
        return Finish(true, observed, frontend, gate, {"hid_poll", "ring_device_enabled"}, GateDetail(gate, -1, player));
    }
    if (method == "input.touch") {
        const auto finger_value = params.value("finger", Json());
        const auto state = Text(params, "state");
        if (!Integer(finger_value, 0, 15) || (state != "press" && state != "move" && state != "release")) {
            return Error("invalid_params", "finger must be 0..15 and state press/move/release");
        }
        const auto finger = static_cast<std::size_t>(finger_value.get<double>());
        if (state == "release") {
            subsystem.GetTouchScreen()->TouchReleased(TouchBase + finger);
            touches[finger] = 0;
        } else {
            if (!Number(params.value("x", Json()), 0, 1) || !Number(params.value("y", Json()), 0, 1)) {
                return Error("invalid_params", "x/y must be finite normalized coordinates in [0,1]");
            }
            subsystem.GetTouchScreen()->TouchMoved(params.at("x").get<float>(), params.at("y").get<float>(),
                                                   TouchBase + finger);
            touches[finger] = deadline;
        }
        return Finish(true, false, false, {}, {"hid_poll", "touch_finger_unreadable", "seventeenth_finger_dropped_silently"},
                      GateDetail("touch_unreadable", -1, player));
    }
    return Error("unknown_method", "Unknown input method; inspect input.schema");
}

} // namespace Control
