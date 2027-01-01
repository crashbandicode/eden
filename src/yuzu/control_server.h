// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QJsonObject>
#include <QLocalServer>
#include <QMap>
#include <QPointer>
#include <QTimer>

class ForegroundApplet;
class QImage;
class QLocalSocket;

/// What the room-by-code window shows, read on the GUI thread. `code` is the shown code ("XXXX-XXXX") and is set
/// only while this process created the room and the code is valid; only room.code hands it out.
struct RoomSnapshot {
    enum class Role { None, Creating, Joining, Creator, Guest, OtherRoom };
    Role role = Role::None;
    QString code;
    std::optional<int> seconds_left;
    std::optional<int> members;
    std::optional<int> capacity;
    std::optional<int> attaching;
    QString admission; ///< Creator only: open, ended (New Code) or closed (handed over); empty otherwise.
    bool new_code = false; ///< Creator only: New Code can be pressed now.
    QString progress;  ///< The window's progress line (fixed texts).
    QString failure;   ///< The last attempt's failure (fixed texts).
    QString hold;      ///< Why the last press was held: nickname, lan_online, interface, joining, closing, ...
};

/// The room-by-code window's buttons for room.* (Ruling 1328). The Eden frontend presses the window's own
/// functions on the GUI thread; the control fixture supplies its own room.
class RoomControl {
public:
    virtual ~RoomControl() = default;
    virtual RoomSnapshot Snapshot() const = 0;
    /// The join field's rule: any entry form the field accepts.
    virtual bool ValidCode(const QString& code) const = 0;
    /// Create Room, or New Code while hosting. Returns room.status's result, or a RoomRefusal.
    virtual QJsonObject Create() = 0;
    /// Join with `code`. Returns room.status's result, or a RoomRefusal.
    virtual QJsonObject Join(const QString& code) = 0;
    /// Cancel an attempt under way, else Leave Room (without its prompt). Returns room.status's result.
    virtual QJsonObject Leave() = 0;
};

// Opt-in, same-user local endpoint. All UI work runs on the GUI thread.
class ControlServer final : public QObject {
public:
    explicit ControlServer(QObject* parent = nullptr);
    ~ControlServer() override;
    bool Listen(const QString& socket, const QString& log_path, QString* error);
    void SetAppletTracker(ForegroundApplet* tracker) { applets = tracker; }
    using FrameCallback = std::function<void(QImage)>;
    using RendererCapture = std::function<QJsonObject(FrameCallback)>;
    void SetRendererCapture(RendererCapture capture) { renderer_capture = std::move(capture); }
    void SetHandler(std::function<QJsonObject(const QString&, const QJsonObject&)> handler);
    void SetRoomControl(RoomControl* room) { rooms = room; }
    QJsonObject Enqueue(const QString& method, std::function<QJsonObject()> operation);
    static QJsonObject Success(const QJsonValue& result = QJsonObject{});
    static QJsonObject Error(const QString& code, const QString& message);
    /// room.status's result: never the code.
    static QJsonObject RoomStatus(const RoomSnapshot& room);
    /// The error for a held press (RoomSnapshot::hold); fixed texts only, never the code.
    static QJsonObject RoomRefusal(const QString& hold);
    static bool BackgroundMode();
    /// True once this process listens on a control socket (automation mode).
    static bool Active();

private:
    using CompleteJob = std::function<void(QJsonObject)>;
    QJsonObject EnqueueAsync(const QString& method, std::function<void(CompleteJob)> operation);
    QJsonObject RendererScreenshot(const QJsonObject& params);
    RendererCapture renderer_capture;
    bool renderer_capture_pending{};
    bool eventFilter(QObject* object, QEvent* event) override;
    QString Id(QObject* object);
    QList<QObject*> Objects();
    QObject* Resolve(const QString& target);
    QJsonObject Describe(QObject* object, bool brief);
    QJsonObject Dispatch(const QString& method, const QJsonObject& params);
    QJsonObject Room(const QString& method, const QJsonObject& params);
    QJsonObject Screenshot(const QJsonObject& params);
    QJsonObject Trigger(QObject* target);
    void Accept();
    void Drop(QLocalSocket* socket);
    void Read(QLocalSocket* socket);
    void Reply(QLocalSocket* socket, const QJsonObject& response);
    void Log(const QJsonObject& event);

    ForegroundApplet* applets{};
    RoomControl* rooms{};
    QLocalServer listener;
    QFile log;
    QString log_path;
    QElapsedTimer elapsed;
    QHash<QObject*, QString> ids;
    QHash<QString, QPointer<QObject>> objects;
    QHash<QLocalSocket*, QByteArray> buffers;
    QMap<quint64, QJsonObject> jobs;
    std::function<QJsonObject(const QString&, const QJsonObject&)> handler;
    quint64 next_object{1};
    quint64 next_job{1};
    int active_jobs{};
    int idle_timeout_ms{15000};
};
