// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "yuzu/gif_recorder.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <QApplication>
#include <QImage>
#include <QPointer>
#include <QPixmap>
#include "common/settings.h"
#include "core/core.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/render/emu_thread.h"
#include "video_core/recording/h264_encoder.h"
#include "video_core/recording/frame_overlay.h"
#include "video_core/recording/session.h"
#include "video_core/renderer_base.h"
#include "yuzu/bootmanager.h"
#include "yuzu/applets/qt_software_keyboard.h"
#include "yuzu/gif_writer.h"
#include "yuzu/recording_request.h"

struct GifRecorder::Encoder {
    GifWriter writer;
    QImage previous;
    int frames{};
    qint64 written_cs{};
    QString error;

    void Flush(qint64 end_ms) {
        if (previous.isNull() || !error.isEmpty()) return;
        // Quantize cumulative timestamps, avoiding drift at rates such as 30 fps.
        const auto end_cs = std::max(written_cs + 1, (end_ms + 5) / 10);
        if (writer.AddFrame(previous, static_cast<int>(std::min<qint64>(65535, end_cs - written_cs)), error)) {
            written_cs = end_cs;
            ++frames;
        }
        previous = {};
    }
};

GifRecorder::GifRecorder(GRenderWindow& window_, QObject* parent)
    : QObject(parent), window(window_), encoder(std::make_unique<Encoder>()) {
    worker = new QObject;
    worker->moveToThread(&worker_thread);
    connect(&worker_thread, &QThread::finished, worker, &QObject::deleteLater);
    worker_thread.start();
    timer.setTimerType(Qt::PreciseTimer);
    connect(&timer, &QTimer::timeout, this, &GifRecorder::Capture);
    duration_timer.setSingleShot(true);
    duration_timer.setTimerType(Qt::PreciseTimer);
    connect(&duration_timer, &QTimer::timeout, this, &GifRecorder::Stop);
    connect(&status_timer, &QTimer::timeout, this, &GifRecorder::UpdateMp4Stats);
    overlay_timer.setTimerType(Qt::PreciseTimer);
    overlay_timer.setInterval(16);
    connect(&overlay_timer, &QTimer::timeout, this, &GifRecorder::CaptureKeyboardOverlay);
}

GifRecorder::~GifRecorder() {
    Stop();
    QMetaObject::invokeMethod(worker, [this] { encoder.reset(); }, Qt::BlockingQueuedConnection);
    worker_thread.quit();
    worker_thread.wait();
}

void GifRecorder::SetKeyboardDialog(QtSoftwareKeyboardDialog* dialog) {
    if (keyboard_dialog) {
        disconnect(keyboard_dialog, &QtSoftwareKeyboardDialog::VisibilityChanged, this,
                   &GifRecorder::OnKeyboardVisibilityChanged);
    }
    keyboard_dialog = dialog;
    if (keyboard_dialog) {
        connect(keyboard_dialog, &QtSoftwareKeyboardDialog::VisibilityChanged, this,
                &GifRecorder::OnKeyboardVisibilityChanged);
        if (keyboard_dialog->isVisible()) {
            OnKeyboardVisibilityChanged(true);
        }
    }
}

void GifRecorder::OnEmulationStarting() {
    Stop();
    mp4_target = QtCommon::system->Renderer().RecordingTarget();
}

bool GifRecorder::Start(const RecordingRequest& request, QString& error) {
    if (IsRecording()) {
        error = tr("A recording is already active.");
        return false;
    }
    if (!QtCommon::system->IsPoweredOn() || QtCommon::system->IsShuttingDown() ||
        !QtCommon::emu_thread || !QtCommon::emu_thread->IsRunning() ||
        !window.IsLoadingComplete()) {
        error = tr("Start a game and wait for it to finish loading before recording.");
        return false;
    }
    if (Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Null) {
        error = tr("Recording requires a graphics renderer.");
        return false;
    }
    const auto aspect_width =
        UISettings::CalculateWidth(720, Settings::values.aspect_ratio.GetValue());
    int requested_height = std::max(1, static_cast<int>(static_cast<u32>(request.width) * 720U / aspect_width));
    const bool mp4 = request.format == RecordingRequest::Format::Mp4;
    if (mp4) {
        requested_height -= requested_height % 2;
        if (requested_height < 2) {
            error = tr("Recording height is too small for MP4.");
            return false;
        }
        std::string session_error;
        VideoCore::Recording::SessionConfig config{
            std::filesystem::path(request.path.toStdU16String()), static_cast<u32>(request.width),
            static_cast<u32>(requested_height), static_cast<u32>(request.fps),
            static_cast<u32>(request.bitrate_kbps)};
        mp4_session = VideoCore::Recording::Session::Create(
            config, VideoCore::Recording::CreateEncoderCandidates(), session_error);
        if (!mp4_session) {
            error = QString::fromUtf8(session_error.c_str());
            return false;
        }
        if (keyboard_dialog && keyboard_dialog->isVisible()) {
            CaptureKeyboardOverlay();
        }
        if (!VideoCore::Recording::PublishSession(mp4_target, mp4_session)) {
            mp4_session.reset();
            error = tr("Emulation stopped while opening the encoder.");
            return false;
        }
        encoder_name = QString::fromUtf8(mp4_session->Stats().encoder.c_str());
    } else {
        bool opened{};
        QMetaObject::invokeMethod(
            worker,
            [&] {
                encoder->previous = {};
                encoder->error.clear();
                encoder->written_cs = 0;
                encoder->frames = 0;
                opened = encoder->writer.Open(request.path, request.width, requested_height, error);
            },
            Qt::BlockingQueuedConnection);
        if (!opened)
            return false;
        encoder_name = QStringLiteral("gif");
    }
    path = request.path;
    width = request.width;
    height = requested_height;
    fps = request.fps;
    duration_ms = request.duration_ms;
    format = mp4 ? QStringLiteral("mp4") : QStringLiteral("gif");
    frames = dropped = 0;
    elapsed_ms = 0;
    source_width = source_height = 0;
    failure.clear();
    busy = false;
    ++generation;
    state = QStringLiteral("recording");
    clock.start();
    duration_timer.start(duration_ms);
    if (mp4) {
        status_timer.start(100);
    } else {
        timer.start(std::max(1, 1000 / fps));
    }
    emit Changed();
    if (mp4 && keyboard_dialog && keyboard_dialog->isVisible()) {
        OnKeyboardVisibilityChanged(true);
    }
    if (!mp4)
        Capture();
    return true;
}

