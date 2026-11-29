// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QThread>
#include <QTimer>

class GRenderWindow;
struct RecordingRequest;
namespace VideoCore::Recording {
class Session;
}

// All public methods run on the GUI thread. Encoding and file I/O run off the GUI thread.
class GifRecorder final : public QObject {
    Q_OBJECT
public:
    explicit GifRecorder(GRenderWindow& window, QObject* parent = nullptr);
    ~GifRecorder() override;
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
    int width{}, height{}, fps{}, duration_ms{}, frames{}, dropped{};
    qint64 elapsed_ms{};
    quint64 generation{};
    bool busy{};
};
