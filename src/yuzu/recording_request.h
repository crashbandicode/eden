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
inline bool Integer(const QJsonObject& params, QLatin1String key, int fallback, int minimum,
                    int maximum, int& result) {
    const auto value = params.value(key);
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
    const auto format = params.value(QLatin1String("format"));
    if (!format.isUndefined()) {
        if (!format.isString()) {
            return QStringLiteral("format must be \"gif\" or \"mp4\"");
        }
        if (format.toString() == QLatin1String("mp4")) {
            request.format = RecordingRequest::Format::Mp4;
        } else if (format.toString() != QLatin1String("gif")) {
            return QStringLiteral("format must be \"gif\" or \"mp4\"");
        }
    }
    const bool mp4 = request.format == RecordingRequest::Format::Mp4;
    const auto path = params.value(QLatin1String("path"));
    const auto path_error = mp4 ? QStringLiteral("path must be an absolute path ending in .mp4")
                                : QStringLiteral("path must be an absolute path ending in .gif");
    if (!path.isString()) {
        return path_error;
    }
    request.path = path.toString();
    const QFileInfo info(request.path);
    if (!info.isAbsolute() ||
        info.suffix().compare(mp4 ? QLatin1String("mp4") : QLatin1String("gif"),
                              Qt::CaseInsensitive) != 0) {
        return path_error;
    }
    using RecordingRequestDetail::Integer;
    if (!Integer(params, QLatin1String("fps"), mp4 ? 60 : 10, 1, mp4 ? 60 : 30, request.fps)) {
        return mp4 ? QStringLiteral("fps must be an integer from 1 to 60 for mp4")
                   : QStringLiteral("fps must be an integer from 1 to 30 for gif");
    }
    if (!Integer(params, QLatin1String("width"), mp4 ? 1920 : 640, 160, mp4 ? 1920 : 1280,
                 request.width) || (mp4 && request.width % 2 != 0)) {
        return mp4 ? QStringLiteral("width must be an even integer from 160 to 1920 for mp4")
                   : QStringLiteral("width must be an integer from 160 to 1280 for gif");
    }
    if (!Integer(params, QLatin1String("duration_ms"), 30000, 100, mp4 ? 600000 : 120000,
                 request.duration_ms)) {
        return mp4 ? QStringLiteral("duration_ms must be an integer from 100 to 600000 for mp4")
                   : QStringLiteral("duration_ms must be an integer from 100 to 120000 for gif");
    }
    if (!mp4 && !params.value(QLatin1String("bitrate_kbps")).isUndefined()) {
        return QStringLiteral("bitrate_kbps applies to mp4 only");
    }
    if (mp4 && !Integer(params, QLatin1String("bitrate_kbps"), 0, 500, 50000,
                        request.bitrate_kbps)) {
        return QStringLiteral("bitrate_kbps must be an integer from 500 to 50000 for mp4");
    }
    return request;
}