void GifRecorder::UpdateMp4Stats() {
    if (!IsRecording() || !mp4_session)
        return;
    const auto stats = mp4_session->Stats();
    frames = static_cast<int>(stats.frames);
    dropped = static_cast<int>(stats.dropped_frames);
    elapsed_ms = stats.elapsed_us / 1000;
    encoder_name = QString::fromUtf8(stats.encoder.c_str());
    if (stats.state == VideoCore::Recording::SessionStats::State::Error || mp4_target.expired()) {
        failure = QString::fromUtf8(stats.error.c_str());
        Stop();
    }
}

bool GifRecorder::IsRecording() const {
    return state == QStringLiteral("recording");
}

void GifRecorder::Capture() {
    if (!IsRecording()) return;
    if (clock.elapsed() >= duration_ms || !QtCommon::system->IsPoweredOn() ||
        QtCommon::system->IsShuttingDown()) {
        Stop();
        return;
    }
    if (!QtCommon::emu_thread || !QtCommon::emu_thread->IsRunning()) return;
    auto& renderer = QtCommon::system->Renderer();
    if (busy || renderer.IsScreenshotPending()) {
        ++dropped;
        return;
    }
    busy = true;
    const auto token = generation;
    auto image = std::make_shared<QImage>(width, height, QImage::Format_RGB32);
    if (image->isNull()) {
        failure = tr("Could not allocate the GIF capture buffer.");
        Stop();
        return;
    }
    const QPointer<GifRecorder> target(this);
    // The callback owns its pixel buffer even if recording stops or this QObject is destroyed.
    // QPointer is inspected only on the GUI thread, through the application context.
    renderer.RequestScreenshot(image->bits(), [target, image, token](bool inverted) {
        QMetaObject::invokeMethod(qApp, [target, image, token, inverted] {
            if (!target || !target->IsRecording() || target->generation != token) return;
            auto* self = target.data();
            self->source_width = image->width();
            self->source_height = image->height();
            const auto timestamp = self->clock.elapsed();
            QMetaObject::invokeMethod(self->worker, [self, target, image, token, inverted, timestamp] {
                auto& enc = *self->encoder;
                enc.Flush(timestamp);
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
                enc.previous = inverted ? image->flipped(Qt::Vertical) : *image;
#else
                enc.previous = inverted ? image->mirrored(false, true) : *image;
#endif
                const auto error = enc.error;
                QMetaObject::invokeMethod(qApp, [target, token, error] {
                    if (!target || !target->IsRecording() || target->generation != token) return;
                    target->busy = false;
                    ++target->frames;
                    if (!error.isEmpty()) {
                        target->failure = error;
                        target->Stop();
                    }
                }, Qt::QueuedConnection);
            }, Qt::QueuedConnection);
        }, Qt::QueuedConnection);
    }, Layout::DefaultFrameLayout(static_cast<u32>(width), static_cast<u32>(height)));
}

