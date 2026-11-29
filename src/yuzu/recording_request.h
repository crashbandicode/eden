// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <variant>

#include <QFileInfo>
#include <QJsonObject>
#include <QString>

struct RecordingRequest {
    enum class Format { Gif, Mp4 };
    Format format{Format::Gif};
    QString path;
    int fps{};
    int width{};
    int duration_ms{};
    int bitrate_kbps{};
};

/// Returns a request or an English error naming the offending field.
inline std::variant<RecordingRequest, QString> ParseRecordingStart(const QJsonObject&) {
    return QStringLiteral("not implemented");
}
