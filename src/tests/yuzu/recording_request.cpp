// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <variant>

#include <QDir>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <catch2/catch_test_macros.hpp>

#include "yuzu/recording_request.h"

namespace {
QString Path(const char* name) {
    return QDir(QDir::tempPath()).absoluteFilePath(QString::fromLatin1(name));
}
QJsonObject Request(const char* format = nullptr) {
    QJsonObject object{
        {"path", Path(format && QString::fromLatin1(format) == "mp4" ? "clip.mp4" : "clip.gif")}};
    if (format) {
        object.insert("format", QString::fromLatin1(format));
    }
    return object;
}
void Valid(const QJsonObject& object, RecordingRequest::Format format, int fps, int width,
           int duration, int bitrate) {
    const auto result = ParseRecordingStart(object);
    REQUIRE(std::holds_alternative<RecordingRequest>(result));
    const auto& request = std::get<RecordingRequest>(result);
    CHECK(request.format == format);
    CHECK(request.path == object.value("path").toString());
    CHECK(request.fps == fps);
    CHECK(request.width == width);
    CHECK(request.duration_ms == duration);
    CHECK(request.bitrate_kbps == bitrate);
}
void Invalid(const QJsonObject& object, const char* field) {
    const auto result = ParseRecordingStart(object);
    REQUIRE(std::holds_alternative<QString>(result));
    CHECK(std::get<QString>(result).contains(QString::fromLatin1(field), Qt::CaseInsensitive));
}
} // namespace

TEST_CASE("Recording request format defaults", "[recording-request]") {
    DYNAMIC_SECTION("implicit gif") {
        Valid(Request(), RecordingRequest::Format::Gif, 10, 640, 30000, 0);
    }
    DYNAMIC_SECTION("explicit gif") {
        Valid(Request("gif"), RecordingRequest::Format::Gif, 10, 640, 30000, 0);
    }
    DYNAMIC_SECTION("mp4") {
        Valid(Request("mp4"), RecordingRequest::Format::Mp4, 60, 1920, 30000, 0);
    }
}

TEST_CASE("Recording request gif boundaries", "[recording-request]") {
    struct Boundary {
        const char* field;
        int value;
        bool valid;
    };
    const std::array cases{
        Boundary{"fps", 1, true},           Boundary{"fps", 30, true},
        Boundary{"fps", 0, false},          Boundary{"fps", 31, false},
        Boundary{"width", 160, true},       Boundary{"width", 1280, true},
        Boundary{"width", 159, false},      Boundary{"width", 1281, false},
        Boundary{"duration_ms", 100, true}, Boundary{"duration_ms", 120000, true},
        Boundary{"duration_ms", 99, false}, Boundary{"duration_ms", 120001, false},
    };
    for (const auto& c : cases) {
        DYNAMIC_SECTION(c.field << '=' << c.value) {
            auto object = Request("gif");
            object.insert(QString::fromLatin1(c.field), c.value);
            if (c.valid) {
                Valid(object, RecordingRequest::Format::Gif, object.value("fps").toInt(10),
                      object.value("width").toInt(640), object.value("duration_ms").toInt(30000),
                      0);
            } else {
                Invalid(object, c.field);
            }
        }
    }
}

TEST_CASE("Recording request mp4 boundaries", "[recording-request]") {
    struct Boundary {
        const char* field;
        int value;
        bool valid;
    };
    const std::array cases{
        Boundary{"fps", 1, true},
        Boundary{"fps", 60, true},
        Boundary{"fps", 0, false},
        Boundary{"fps", 61, false},
        Boundary{"width", 160, true},
        Boundary{"width", 1920, true},
        Boundary{"width", 159, false},
        Boundary{"width", 161, false},
        Boundary{"width", 1921, false},
        Boundary{"width", 1922, false},
        Boundary{"duration_ms", 100, true},
        Boundary{"duration_ms", 600000, true},
        Boundary{"duration_ms", 99, false},
        Boundary{"duration_ms", 600001, false},
        Boundary{"bitrate_kbps", 500, true},
        Boundary{"bitrate_kbps", 50000, true},
        Boundary{"bitrate_kbps", 499, false},
        Boundary{"bitrate_kbps", 50001, false},
    };
    for (const auto& c : cases) {
        DYNAMIC_SECTION(c.field << '=' << c.value) {
            auto object = Request("mp4");
            object.insert(QString::fromLatin1(c.field), c.value);
            if (c.valid) {
                Valid(object, RecordingRequest::Format::Mp4, object.value("fps").toInt(60),
                      object.value("width").toInt(1920), object.value("duration_ms").toInt(30000),
                      object.value("bitrate_kbps").toInt(0));
            } else {
                Invalid(object, c.field);
            }
        }
    }
}

