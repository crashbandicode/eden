// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "yuzu/foreground_applet.h"

#include <algorithm>
#include <QApplication>
#include <QDateTime>
#include <QDialog>
#include <QJsonArray>
#include "yuzu/control_server.h"

void ForegroundApplet::Show(QWidget* widget, QJsonObject fields, const QStringList& actions,
                            bool accepts_text, Response response) {
    Clear(widget);
    fields.insert(QStringLiteral("since_ms"), QDateTime::currentMSecsSinceEpoch());
    fields.insert(QStringLiteral("since_frame"), frame ? frame() : 0);
    fields.insert(QStringLiteral("actions"), QJsonArray::fromStringList(actions));
    fields.insert(QStringLiteral("accepts_text"), accepts_text);
    entries.push_back({widget, std::move(fields), actions, accepts_text, std::move(response)});
}

void ForegroundApplet::ShowDialog(QDialog* dialog, QJsonObject fields, const QStringList& actions) {
    Show(dialog, std::move(fields), actions, false, [dialog](bool cancel, const auto&) {
        if (cancel) dialog->reject();
        else dialog->accept();
        return QString{};
    });
}

void ForegroundApplet::Clear(QWidget* widget) {
    std::erase_if(entries, [widget](const Entry& entry) {
        return !entry.widget || entry.widget == widget;
    });
}

const ForegroundApplet::Entry* ForegroundApplet::Current() const {
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (it->widget && it->widget->isVisible()) return &*it;
    }
    return nullptr;
}

void ForegroundApplet::SetResponsePending(QWidget* widget, bool pending) {
    for (auto& entry : entries) {
        if (entry.widget == widget) entry.pending = pending;
    }
}

QJsonValue ForegroundApplet::Status() const {
    const auto* current = Current();
    if (!current) return QJsonValue{QJsonValue::Null};
    auto fields = current->fields;
    fields.insert(QStringLiteral("response_pending"), current->pending);
    if (current->pending) {
        fields.insert(QStringLiteral("actions"), QJsonArray{});
        fields.insert(QStringLiteral("accepts_text"), false);
    }
    return fields;
}

QJsonObject ForegroundApplet::Respond(const QJsonObject& params) {
    using CS = ControlServer;
    const auto action = params.value(QStringLiteral("action")).toString();
    const bool cancel = action == QStringLiteral("cancel");
    const bool has_text = params.contains(QStringLiteral("text"));
    if ((!cancel && action != QStringLiteral("ok")) || params.size() != (has_text ? 2 : 1) ||
        (has_text && (cancel || !params.value(QStringLiteral("text")).isString()))) {
        return CS::Error(QStringLiteral("invalid_params"), QStringLiteral("Use action ok or cancel; only ok accepts optional string text"));
    }
    const auto* current = Current();
    if (!current) return CS::Error(QStringLiteral("no_applet"), QStringLiteral("No frontend applet is visible"));
    if (current->pending) return CS::Error(QStringLiteral("busy"), QStringLiteral("Wait for the guest to check or finish the current response"));
    if (!current->actions.contains(action) || (has_text && !current->accepts_text)) {
        return CS::Error(QStringLiteral("applet_response_rejected"), QStringLiteral("Check the applet's actions and accepts_text in status"));
    }
    if (const auto* modal = QApplication::activeModalWidget(); modal && modal != current->widget &&
        !modal->isAncestorOf(current->widget)) {
        return CS::Error(QStringLiteral("modal_active"), QStringLiteral("Another dialog is blocking this applet"));
    }
    // The callback may close its dialog and remove the entry synchronously.
    const auto response = current->response;
    const auto kind = current->fields.value(QStringLiteral("kind"));
    const auto error = response(cancel, has_text ? std::optional{params.value(QStringLiteral("text")).toString()} : std::nullopt);
    if (!error.isEmpty()) return CS::Error(QStringLiteral("applet_response_rejected"), error);
    return CS::Success(QJsonObject{{QStringLiteral("kind"), kind}, {QStringLiteral("action"), action}});
}
