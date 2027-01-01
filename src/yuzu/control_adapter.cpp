// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <QApplication>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QTimer>

#include "common/logging.h"
#include "core/core.h"
#include "core/debugger/guest_tracepoint.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/ldn/ldn_mitm_runtime.h"
#include "core/perf_stats.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/render/emu_thread.h"
#include "yuzu/control_adapter.h"
#include "yuzu/gif_recorder.h"
#include "yuzu/recording_request.h"
#include "yuzu/macro_recorder.h"
#include "yuzu/control_input.h"
#include "yuzu/control_server.h"
#include "yuzu/control_tracepoint.h"
#include "yuzu/control_trace.h"
#include "yuzu/main_window.h"
#include "yuzu/multiplayer/p2p_room.h"
#include "yuzu/multiplayer/state.h"
#include "yuzu/bootmanager.h"
#include "frontend_common/shader_files.h"
#include "video_core/renderer_vulkan/translated_shader_counts.h"
#include "video_core/shader_notify.h"

import common.scm;
import common.settings;

namespace {
using CS = ControlServer;

bool Sensitive(const QString& key) {
    return key.contains(QStringLiteral("token"), Qt::CaseInsensitive) ||
           key.contains(QStringLiteral("password"), Qt::CaseInsensitive);
}

QJsonObject DescribeSetting(const QString& scope, const std::string& key,
                            const Settings::BasicSetting& setting) {
    const auto label = QString::fromStdString(key);
    const bool sensitive = Sensitive(label);
    return {{QStringLiteral("key"), QString{scope + QLatin1Char('.') + label}},
            {QStringLiteral("scope"), scope},
            {QStringLiteral("label"), label},
            {QStringLiteral("category"), QString::fromUtf8(Settings::TranslateCategory(setting.GetCategory()))},
            {QStringLiteral("value"), sensitive ? QJsonValue{} : QJsonValue{QString::fromStdString(setting.ToString())}},
            {QStringLiteral("default"), sensitive ? QJsonValue{} : QJsonValue{QString::fromStdString(setting.DefaultToString())}},
            {QStringLiteral("redacted"), sensitive},
            {QStringLiteral("type"), QString::fromUtf8(setting.TypeId().data(), static_cast<int>(setting.TypeId().size()))},
            {QStringLiteral("enum"), setting.IsEnum()},
            {QStringLiteral("canonical"), sensitive ? QJsonValue{} : QJsonValue{QString::fromStdString(setting.Canonicalize())}},
            {QStringLiteral("ranged"), setting.Ranged()},
            {QStringLiteral("minimum"), QString::fromStdString(setting.MinVal())},
            {QStringLiteral("maximum"), QString::fromStdString(setting.MaxVal())},
            {QStringLiteral("runtime_modifiable"), setting.RuntimeModifiable()},
            {QStringLiteral("using_global"), setting.UsingGlobal()},
            {QStringLiteral("switchable"), setting.Switchable()},
            {QStringLiteral("persistent"), setting.Save()}};
}

struct SettingRef {
    QString scope;
    std::string key;
    Settings::BasicSetting* setting{};
};

SettingRef FindSetting(const QString& key) {
    for (auto [scope, linkage] : {
             std::pair{QStringLiteral("core"), &Settings::values.linkage},
             std::pair{QStringLiteral("ui"), &UISettings::values.linkage}}) {
        const auto prefix = scope + QLatin1Char('.');
        if (!key.startsWith(prefix)) {
            continue;
        }
        const auto local_key = key.mid(prefix.size()).toStdString();
        const auto found = linkage->by_key.find(local_key);
        if (found != linkage->by_key.end()) {
            return {scope, local_key, found->second};
        }
    }
    return {};
}

// BasicSetting::LoadString intentionally falls back to defaults on malformed input.
// The control API must reject malformed/overflowing input instead of silently applying it.
bool SetValidated(Settings::BasicSetting& setting, const QJsonValue& value, QString& error) {
    QString text;
    if (setting.TypeId() == "string") {
        if (!value.isString()) {
            error = QStringLiteral("This setting requires a JSON string");
            return false;
        }
        // Eden disables RTTI. TypeId() and Ranged() identify the Setting specialization;
        // SetValue remains virtual for SwitchableSetting's effective storage.
        if (setting.Ranged()) {
            static_cast<Settings::Setting<std::string, true>&>(setting).SetValue(value.toString().toStdString());
        } else {
            static_cast<Settings::Setting<std::string>&>(setting).SetValue(value.toString().toStdString());
        }
        return true;
    }
    if (setting.TypeId() == "bool") {
        if (!value.isBool()) {
            error = QStringLiteral("This setting requires a JSON boolean");
            return false;
        }
        text = value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    } else if (value.isString()) {
        text = value.toString();
    } else if (value.isDouble() && std::isfinite(value.toDouble())) {
        if ((setting.IsIntegral() || setting.IsEnum()) &&
            (std::trunc(value.toDouble()) != value.toDouble() || std::abs(value.toDouble()) > 9007199254740991.0)) {
            error = QStringLiteral("Integer values must be exact; send large integers as decimal strings");
            return false;
        }
        text = QString::number(value.toDouble(), 'g', 17);
    } else {
        error = QStringLiteral("Expected a finite number or decimal string");
        return false;
    }
    static const QRegularExpression integer{QStringLiteral("^-?[0-9]+$")};
    static const QRegularExpression floating{QStringLiteral("^-?(?:[0-9]+(?:\\.[0-9]*)?|\\.[0-9]+)(?:[eE][+-]?[0-9]+)?$")};
    if (setting.TypeId() != "bool" &&
        !(setting.IsFloatingPoint() ? floating : integer).match(text).hasMatch()) {
        error = QStringLiteral("Invalid numeric representation; enum settings use their numeric value");
        return false;
    }
    const std::string previous = setting.ToString();
    setting.LoadString(text.toStdString());
    const auto actual = QString::fromStdString(setting.ToString());
    bool matches = actual == text;
    if (setting.IsFloatingPoint()) {
        bool requested_ok{}, actual_ok{};
        const double requested = text.toDouble(&requested_ok);
        const double result = actual.toDouble(&actual_ok);
        matches = requested_ok && actual_ok && std::isfinite(requested) && std::isfinite(result) &&
                  std::abs(requested - result) <= 1e-6 * std::max(1.0, std::abs(requested));
    } else if (setting.TypeId() != "bool" && (setting.IsIntegral() || setting.IsEnum())) {
        // Decimal normalization without lossy JSON double conversion.
        bool requested_ok{}, actual_ok{};
        const auto requested = text.toLongLong(&requested_ok);
        const auto result = actual.toLongLong(&actual_ok);
        matches = requested_ok && actual_ok && requested == result;
    }
    if (!matches) {
        setting.LoadString(previous);
        error = QStringLiteral("Value is outside the setting's supported range");
    }
    return matches;
}

QJsonObject LdnStatus() {
    const auto status = QtCommon::system->GetLdnMitm().GetStatus();
    const bool selected = Settings::values.ldn_mitm.GetValue();
    const auto& ip = status.configuration.address;
    return {
        {QStringLiteral("configured_backend"), selected ? QStringLiteral("ldn_mitm") : QStringLiteral("room")},
        {QStringLiteral("active_backend"), status.running ? QStringLiteral("ldn_mitm") :
             (selected ? QStringLiteral("none") : QStringLiteral("room"))},
        {QStringLiteral("running"), status.running},
        {QStringLiteral("configured_interface"), QString::fromStdString(Settings::values.network_interface.GetValue())},
        {QStringLiteral("interface"), QString::fromStdString(status.configuration.interface_name)},
        {QStringLiteral("ip"), QStringLiteral("%1.%2.%3.%4")
             .arg(static_cast<unsigned>(ip[0])).arg(static_cast<unsigned>(ip[1]))
             .arg(static_cast<unsigned>(ip[2])).arg(static_cast<unsigned>(ip[3]))},
        {QStringLiteral("port"), status.configuration.port},
        {QStringLiteral("role"), QString::fromStdString(status.role)},
        {QStringLiteral("peers"), static_cast<qint64>(status.peers)},
        {QStringLiteral("pending_commands"), static_cast<qint64>(status.pending_commands)},
        {QStringLiteral("counters"), QJsonObject{
             {QStringLiteral("received"), QString::number(static_cast<qulonglong>(status.received))},
             {QStringLiteral("sent"), QString::number(static_cast<qulonglong>(status.sent))},
             {QStringLiteral("malformed"), QString::number(static_cast<qulonglong>(status.malformed))}}},
        {QStringLiteral("last_error"), QString::fromStdString(status.last_error)},
        {QStringLiteral("airplane_mode"), Settings::values.airplane_mode.GetValue()},
        {QStringLiteral("lan_online"), Settings::values.lan_online.GetValue()},
    };
}

// room.* (Ruling 1328): Multiplayer > Direct Connection (P2P) and the window's own buttons, on the GUI thread.
class RoomAdapter final : public RoomControl {
public:
    explicit RoomAdapter(MultiplayerState* state_) : state{state_} {}