TEST_CASE("Recording request rejects invalid formats", "[recording-request]") {
    const std::array<QJsonValue, 4> values{QJsonValue("MP4"), QJsonValue("webm"), QJsonValue(5),
                                           QJsonValue(QJsonValue::Null)};
    for (std::size_t i = 0; i < values.size(); ++i) {
        DYNAMIC_SECTION("format " << i) {
            auto object = Request();
            object.insert("format", values[i]);
            Invalid(object, "format");
        }
    }
}

TEST_CASE("Recording request validates destination path", "[recording-request]") {
    SECTION("missing") {
        auto object = Request("mp4");
        object.remove("path");
        Invalid(object, "path");
    }
    SECTION("number") {
        auto object = Request("mp4");
        object.insert("path", 5);
        Invalid(object, "path");
    }
    SECTION("relative") {
        auto object = Request("mp4");
        object.insert("path", "clip.mp4");
        Invalid(object, "path");
    }
    SECTION("gif extension for mp4") {
        auto object = Request("mp4");
        object.insert("path", Path("clip.gif"));
        Invalid(object, "path");
    }
    SECTION("mp4 extension for gif") {
        auto object = Request("gif");
        object.insert("path", Path("clip.mp4"));
        Invalid(object, "path");
    }
    SECTION("mp4 extension for default gif") {
        auto object = Request();
        object.insert("path", Path("clip.mp4"));
        Invalid(object, "path");
    }
    SECTION("uppercase extension") {
        auto object = Request("mp4");
        object.insert("path", Path("CLIP.MP4"));
        Valid(object, RecordingRequest::Format::Mp4, 60, 1920, 30000, 0);
    }
}

TEST_CASE("Recording request integer fields reject non-integers", "[recording-request]") {
    const std::array fields{"fps", "width", "duration_ms", "bitrate_kbps"};
    const std::array<QJsonValue, 4> values{QJsonValue(1.5), QJsonValue("30"), QJsonValue(true),
                                           QJsonValue(QJsonValue::Null)};
    for (const auto* format : {"gif", "mp4"}) {
        for (const auto* field : fields) {
            if (QString::fromLatin1(format) == "gif" &&
                QString::fromLatin1(field) == "bitrate_kbps") {
                continue;
            }
            for (std::size_t i = 0; i < values.size(); ++i) {
                DYNAMIC_SECTION(format << ' ' << field << " invalid " << i) {
                    auto object = Request(format);
                    object.insert(QString::fromLatin1(field), values[i]);
                    Invalid(object, field);
                }
            }
        }
    }
}

TEST_CASE("Recording request ignores unknown fields but rejects gif bitrate",
          "[recording-request]") {
    SECTION("gif bitrate") {
        auto object = Request("gif");
        object.insert("bitrate_kbps", 1000);
        Invalid(object, "bitrate_kbps");
    }
    SECTION("unknown") {
        auto object = Request("mp4");
        object.insert("extra", 1);
        Valid(object, RecordingRequest::Format::Mp4, 60, 1920, 30000, 0);
    }
}

TEST_CASE("Recording request errors explain the allowed values", "[recording-request]") {
    auto mp4 = Request("mp4");
    mp4.insert(QStringLiteral("fps"), 61);
    const auto fps = ParseRecordingStart(mp4);
    REQUIRE(std::holds_alternative<QString>(fps));
    CHECK(std::get<QString>(fps) == QStringLiteral("fps must be an integer from 1 to 60 for mp4"));

    auto gif = Request("gif");
    gif.insert(QStringLiteral("bitrate_kbps"), 500);
    const auto bitrate = ParseRecordingStart(gif);
    REQUIRE(std::holds_alternative<QString>(bitrate));
    CHECK(std::get<QString>(bitrate) == QStringLiteral("bitrate_kbps applies to mp4 only"));
}
