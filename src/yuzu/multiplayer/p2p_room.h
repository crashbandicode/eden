// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include <QDialog>
#include <QString>

#include "network/p2p/session.h"
#include "yuzu/control_server.h"
#include "yuzu/multiplayer/validation.h"

class QCheckBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTimer;

/// Create or join a decentralized room by an 8-character code (DHT rendezvous + UDP hole punching). The ordinary
/// room transport carries the game: with a multi-member adapter the creator's room is up at once on the shared
/// socket and admits players while seats are free, and this window stays as the host's code panel (code, countdown,
/// players); otherwise the creator hosts a two-member room on the punched port once the other player is verified.
/// Either way the rest of the multiplayer UI works unchanged.
class P2PRoomWindow : public QDialog {
    Q_OBJECT

public:
    explicit P2PRoomWindow(QWidget* parent = nullptr);
    ~P2PRoomWindow() override;

    /// Leave or close (MultiplayerState::OnCloseRoom), GUI thread: when this process hosts a room by code with guests
    /// and has not handed it over yet, hands it over first (Ruling 704) and then leaves and closes it as before, on
    /// its own; true when it took over the close. `state` shows the status texts and is the MultiplayerState.
    static bool HandOverOnClose(QWidget* state);

    /// Fills an empty nickname field from the current Eden user profile's name (NicknameFromProfileName: allowed
    /// characters, cut to 20); leaves a typed nickname alone and the field empty when no valid suggestion remains.
    void SuggestNickname(std::string_view profile_name);

    // room.* on the control socket (Ruling 1328): this window's own buttons, GUI thread. Each returns room.status's
    // result or a ControlServer::RoomRefusal; none opens a modal dialog and none writes the code anywhere.
    /// Create Room (New Code once the hosted room's code expired).
    QJsonObject ControlCreate();
    /// Types `code` into the code field as a paste does, then Join.
    QJsonObject ControlJoin(const QString& code);
    /// Cancel while an attempt is under way; false when none is.
    bool ControlCancel();
    /// What this window (may be null) and the room show; the code only to its creator while it is valid.
    static RoomSnapshot ControlSnapshot(const P2PRoomWindow* window);
    /// The Join button's code rule.
    static bool ControlCodeValid(const QString& code);
    /// In a room or joining one (Leave Room applies).
    static bool ControlInRoom();

signals:
    void SaveConfig();

private:
    void StartHost();
    void StartJoin();
    void CancelSession();
    void SetBusy(bool busy);
    void OnProgress(const Network::P2P::Progress& progress);
    void OnDone(std::optional<Network::P2P::Connection> connection, Network::P2P::Failure failure);
    /// `action` ("join" / "create") names the click in the log line written before each refusal or dialog.
    bool PrepareMember(const char* action);
    static Network::P2P::SessionOptions Options();
    void reject() override;
    /// Ends a session without blocking the UI thread: the worker is joined on a helper thread.
    static void Reap(std::unique_ptr<Network::P2P::Session> old);
    bool StillClosing();
    void CopyCode();
    void ShowCode(bool visible);
    /// Renders the current code snapshot (the hosted hub's, else the session's: code, countdown, refreshing), the
    /// hub's player count, and keeps the copy value.
    void UpdateCodeDisplay();
    /// "Routing for N players in this room" (singular for 1): shown while the engine relays for N >= 1.
    void UpdateRelayStatus();
    /// Shows the panel of the hub this process hosts (also when the window is opened again later).
    void ShowHosting();
    /// The explicit "Hand over room" control (creator with guests; once).
    void StartHandOver();

    Validation validation;
    QLineEdit* nickname = nullptr;
    QLineEdit* code_input = nullptr;
    QLabel* code_label = nullptr;
    QLabel* countdown_label = nullptr;  ///< Seconds left of a rotating code; hidden when the code does not rotate.
    QPushButton* copy_button = nullptr; ///< Copies the shown room code "XXXX-XXXX" to the clipboard.
    QTimer* code_timer = nullptr;       ///< Polls the code snapshot while a created room waits.
    /// The code of the snapshot on screen ("XXXX-XXXX"); the copy button copies exactly this (empty: nothing).
    QString shown_code;
    QLabel* status = nullptr;
    QLabel* relay_status = nullptr; ///< "Routing for N players in this room" (N >= 1).
    QCheckBox* volunteer_box = nullptr; ///< 0.3.2: the volunteering setting (its own item, off by default).
    QTimer* relay_timer = nullptr;
    QPushButton* create_button = nullptr;
    QPushButton* join_button = nullptr;
    QPushButton* cancel_button = nullptr;
    QPushButton* hand_over_button = nullptr; ///< "Hand over room": the creator of a room by code, with guests.
    std::unique_ptr<Network::P2P::Session> session;
    /// Bumped on every start and cancel; queued callbacks of an older attempt are ignored.
    std::uint64_t generation = 0;
    /// For room.status: the session is the creator's; why the last press was held (the log line's word); the last
    /// progress phase and failure (the library's fixed texts).
    bool session_host = false;
    QString hold;
    QString last_progress;
    QString last_failure;
};