    RoomSnapshot Snapshot() const override {
        return P2PRoomWindow::ControlSnapshot(state ? state->P2PRoom() : nullptr);
    }

    bool ValidCode(const QString& code) const override {
        return P2PRoomWindow::ControlCodeValid(code);
    }

    QJsonObject Create() override {
        auto* room = Open();
        return room ? room->ControlCreate() : Unavailable();
    }

    QJsonObject Join(const QString& code) override {
        auto* room = Open();
        return room ? room->ControlJoin(code) : Unavailable();
    }

    QJsonObject Leave() override {
        if (!state) {
            return Unavailable();
        }
        // Cancel while an attempt is under way; otherwise the Leave Room action, the request being its confirmation.
        auto* room = state->P2PRoom();
        if (!(room && room->ControlCancel()) && P2PRoomWindow::ControlInRoom()) {
            state->CloseRoom(false);
        }
        return CS::Success(CS::RoomStatus(Snapshot()));
    }

private:
    /// Opens the window as the menu item does (shown; not raised in background mode).
    P2PRoomWindow* Open() {
        if (!state) {
            return nullptr;
        }
        state->OnP2PRoom();
        return state->P2PRoom();
    }

    static QJsonObject Unavailable() {
        return CS::Error(QStringLiteral("not_ready"), QStringLiteral("The multiplayer frontend is not available"));
    }

