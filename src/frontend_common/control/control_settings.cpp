// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "frontend_common/control/control_settings.h"
// Module-importing Eden headers after every standard header (NDK libc++ with modules).
#include "common/logging.h"

import common.settings;

namespace Control {

namespace {
bool Sensitive(const std::string& key) {
    std::string lower = key;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower.find("token") != std::string::npos || lower.find("password") != std::string::npos;
}

Json DescribeSetting(const std::string& scope, const std::string& key, const Settings::BasicSetting& setting) {
    const bool sensitive = Sensitive(key);
    const auto type = setting.TypeId();
    return Json{{"key", scope + "." + key},
                {"scope", scope},
                {"label", key},
                {"category", Settings::TranslateCategory(setting.GetCategory())},
                {"value", sensitive ? Json(nullptr) : Json(setting.ToString())},
                {"default", sensitive ? Json(nullptr) : Json(setting.DefaultToString())},
                {"redacted", sensitive},
                {"type", std::string(type.data(), type.size())},
                {"enum", setting.IsEnum()},
                {"canonical", sensitive ? Json(nullptr) : Json(setting.Canonicalize())},
                {"ranged", setting.Ranged()},
                {"minimum", setting.MinVal()},
                {"maximum", setting.MaxVal()},
                {"runtime_modifiable", setting.RuntimeModifiable()},
                {"using_global", setting.UsingGlobal()},
                {"switchable", setting.Switchable()},
                {"persistent", setting.Save()}};
}

Settings::BasicSetting* FindSetting(const std::string& key, std::string& local_key) {
    // Android has the core scope only; the desktop adds "ui" (UISettings) when it moves onto this code.
    static const std::string prefix = "core.";
    if (!key.starts_with(prefix)) {
        return nullptr;
    }
    local_key = key.substr(prefix.size());
    const auto found = Settings::values.linkage.by_key.find(local_key);
    return found == Settings::values.linkage.by_key.end() ? nullptr : found->second;
}

bool IntegerText(const std::string& text) {
    std::size_t i = text.starts_with("-") ? 1 : 0;
    return i < text.size() && std::all_of(text.begin() + static_cast<std::ptrdiff_t>(i), text.end(),
                                          [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool FloatingText(const std::string& text) {
    // ^-?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?$
    std::size_t i = text.starts_with("-") ? 1 : 0;
    std::size_t digits = 0;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) ++i, ++digits;
    if (i < text.size() && text[i] == '.') {
        ++i;
        while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) ++i, ++digits;
    }
    if (digits == 0) {
        return false;
    }
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
        std::size_t exponent = 0;
        while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) ++i, ++exponent;
        if (exponent == 0) {
            return false;
        }
    }
    return i == text.size();
}

bool ToDouble(const std::string& text, double& value) {
    char* end = nullptr;
    value = std::strtod(text.c_str(), &end);
    return end && *end == '\0' && !text.empty();
}

bool ToLong(const std::string& text, long long& value) {
    const auto [end, failure] = std::from_chars(text.data(), text.data() + text.size(), value);
    return failure == std::errc{} && end == text.data() + text.size();
}

// BasicSetting::LoadString intentionally falls back to defaults on malformed input.
// The control API must reject malformed/overflowing input instead of silently applying it.
bool SetValidated(Settings::BasicSetting& setting, const Json& value, std::string& error) {
    std::string text;
    if (setting.TypeId() == "string") {
        if (!value.is_string()) {
            error = "This setting requires a JSON string";
            return false;
        }
        // Eden disables RTTI. TypeId() and Ranged() identify the Setting specialization;
        // SetValue remains virtual for SwitchableSetting's effective storage.
        if (setting.Ranged()) {
            static_cast<Settings::Setting<std::string, true>&>(setting).SetValue(value.get<std::string>());
        } else {
            static_cast<Settings::Setting<std::string>&>(setting).SetValue(value.get<std::string>());
        }
        return true;
    }
    if (setting.TypeId() == "bool") {
        if (!value.is_boolean()) {
            error = "This setting requires a JSON boolean";
            return false;
        }
        text = value.get<bool>() ? "true" : "false";
    } else if (value.is_string()) {
        text = value.get<std::string>();
    } else if (value.is_number() && std::isfinite(value.get<double>())) {
        const double number = value.get<double>();
        if ((setting.IsIntegral() || setting.IsEnum()) &&
            (std::trunc(number) != number || std::abs(number) > 9007199254740991.0)) {
            error = "Integer values must be exact; send large integers as decimal strings";
            return false;
        }
        char buffer[40];
        std::snprintf(buffer, sizeof(buffer), "%.17g", number);
        text = buffer;
    } else {
        error = "Expected a finite number or decimal string";
        return false;
    }
    if (setting.TypeId() != "bool" && !(setting.IsFloatingPoint() ? FloatingText(text) : IntegerText(text))) {
        error = "Invalid numeric representation; enum settings use their numeric value";
        return false;
    }
    const std::string previous = setting.ToString();
    setting.LoadString(text);
    const auto actual = setting.ToString();
    bool matches = actual == text;
    if (setting.IsFloatingPoint()) {
        double requested{}, result{};
        matches = ToDouble(text, requested) && ToDouble(actual, result) && std::isfinite(requested) &&
                  std::isfinite(result) && std::abs(requested - result) <= 1e-6 * std::max(1.0, std::abs(requested));
    } else if (setting.TypeId() != "bool" && (setting.IsIntegral() || setting.IsEnum())) {
        long long requested{}, result{};
        matches = ToLong(text, requested) && ToLong(actual, result) && requested == result;
    }
    if (!matches) {
        setting.LoadString(previous);
        error = "Value is outside the setting's supported range";
    }
    return matches;
}
} // namespace

