// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cmath>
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

namespace RecordingRequestDetail {
inline bool Integer(const QJsonObject& params, const char* key, int fallback, int minimum,
                    int maximum, int& result) {
    const auto value = params.value(QLatin1String(key));
    if (value.isUndefined()) {
        result = fallback;
        return true;
    }
    if (!value.isDouble()) {
        return false;
    }
    const double number = value.toDouble();
    if (!std::isfinite(number) || std::trunc(number) != number || number < minimum ||
        number > maximum) {
        return false;
    }
    result = static_cast<int>(number);
    return true;
}
} // namespace RecordingRequestDetail

/// Returns a request or an English error naming the offending field.
inline std::variant<RecordingRequest, QString> ParseRecordingStart(const QJsonObject& params) {
    RecordingRequest request;
    const auto format = params.value("format");
    if (!format.isUndefined()) {
        if (!format.isString()) {
            return QStringLiteral("Invalid format");
        }
        if (format.toString() == QLatin1String("mp4")) {
            request.format = RecordingRequest::Format::Mp4;
        } else if (format.toString() != QLatin1String("gif")) {
            return QStringLiteral("Invalid format");
        }
    }
    const bool mp4 = request.format == RecordingRequest::Format::Mp4;
    const auto path = params.value("path");
    if (!path.isString()) {
        return QStringLiteral("Invalid path");
    }
    request.path = path.toString();
    const QFileInfo info(request.path);
    if (!info.isAbsolute() ||
        info.suffix().compare(mp4 ? QLatin1String("mp4") : QLatin1String("gif"),
                              Qt::CaseInsensitive) != 0) {
        return QStringLiteral("Invalid path");
    }
    using RecordingRequestDetail::Integer;
    if (!Integer(params, "fps", mp4 ? 60 : 10, 1, mp4 ? 60 : 30, request.fps)) {
        return QStringLiteral("Invalid fps");
    }
    if (!Integer(params, "width", mp4 ? 1920 : 640, 160, mp4 ? 1920 : 1280, request.width) ||
        (mp4 && request.width % 2 != 0)) {
        return QStringLiteral("Invalid width");
    }
    if (!Integer(params, "duration_ms", 30000, 100, mp4 ? 600000 : 120000, request.duration_ms)) {
        return QStringLiteral("Invalid duration_ms");
    }
    if (!mp4 && !params.value("bitrate_kbps").isUndefined()) {
        return QStringLiteral("Invalid bitrate_kbps for gif");
    }
    if (mp4 && !Integer(params, "bitrate_kbps", 0, 500, 50000, request.bitrate_kbps)) {
        return QStringLiteral("Invalid bitrate_kbps");
    }
    return request;
}