    QPointer<MultiplayerState> state;
};
} // namespace

ControlAdapter::ControlAdapter(MainWindow& window_, ControlServer& server_)
    : QObject{&window_}, window{window_}, server{server_},
      input{std::make_unique<ControlInput>(*window.input_subsystem)} {
    server.SetAppletTracker(&window.foreground_applet);
    server.SetRendererCapture([this](ControlServer::FrameCallback callback) -> QJsonObject {
        if (game_job_pending || window.IsBootInProgress()) {
            return CS::Error(QStringLiteral("busy"), QStringLiteral("Wait for the current game operation"));
        }
        if (!QtCommon::emu_thread || !QtCommon::emu_thread->IsRunning() ||
            !QtCommon::system->IsPoweredOn() || QtCommon::system->IsShuttingDown() ||
            !window.render_window->IsLoadingComplete() ||
            Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Null) {
            return CS::Error(QStringLiteral("not_running"), QStringLiteral("Start or resume a game with an active renderer"));
        }
        if (!window.render_window->RequestScreenshot(std::move(callback))) {
            return CS::Error(QStringLiteral("busy"), QStringLiteral("The renderer already has a pending screenshot"));
        }
        return {};
    });
    telemetry_clock.start();
    auto* trace_timer = new QTimer(this);
    trace_timer->setInterval(50);
    connect(trace_timer, &QTimer::timeout, this, [] {
        QtCommon::system->GetGuestTracepoint().Poll();
    });
    trace_timer->start();
    connect(window.macro_recorder.get(), &MacroRecorder::PlaybackStarting, this,
            [this](int player) { input->ResetPlayer(player); });
    server.SetHandler([this](const QString& method, const QJsonObject& params) {
        return Handle(method, params);
    });
    rooms = std::make_unique<RoomAdapter>(window.multiplayer_state);
    server.SetRoomControl(rooms.get());
    connect(&window, &MainWindow::EmulationStopping, this, [this] {
        input->Reset();
        last_stats_ms = last_frame_ms = -1;
        game_fps = system_fps = 0;
        shaders_building = 0;
    });
    connect(&window, &MainWindow::statsUpdated, this,
            [this](const Core::PerfStatsResults& results, const VideoCore::ShaderNotify& shaders) {
        last_stats_ms = telemetry_clock.elapsed();
        game_fps = std::isfinite(results.average_game_fps) ? results.average_game_fps : 0;
        system_fps = std::isfinite(results.system_fps) ? results.system_fps : 0;
        shaders_building = shaders.PendingShaders();
        if (game_fps > 0) last_frame_ms = last_stats_ms;
    });
}