SettingsControl::SettingsControl(Frontend frontend_) : frontend{std::move(frontend_)} {}

Json SettingsControl::Handle(const std::string& method, const Json& params) {
    if (method == "settings.list") {
        Json settings = Json::array();
        for (const auto& [key, setting] : Settings::values.linkage.by_key) {
            settings.push_back(DescribeSetting("core", key, *setting));
        }
        return Success(Json{{"settings", std::move(settings)},
                            {"complex_options", "Use the app's settings screens for options not listed here"}});
    }
    if (method == "settings.get" || method == "settings.set") {
        const auto key = params.find("key");
        std::string local_key;
        Settings::BasicSetting* setting =
            key != params.end() && key->is_string() ? FindSetting(key->get<std::string>(), local_key) : nullptr;
        if (!setting) {
            return Error("unknown_setting", "Use a key from settings.list, including core. or ui. prefix");
        }
        if (method == "settings.set") {
            if (frontend.modal()) {
                return Error("modal_active", "Close or apply the open dialog before changing settings directly");
            }
            if (frontend.powered_on() && !setting->RuntimeModifiable()) {
                return Error("not_runtime_modifiable", "Stop emulation before changing this setting");
            }
            const auto value = params.find("value");
            if (value == params.end()) {
                return Error("invalid_params", "value is required");
            }
            if (local_key == "ldn_mitm" || local_key == "network_interface") {
                const bool valid_type = local_key == "ldn_mitm" ? value->is_boolean() : value->is_string();
                if (!valid_type) {
                    return Error("invalid_value", local_key == "ldn_mitm" ? "This setting requires a JSON boolean"
                                                                          : "This setting requires a JSON string");
                }
                const bool changed = local_key == "ldn_mitm"
                                         ? value->get<bool>() != Settings::values.ldn_mitm.GetValue()
                                         : value->get<std::string>() != Settings::values.network_interface.GetValue();
                if (changed && frontend.stop_ldn_listener) {
                    frontend.stop_ldn_listener();
                }
            }
            std::string error;
            if (!SetValidated(*setting, *value, error)) {
                return Error("invalid_value", error);
            }
            if (frontend.apply) {
                frontend.apply();
            }
            if (local_key == "log_filter") {
                Common::Log::Filter filter;
                filter.ParseFilterString(Settings::values.log_filter.GetValue());
                Common::Log::SetGlobalFilter(filter);
            }
            LOG_INFO(Frontend, "Control setting changed: core.{}", local_key);
        }
        return Success(DescribeSetting("core", local_key, *setting));
    }
    if (method == "settings.save") {
        if (frontend.modal()) {
            return Error("modal_active", "Close or apply the open configuration dialog first");
        }
        if (frontend.save) {
            frontend.save();
        }
        return Success();
    }
    if (method == "log.filter") {
        const auto value = params.find("filter");
        if (value == params.end() || !value->is_string() || value->get_ref<const std::string&>().empty() ||
            value->get_ref<const std::string&>().size() > 4096) {
            return Error("invalid_params", "filter must be a nonempty string of at most 4096 characters");
        }
        Common::Log::Filter filter;
        filter.ParseFilterString(value->get<std::string>());
        Common::Log::SetGlobalFilter(filter);
        return Success(Json{{"filter", *value}});
    }
    return Error("unknown_method", "Unknown settings method");
}

} // namespace Control
