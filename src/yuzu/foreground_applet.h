// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <optional>
#include <vector>
#include <QJsonObject>
#include <QPointer>
#include <QStringList>
#include <QWidget>

class QDialog;

// Owned by the Qt frontend and accessed on the GUI thread, including during nested dialog loops.
class ForegroundApplet : public QObject {
public:
    using Response = std::function<QString(bool cancel, const std::optional<QString>& text)>;
    std::function<qint64()> frame;

    void Show(QWidget* widget, QJsonObject fields, const QStringList& actions, bool accepts_text,
              Response response);
    void ShowDialog(QDialog* dialog, QJsonObject fields, const QStringList& actions);
    void Clear(QWidget* widget);
    void SetResponsePending(QWidget* widget, bool pending);
    QJsonValue Status() const;
    QJsonObject Respond(const QJsonObject& params);

private:
    struct Entry {
        QPointer<QWidget> widget;
        QJsonObject fields;
        QStringList actions;
        bool accepts_text;
        Response response;
        bool pending{};
    };
    const Entry* Current() const;
    std::vector<Entry> entries;
};