ControlAdapter::~ControlAdapter() {
    server.SetRoomControl(nullptr);
    server.SetRendererCapture({});
    server.SetAppletTracker(nullptr);
    server.SetHandler({});
}

QJsonObject ControlAdapter::QueueGame(const QString& method, std::function<QJsonObject()> operation) {
    if (game_job_pending) {
        return CS::Error(QStringLiteral("busy"), QStringLiteral("Another game operation is still running; inspect jobs.list and active dialogs"));
    }
    game_job_pending = true;
    QPointer<ControlAdapter> self{this};
    auto result = server.Enqueue(method, [self, operation = std::move(operation)] {
        if (!self) {
            return CS::Error(QStringLiteral("destroyed"), QStringLiteral("Frontend closed before the operation began"));
        }
        struct Release {
            QPointer<ControlAdapter> adapter;
            ~Release() { if (adapter) adapter->game_job_pending = false; }
        } release{self};
        if (QApplication::activeModalWidget()) {
            return CS::Error(QStringLiteral("modal_active"), QStringLiteral("A dialog opened before the operation began"));
        }
        auto response = operation();
        // Returned status describes completion, rather than the still-active callback.
        auto status = response.value(QStringLiteral("result")).toObject();
        if (status.contains(QStringLiteral("game_operation_pending"))) {
            status.insert(QStringLiteral("game_operation_pending"), false);
            response.insert(QStringLiteral("result"), status);
        }
        return response;
    });
    if (!result.value(QStringLiteral("ok")).toBool()) game_job_pending = false;
    return result;
}