void GifRecorder::Stop() {
    if (!IsRecording()) return;
    timer.stop();
    duration_timer.stop();
    status_timer.stop();
    overlay_timer.stop();
    if (mp4_session) {
        mp4_session->SetOverlay(nullptr);
        mp4_session->Stop();
        VideoCore::Recording::PublishSession(mp4_target, nullptr);
        const auto stats = mp4_session->Stats();
        frames = static_cast<int>(stats.frames);
        dropped = static_cast<int>(stats.dropped_frames);
        elapsed_ms = stats.elapsed_us / 1000;
        source_width = stats.source_width;
        source_height = stats.source_height;
        encoder_name = QString::fromUtf8(stats.encoder.c_str());
        if (!stats.error.empty())
            failure = QString::fromUtf8(stats.error.c_str());
        state =
            stats.state == VideoCore::Recording::SessionStats::State::Finished && failure.isEmpty()
                ? QStringLiteral("finished")
                : QStringLiteral("error");
        mp4_session.reset();
        emit Changed();
        return;
    }
    elapsed_ms = clock.elapsed();
    state = QStringLiteral("finished");
    ++generation;
    QMetaObject::invokeMethod(worker, [this] {
        encoder->Flush(elapsed_ms);
        if (!failure.isEmpty() || !encoder->error.isEmpty()) {
            if (failure.isEmpty()) failure = encoder->error;
            encoder->writer.Cancel();
        } else if (!encoder->writer.Finish(failure)) {
            encoder->writer.Cancel();
        }
        frames = encoder->frames;
        encoder->previous = {};
    }, Qt::BlockingQueuedConnection);
    if (!failure.isEmpty()) state = QStringLiteral("error");
    busy = false;
    emit Changed();
}

void GifRecorder::OnKeyboardVisibilityChanged(bool visible) {
    if (!IsRecording() || format != QStringLiteral("mp4") || !mp4_session || !visible) {
        overlay_timer.stop();
        if (mp4_session) {
            mp4_session->SetOverlay(nullptr);
        }
        return;
    }
    overlay_timer.start();
    QTimer::singleShot(0, this, &GifRecorder::CaptureKeyboardOverlay);
}

void GifRecorder::CaptureKeyboardOverlay() {
    if (!mp4_session || !keyboard_dialog || !keyboard_dialog->isVisible()) {
        if (mp4_session) {
            mp4_session->SetOverlay(nullptr);
        }
        return;
    }

    const QPixmap pixmap = keyboard_dialog->grab();
    if (pixmap.isNull()) {
        mp4_session->SetOverlay(nullptr);
        return;
    }
    const QImage image = pixmap.toImage().convertToFormat(QImage::Format_RGBA8888);
    if (image.isNull() || image.width() <= 0 || image.height() <= 0) {
        mp4_session->SetOverlay(nullptr);
        return;
    }

    const auto& screen = window.GetFramebufferLayout().screen;
    const qreal pixel_ratio = window.windowPixelRatio();
    if (pixel_ratio <= 0.0) {
        mp4_session->SetOverlay(nullptr);
        return;
    }
    const int viewport_left = qRound(screen.left / pixel_ratio);
    const int viewport_top = qRound(screen.top / pixel_ratio);
    const int viewport_width = qMax(1, qRound(screen.GetWidth() / pixel_ratio));
    const int viewport_height = qMax(1, qRound(screen.GetHeight() / pixel_ratio));
    const QPoint keyboard_origin = window.mapFromGlobal(keyboard_dialog->mapToGlobal(QPoint(0, 0)));

    auto overlay = std::make_shared<VideoCore::Recording::FrameOverlay>();
    overlay->width = static_cast<u32>(image.width());
    overlay->height = static_cast<u32>(image.height());
    overlay->stride = overlay->width * 4;
    overlay->rgba.resize(static_cast<std::size_t>(overlay->stride) * overlay->height);
    for (int row = 0; row < image.height(); ++row) {
        std::memcpy(overlay->rgba.data() + static_cast<std::size_t>(row) * overlay->stride,
                    image.constScanLine(row), overlay->stride);
    }
    overlay->x = keyboard_origin.x() - viewport_left;
    overlay->y = keyboard_origin.y() - viewport_top;
    overlay->rect_width = static_cast<u32>(keyboard_dialog->width());
    overlay->rect_height = static_cast<u32>(keyboard_dialog->height());
    overlay->viewport_width = static_cast<u32>(viewport_width);
    overlay->viewport_height = static_cast<u32>(viewport_height);
    mp4_session->SetOverlay(std::move(overlay));
}

QJsonObject GifRecorder::Status() const {
    auto current_frames = frames;
    auto current_dropped = dropped;
    auto current_source_width = source_width;
    auto current_source_height = source_height;
    qint64 current_elapsed = IsRecording() ? clock.elapsed() : elapsed_ms;
    if (mp4_session) {
        const auto stats = mp4_session->Stats();
        current_frames = static_cast<int>(stats.frames);
        current_dropped = static_cast<int>(stats.dropped_frames);
        current_elapsed = stats.elapsed_us / 1000;
        current_source_width = stats.source_width;
        current_source_height = stats.source_height;
    }
    return {{QStringLiteral("state"), state}, {QStringLiteral("path"), path},
            {QStringLiteral("frames"), current_frames}, {QStringLiteral("dropped_frames"), current_dropped},
            {QStringLiteral("elapsed_ms"), current_elapsed},
            {QStringLiteral("duration_ms"), duration_ms}, {QStringLiteral("fps"), fps},
            {QStringLiteral("width"), width}, {QStringLiteral("height"), height},
            {QStringLiteral("source_width"), current_source_width},
            {QStringLiteral("source_height"), current_source_height},
            {QStringLiteral("format"), format}, {QStringLiteral("encoder"), encoder_name},
            {QStringLiteral("error"), failure}};
}
