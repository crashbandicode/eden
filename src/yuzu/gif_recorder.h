// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QThread>
#include <QTimer>
#include "video_core/recording/session_target.h"

class GRenderWindow;
struct RecordingRequest;

// All public methods run on the GUI thread. Encoding and file I/O run off the GUI thread.
class GifRecorder final : public QObject {
    Q_OBJECT
public:
    explicit GifRecorder(GRenderWindow& window, QObject* parent = nullptr);
    ~GifRecorder() override;
    void OnEmulationStarting();
    bool Start(const RecordingRequest& request, QString& error);
    void Stop();
    bool IsRecording() const;
    QJsonObject Status() const;

signals:
    void Changed();

private:
    void Capture();
    void UpdateMp4Stats();
    struct Encoder;
    GRenderWindow& window;
    std::unique_ptr<Encoder> encoder;
    QThread worker_thread;
    QObject* worker{};
    QTimer timer;
    QTimer duration_timer;
    QTimer status_timer;
    QElapsedTimer clock;
    QString state{QStringLiteral("idle")};
    QString path;
    QString failure;
    QString format{QStringLiteral("gif")};
    QString encoder_name;
    std::shared_ptr<VideoCore::Recording::Session> mp4_session;
    std::weak_ptr<VideoCore::Recording::SessionTarget> mp4_target;
    int width{}, height{}, fps{}, duration_ms{}, frames{}, dropped{};
    qint64 elapsed_ms{}, source_width{}, source_height{};
    quint64 generation{};
    bool busy{};
};