QJsonObject ControlAdapter::Handle(const QString& method, const QJsonObject& params) {
    if (method.startsWith(QStringLiteral("trace.")) || method == QStringLiteral("modules.list") ||
        method == QStringLiteral("symbols.load")) {
        if (game_job_pending || window.IsBootInProgress()) {
            return CS::Error(QStringLiteral("busy"), QStringLiteral("Wait for the game operation to complete"));
        }
        return window.TraceControl().Handle(method, params);
    }
    if (method.startsWith(QStringLiteral("tracepoint."))) {
        if (method == QStringLiteral("tracepoint.arm") &&
            (game_job_pending || window.IsBootInProgress() ||
             !QtCommon::emu_thread || !QtCommon::emu_thread->IsRunning())) {
            return CS::Error(QStringLiteral("not_running"), QStringLiteral("A game must be running"));
        }
        return HandleGuestTracepoint(*QtCommon::system, method, params);
    }
    if (method.startsWith(QStringLiteral("macro."))) {
        return window.macro_recorder->Handle(method, params);
    }
    if (method.startsWith(QStringLiteral("input."))) {
        if (window.macro_recorder->OwnsInput() &&
            method != QStringLiteral("input.schema") && method != QStringLiteral("input.state")) {
            return CS::Error(QStringLiteral("input_busy"),
                             QStringLiteral("Macro playback owns input; use macro.stop first"));
        }
        return input->Handle(method, params);
    }
    if (method.startsWith(QStringLiteral("recording."))) {
        if (method == QStringLiteral("recording.start")) {
            const auto parsed = ParseRecordingStart(params);
            if (const auto* message = std::get_if<QString>(&parsed)) {
                return CS::Error(QStringLiteral("recording_failed"), *message);
            }
            QString error;
            if (!window.gif_recorder->Start(std::get<RecordingRequest>(parsed), error)) {
                return CS::Error(QStringLiteral("recording_failed"), error);
            }
        } else if (method == QStringLiteral("recording.stop")) {
            window.gif_recorder->Stop();
        } else if (method != QStringLiteral("recording.status")) {
            return CS::Error(QStringLiteral("unknown_method"), QStringLiteral("Unknown recording method"));
        }
        return CS::Success(window.gif_recorder->Status());
    }
    if (method == QStringLiteral("status")) {
        const bool powered = QtCommon::system->IsPoweredOn();
        return CS::Success(QJsonObject{
            {QStringLiteral("ready"), true},
            {QStringLiteral("game_operation_pending"), game_job_pending},
            {QStringLiteral("powered_on"), powered},
            {QStringLiteral("running"), QtCommon::emu_thread && QtCommon::emu_thread->IsRunning()},
            {QStringLiteral("shutting_down"), powered && QtCommon::system->IsShuttingDown()},
            {QStringLiteral("loading_complete"), powered && window.render_window->IsLoadingComplete()},
            {QStringLiteral("game_fps"), game_fps},
            {QStringLiteral("system_fps"), system_fps},
            {QStringLiteral("shaders_building"), shaders_building},
            {QStringLiteral("stats_age_ms"), last_stats_ms < 0 ? -1 : telemetry_clock.elapsed() - last_stats_ms},
            {QStringLiteral("last_frame_age_ms"), last_frame_ms < 0 ? -1 : telemetry_clock.elapsed() - last_frame_ms},
            {QStringLiteral("game_path"), window.current_game_path},
            {QStringLiteral("title"), window.windowTitle()},
            {QStringLiteral("commit"), QString::fromUtf8(Common::g_scm_rev)},
            {QStringLiteral("modal"), QApplication::activeModalWidget() != nullptr},
            {QStringLiteral("program_id"), powered ? QString::number(QtCommon::system->GetApplicationProcessProgramID(), 16) : QString{}}});
    }
    if (method.startsWith(QStringLiteral("ldn."))) {
        if (method == QStringLiteral("ldn.configure")) {
            const auto backend = params.value(QStringLiteral("backend"));
            const auto interface_name = params.value(QStringLiteral("interface"));
            if (!backend.isString() ||
                (backend.toString() != QStringLiteral("room") && backend.toString() != QStringLiteral("ldn_mitm")) ||
                (!interface_name.isUndefined() && !interface_name.isString())) {
                return CS::Error(QStringLiteral("invalid_params"),
                                 QStringLiteral("backend must be room or ldn_mitm; interface must be a string when supplied"));
            }
            for (auto it = params.begin(); it != params.end(); ++it) {
                if (it.key() != QStringLiteral("backend") && it.key() != QStringLiteral("interface")) {
                    return CS::Error(QStringLiteral("invalid_params"), QStringLiteral("Unknown ldn.configure parameter: ") + it.key());
                }
            }
            if (QApplication::activeModalWidget()) {
                return CS::Error(QStringLiteral("modal_active"), QStringLiteral("Close or apply the open dialog before changing settings directly"));
            }
            // Same setting lock as settings.set and the Network configuration page.
            if (QtCommon::system->IsPoweredOn()) {
                return CS::Error(QStringLiteral("not_runtime_modifiable"), QStringLiteral("Stop emulation before changing this setting"));
            }
            const bool mitm = backend.toString() == QStringLiteral("ldn_mitm");
            const auto selected_interface = interface_name.isUndefined() ?
                Settings::values.network_interface.GetValue() : interface_name.toString().toStdString();
            if (Settings::values.ldn_mitm.GetValue() != mitm ||
                Settings::values.network_interface.GetValue() != selected_interface) {
                QtCommon::system->GetLdnMitm().Stop();
            }
            Settings::values.ldn_mitm = mitm;
            Settings::values.network_interface = selected_interface;
            QtCommon::system->ApplySettings();
            window.UpdateStatusButtons();
        } else if (method == QStringLiteral("ldn.start") || method == QStringLiteral("ldn.stop") ||
                   method == QStringLiteral("ldn.status")) {
            if (!params.isEmpty()) {
                return CS::Error(QStringLiteral("invalid_params"), QStringLiteral("This LDN method takes an empty parameter object"));
            }
            if (method == QStringLiteral("ldn.start")) {
                if (!Settings::values.ldn_mitm.GetValue()) {
                    return CS::Error(QStringLiteral("ldn_not_selected"),
                                     QStringLiteral("Select the ldn_mitm backend with ldn.configure before starting it"));
                }
                std::string error;
                const auto configuration = Service::LDN::Mitm::SelectedConfiguration(error);
                if (!configuration) {
                    return CS::Error(QStringLiteral("invalid_configuration"), QString::fromStdString(error));
                }
                if (!QtCommon::system->GetLdnMitm().Start(*configuration, error)) {
                    return CS::Error(QStringLiteral("ldn_start_failed"), QString::fromStdString(error));
                }
            } else if (method == QStringLiteral("ldn.stop")) {
                QtCommon::system->GetLdnMitm().Stop();
            }
        } else {
            return CS::Error(QStringLiteral("unknown_method"), QStringLiteral("Unknown LDN control method"));
        }
        return CS::Success(LdnStatus());
    }
    if (method == QStringLiteral("shaders.status") || method == QStringLiteral("shaders.clear")) {
        namespace ShaderFiles = FrontendCommon::ShaderFiles;
        const bool clears = method == QStringLiteral("shaders.clear");
        const auto id_value = params.value(QStringLiteral("program_id"));
        const auto program_id = ShaderFiles::ParseProgramId(id_value.toString().toStdString());
        const auto kind = ShaderFiles::ParseKind(params.value(QStringLiteral("kind")).toString(QStringLiteral("vulkan")).toStdString());
        if ((!program_id && (clears || !id_value.isUndefined())) || (clears && !kind)) {
            return CS::Error(QStringLiteral("invalid_params"),
                             QStringLiteral("program_id must be hexadecimal; kind must be translated, driver, vulkan or all"));
        }
        if (clears) {
            // The power is off before the renderer has written its last files, so wait for the thread as well
            if (QtCommon::emu_thread || QtCommon::system->IsPoweredOn()) {
                return CS::Error(QStringLiteral("emulation_running"), QStringLiteral("Stop emulation before clearing shaders"));
            }
            if (!ShaderFiles::Clear(*program_id, *kind)) {
                return CS::Error(QStringLiteral("clear_failed"), QStringLiteral("A shader file could not be deleted"));
            }
        }
        QJsonArray files;
        if (program_id) {
            for (const auto& file : ShaderFiles::List(*program_id)) {
                files.append(QJsonObject{{QStringLiteral("name"), QString::fromStdString(file.name)},
                                         {QStringLiteral("bytes"), static_cast<qint64>(file.bytes)}});
            }
        }
        const auto& counts = Vulkan::GetTranslatedShaderCounts();
        const auto number = [](const auto& count) { return static_cast<qint64>(count.load()); };
        return CS::Success(QJsonObject{
            {QStringLiteral("files"), files},
            {QStringLiteral("active"), counts.active.load()},
            {QStringLiteral("loaded"), number(counts.loaded)},
            {QStringLiteral("translated"), number(counts.translated)},
            {QStringLiteral("stored"), number(counts.stored)},
            {QStringLiteral("damaged"), number(counts.damaged)},
            {QStringLiteral("compared"), number(counts.compared)},
            {QStringLiteral("different"), number(counts.different)}});
    }
    if (method == QStringLiteral("settings.list")) {
        QJsonArray settings;
        for (const auto& [key, setting] : Settings::values.linkage.by_key) {
            settings.append(DescribeSetting(QStringLiteral("core"), key, *setting));
        }
        for (const auto& [key, setting] : UISettings::values.linkage.by_key) {
            settings.append(DescribeSetting(QStringLiteral("ui"), key, *setting));
        }
        return CS::Success(QJsonObject{{QStringLiteral("settings"), settings},
                                      {QStringLiteral("complex_options"), QStringLiteral("Discover ui.tree after opening the relevant configuration dialog")}});
    }
    if (method == QStringLiteral("settings.get") || method == QStringLiteral("settings.set")) {
        const auto ref = FindSetting(params.value(QStringLiteral("key")).toString());
        if (!ref.setting) {
            return CS::Error(QStringLiteral("unknown_setting"), QStringLiteral("Use a key from settings.list, including core. or ui. prefix"));
        }
        if (method == QStringLiteral("settings.set")) {
            if (QApplication::activeModalWidget()) {
                return CS::Error(QStringLiteral("modal_active"), QStringLiteral("Close or apply the open dialog before changing settings directly"));
            }
            if (QtCommon::system->IsPoweredOn() && !ref.setting->RuntimeModifiable()) {
                return CS::Error(QStringLiteral("not_runtime_modifiable"), QStringLiteral("Stop emulation before changing this setting"));
            }
            if (!params.contains(QStringLiteral("value"))) {
                return CS::Error(QStringLiteral("invalid_params"), QStringLiteral("value is required"));
            }
            QString error;
            // These two settings select the running listener's configuration. Validate their
            // JSON types before stopping it, then use the same normal setter as other settings.
            if (ref.scope == QStringLiteral("core") &&
                (ref.key == "ldn_mitm" || ref.key == "network_interface")) {
                const auto value = params.value(QStringLiteral("value"));
                const bool valid_type = ref.key == "ldn_mitm" ? value.isBool() : value.isString();
                if (!valid_type) {
                    return CS::Error(QStringLiteral("invalid_value"), ref.key == "ldn_mitm" ?
                        QStringLiteral("This setting requires a JSON boolean") : QStringLiteral("This setting requires a JSON string"));
                }
                const bool changed = ref.key == "ldn_mitm" ?
                    value.toBool() != Settings::values.ldn_mitm.GetValue() :
                    value.toString().toStdString() != Settings::values.network_interface.GetValue();
                if (changed) {
                    QtCommon::system->GetLdnMitm().Stop();
                }
            }
            if (!SetValidated(*ref.setting, params.value(QStringLiteral("value")), error)) {
                return CS::Error(QStringLiteral("invalid_value"), error);
            }
            QtCommon::system->ApplySettings();
            window.UpdateStatusButtons();
            if (ref.key == "log_filter") {
                Common::Log::Filter filter;
                filter.ParseFilterString(Settings::values.log_filter.GetValue());
                Common::Log::SetGlobalFilter(filter);
            }
            LOG_INFO(Frontend, "Control setting changed: {}.{}", ref.scope.toStdString(), ref.key);
        }
        auto result = DescribeSetting(ref.scope, ref.key, *ref.setting);
        if (ref.scope == QStringLiteral("ui")) {
            result.insert(QStringLiteral("apply_note"), QStringLiteral("UI preferences are stored; use UI controls for immediate widget effects, or restart after settings.save"));
        }
        return CS::Success(result);
    }
    if (method == QStringLiteral("settings.save")) {
        if (QApplication::activeModalWidget()) {
            return CS::Error(QStringLiteral("modal_active"), QStringLiteral("Close or apply the open configuration dialog first"));
        }
        window.config->SaveAllValues();
        return CS::Success();
    }
    if (method == QStringLiteral("log.filter")) {
        const auto value = params.value(QStringLiteral("filter"));
        if (!value.isString() || value.toString().isEmpty() || value.toString().size() > 4096) {
            return CS::Error(QStringLiteral("invalid_params"), QStringLiteral("filter must be a nonempty string of at most 4096 characters"));
        }
        Common::Log::Filter filter;
        filter.ParseFilterString(value.toString().toStdString());
        Common::Log::SetGlobalFilter(filter);
        Common::Log::SetColorConsoleBackendEnabled(true);
        return CS::Success(QJsonObject{{QStringLiteral("filter"), value}});
    }
    if (method.startsWith(QStringLiteral("game."))) {
        if (game_job_pending || window.IsBootInProgress()) {
            return CS::Error(QStringLiteral("busy"), QStringLiteral("Another game operation is still running; inspect jobs.list and active dialogs"));
        }
        if (QApplication::activeModalWidget()) {
            return CS::Error(QStringLiteral("modal_active"), QStringLiteral("Handle the active dialog through ui commands first"));
        }
        if (method == QStringLiteral("game.load")) {
            const auto path = params.value(QStringLiteral("path")).toString();
            if (path.isEmpty() || !QFileInfo{path}.isFile()) {
                return CS::Error(QStringLiteral("invalid_path"), QStringLiteral("path must name an existing game file"));
            }
            if (QtCommon::system->IsPoweredOn()) {
                return CS::Error(QStringLiteral("game_loaded"), QStringLiteral("Stop the current game before loading another"));
            }
            return QueueGame(method, [this, path] {
                window.BootGame(path, window.ApplicationAppletParameters());
                if (!QtCommon::system->IsPoweredOn()) {
                    return CS::Error(QStringLiteral("load_failed"), QStringLiteral("Game did not start; inspect dialogs and logs"));
                }
                return Handle(QStringLiteral("status"), {});
            });
        }
        if (method == QStringLiteral("game.pause") || method == QStringLiteral("game.resume") ||
            method == QStringLiteral("game.stop")) {
            if (!QtCommon::emu_thread || !QtCommon::system->IsPoweredOn()) {
                return CS::Error(QStringLiteral("no_game"), QStringLiteral("No game is loaded"));
            }
            return QueueGame(method, [this, method] {
                if (!QtCommon::emu_thread || !QtCommon::system->IsPoweredOn()) {
                    return CS::Error(QStringLiteral("no_game"), QStringLiteral("Game stopped before operation began"));
                }
                if (method == QStringLiteral("game.pause")) {
                    if (QtCommon::emu_thread->IsRunning()) window.OnPauseGame();
                } else if (method == QStringLiteral("game.resume")) {
                    if (!QtCommon::emu_thread->IsRunning()) window.OnStartGame();
                } else {
                    input->Reset();
                    // An explicit control request is already confirmation to stop. The GUI
                    // action keeps its interactive confirmation, but automation must not wait
                    // indefinitely for a person to dismiss that dialog.
                    window.StopGame(false);
                }
                return Handle(QStringLiteral("status"), {});
            });
        }
    }
    return CS::Error(QStringLiteral("unknown_method"), QStringLiteral("Unknown emulator control method"));
}
