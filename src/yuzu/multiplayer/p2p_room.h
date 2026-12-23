// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <optional>

#include <QDialog>
#include <QString>

#include "network/p2p/session.h"
#include "yuzu/multiplayer/validation.h"

class QLabel;
class QLineEdit;
class QPushButton;
class QTimer;

/// Create or join a decentralized two-player room by an 8-character code (DHT rendezvous + UDP hole punching).
/// On success the ordinary room transport takes over: the creator hosts a two-member room on the punched
/// port and both sides join it, so the rest of the multiplayer UI works unchanged.
class P2PRoomWindow : public QDialog {
    Q_OBJECT

public:
    explicit P2PRoomWindow(QWidget* parent = nullptr);
    ~P2PRoomWindow() override;

signals:
    void SaveConfig();

private:
    void StartHost();
    void StartJoin();
    void CancelSession();
    void SetBusy(bool busy);
    void OnProgress(const Network::P2P::Progress& progress);
    void OnDone(std::optional<Network::P2P::Connection> connection, Network::P2P::Failure failure);
    bool PrepareMember();
    static Network::P2P::SessionOptions Options();
    void reject() override;
    /// Ends a session without blocking the UI thread: the worker is joined on a helper thread.
    static void Reap(std::unique_ptr<Network::P2P::Session> old);
    bool StillClosing();
    void CopyCode();
    void ShowCode(bool visible);
    /// R635: renders the session's current code snapshot (code, countdown, refreshing) and keeps its copy value.
    void UpdateCodeDisplay();

    Validation validation;
    QLineEdit* nickname = nullptr;
    QLineEdit* code_input = nullptr;
    QLabel* code_label = nullptr;
    QLabel* countdown_label = nullptr;  ///< Seconds left of a rotating code; hidden when the code does not rotate.
    QPushButton* copy_button = nullptr; ///< Copies the shown room code "XXXX-XXXX" to the clipboard (R577, R675).
    QTimer* code_timer = nullptr;       ///< Polls the code snapshot while a created room waits.
    /// The code of the snapshot on screen ("XXXX-XXXX"); the copy button copies exactly this (empty: nothing).
    QString shown_code;
    QLabel* status = nullptr;
    QPushButton* create_button = nullptr;
    QPushButton* join_button = nullptr;
    QPushButton* cancel_button = nullptr;
    std::unique_ptr<Network::P2P::Session> session;
    /// Bumped on every start and cancel; queued callbacks of an older attempt are ignored.
    std::uint64_t generation = 0;
};
