// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <string>
#include <system_error>
#include <thread>

#include <QCheckBox>
#include <QClipboard>
#include <QCoreApplication>
#include <QFont>
#include <QFormLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include "common/logging.h"
#include "core/hle/service/ldn/ldn_backend.h"
#include "core/internal_network/network_interface.h"
#include "core/internal_network/nso_lan.h"
#include "network/p2p/dht_backend.h"
#include "network/p2p/hand_over_swap.h"
#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"
#include "network/p2p/room_code.h"
#include "network/p2p/volunteer.h"
#include "qt_common/config/uisettings.h"
#include "yuzu/multiplayer/message.h"
#include "yuzu/multiplayer/p2p_room.h"
#include "yuzu/multiplayer/state.h"
#include "yuzu/util/clickable_label.h"

import common.fs;
import common.settings;
import network;

namespace P2P = Network::P2P;

namespace {

/// The DHT backend a session with these options uses, for the log ("unavailable" when it is not built in).
std::string_view BackendLabel(const P2P::SessionOptions& options) {
    const auto name = P2P::ResolveDhtBackend(options.dht_backend);
    return name.empty() ? std::string_view{"unavailable"} : name;
}

std::string DottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

// --- planned hand-over (Ruling 704) ---------------------------------------------------------------------------------

/// The creator's hand-over text, in place of the room-code line while it applies (GUI thread only).
QString g_hand_over_text;
/// A creator's hand-over runs on a helper thread (the control or a close); the control is offered once.
std::atomic<bool> g_handing_over{false};
std::atomic<bool> g_room_closing{false};
/// The last hand-over cancelled before Retire (CreatorHandOver::Cancelled): the room and its creator stay.
std::atomic<bool> g_hand_over_kept{false};
/// The pair engine of the room by code this process has joined as a guest (GUI thread only); the relay status reads it.
std::weak_ptr<P2P::CodeRoomPairs> g_guest_pairs;

void HandOverLogLine(const std::string& line) {
    LOG_INFO(Network, "{}", line);
}

/// Shows a hand-over text: the creator's in the room window's status line, every text in the status bar. Texts 4, 6
/// and NobodyFits give way to the usual line after three seconds. Any thread.
void ShowHandOverText(QPointer<QWidget> owner, P2P::HandOverText text) {
    QMetaObject::invokeMethod(
        QCoreApplication::instance(),
        [owner, text] {
            const auto line = QString::fromUtf8(P2P::HandOverTextOf(text));
            const bool brief = text == P2P::HandOverText::NotReady || text == P2P::HandOverText::NewHost ||
                               text == P2P::HandOverText::NobodyFits;
            if (text != P2P::HandOverText::YouHost && text != P2P::HandOverText::NewHost) {
                g_hand_over_text = line;
                if (brief) {
                    QTimer::singleShot(3000, QCoreApplication::instance(), [line] {
                        if (g_hand_over_text == line) {
                            g_hand_over_text.clear();
                        }
                    });
                }
            }
            if (auto* state = qobject_cast<MultiplayerState*>(owner.data())) {
                state->GetStatusText()->setText(line);
                if (brief) {
                    QPointer<MultiplayerState> later{state};
                    QTimer::singleShot(3000, state, [later] {
                        if (later) {
                            later->UpdateNotificationStatus();
                        }
                    });
                }
            }
        },
        Qt::QueuedConnection);
}

/// A guest of a room by code: follows every change of the host for the member's whole stay (Ruling 704).
void FollowRoomHandOver(std::shared_ptr<P2P::CodeRoomPairs> pairs, P2P::SessionOptions options,
                        std::shared_ptr<P2P::StepTimeline> timeline, std::string nick, QPointer<QWidget> owner) {
    try {
        std::thread([engine = std::move(pairs), follow = std::move(options), marks = std::move(timeline),
                     name = std::move(nick), owner] {
            auto room = Network::GetRoom().lock();
            auto member = Network::GetRoomMember().lock();
            if (!room || !member) {
                return;
            }
            P2P::FollowHandOvers(*room, member, engine, follow, marks, name, HandOverLogLine,
                                 [owner](P2P::HandOverText text) { ShowHandOverText(owner, text); });
        }).detach();
    } catch (const std::system_error&) {
        LOG_WARNING(Network, "P2P: no thread to follow a hand-over");
    }
}

} // namespace

P2PRoomWindow::P2PRoomWindow(QWidget* parent)
    : QDialog(parent, Qt::WindowTitleHint | Qt::WindowCloseButtonHint | Qt::WindowSystemMenuHint) {
    setWindowTitle(tr("Direct Connection (P2P)"));
    setMinimumWidth(420);

    auto* layout = new QVBoxLayout(this);

    // Multi-member builds admit up to HubCapacity players, the creator included.
    const int others = P2P::HubAvailable() ? static_cast<int>(P2P::HubCapacity) - 1 : 1;
    auto* explain = new QLabel(
        tr("Play with up to %n other person(s) without a room server. One player creates a room and "
           "tells the others the 8-character code (like ABCD-1234); they join with it. The connections are "
           "made directly between the computers.", nullptr, others),
        this);
    explain->setWordWrap(true);
    layout->addWidget(explain);

    auto* form = new QFormLayout;
    nickname = new QLineEdit(this);
    nickname->setValidator(validation.GetNickname());
    nickname->setText(QString::fromStdString(UISettings::values.multiplayer_nickname.GetValue()));
    form->addRow(tr("Nickname"), nickname);
    layout->addLayout(form);

    create_button = new QPushButton(tr("Create Room"), this);
    layout->addWidget(create_button);

    code_label = new QLabel(this);
    QFont big = code_label->font();
    big.setPointSize(big.pointSize() * 2);
    big.setBold(true);
    code_label->setFont(big);
    code_label->setAlignment(Qt::AlignCenter);
    code_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    // A copy button next to the code. It copies the shown "XXXX-XXXX" and never logs it.
    copy_button = new QPushButton(tr("Copy"), this);
    copy_button->setToolTip(tr("Copy the room code to the clipboard"));
    // The seconds left of a rotating code, under the code like an authenticator app.
    countdown_label = new QLabel(this);
    countdown_label->setAlignment(Qt::AlignCenter);
    auto* code_column = new QVBoxLayout;
    code_column->addWidget(code_label);
    code_column->addWidget(countdown_label);
    auto* code_row = new QHBoxLayout;
    code_row->addStretch(1);
    code_row->addLayout(code_column);
    code_row->addWidget(copy_button);
    code_row->addStretch(1);
    layout->addLayout(code_row);
    code_timer = new QTimer(this);
    code_timer->setInterval(250);
    connect(code_timer, &QTimer::timeout, this, &P2PRoomWindow::UpdateCodeDisplay);
    ShowCode(false);

    auto* join_row = new QHBoxLayout;
    code_input = new QLineEdit(this);
    code_input->setPlaceholderText(tr("Room code (XXXX-XXXX)"));
    // The field keeps the whole edit as typed, with ASCII a-z upper-cased; nothing is stripped or truncated, so
    // invalid text stays for the error on Join. When an edit that added text (typing, paste) makes the field an
    // accepted code, the adapter's display form "XXXX-XXXX" replaces it. A deletion never reformats, so backspace over
    // the hyphen works. The rule is P2P::RoomCodeEntryText (unit-tested); Qt holds no alphabet. textChanged covers
    // typing, paste and accessibility tools; the guard stops the re-set text from re-entering.
    connect(code_input, &QLineEdit::textChanged, this,
            [this, reformatting = false, previous_size = qsizetype{0}](const QString& text) mutable {
                if (reformatting) {
                    return;
                }
                const bool grew = text.size() > previous_size;
                const QString entry = QString::fromStdString(P2P::RoomCodeEntryText(text.toStdString(), grew));
                if (entry != text) {
                    // Same length (upper case only): keep the cursor where it was; a reformatted code ends there.
                    const int cursor = entry.size() == text.size() ? code_input->cursorPosition()
                                                                   : static_cast<int>(entry.size());
                    reformatting = true;
                    code_input->setText(entry);
                    code_input->setCursorPosition(cursor);
                    reformatting = false;
                }
                previous_size = entry.size();
            });
    join_button = new QPushButton(tr("Join"), this);
    join_row->addWidget(code_input, 1);
    join_row->addWidget(join_button);
    layout->addLayout(join_row);

    status = new QLabel(this);
    status->setWordWrap(true);
    layout->addWidget(status);

    // Shown only while this member lets others connect through it (setting on) and relays for at least one player.
    relay_status = new QLabel(this);
    relay_status->setVisible(false);
    layout->addWidget(relay_status);
    relay_timer = new QTimer(this);
    relay_timer->setInterval(1000);
    connect(relay_timer, &QTimer::timeout, this, &P2PRoomWindow::UpdateRelayStatus);
    relay_timer->start();

    // 0.3.2: volunteering, its own item, off by default; separate from in-room routing (which needs no setting).
    // Name and text come from the one place (Volunteering::SettingName / SettingText). The choice applies at once:
    // on starts the volunteer while Eden is open, off stops it in the same pass.
    volunteer_box = new QCheckBox(QString::fromUtf8(P2P::Volunteering::SettingName), this);
    volunteer_box->setChecked(UISettings::values.multiplayer_p2p_volunteer.GetValue());
    volunteer_box->setEnabled(P2P::VolunteeringAvailable());
    layout->addWidget(volunteer_box);
    auto* volunteer_text = new QLabel(
        QStringLiteral("<small>%1</small>").arg(QString::fromUtf8(P2P::Volunteering::SettingText).toHtmlEscaped()),
        this);
    volunteer_text->setWordWrap(true);
    layout->addWidget(volunteer_text);
    connect(volunteer_box, &QCheckBox::toggled, this, [this](bool on) {
        UISettings::values.multiplayer_p2p_volunteer = on;
        P2P::SetVolunteering(on);
        LOG_INFO(Network, "P2P: volunteering {}", on ? "on" : "off");
        emit SaveConfig();
    });

    auto* privacy = new QLabel(
        tr("<small>Privacy: creating or joining a room publishes your public IP address and "
           "port on the BitTorrent DHT, where anyone who looks up the code can see them. The "
           "room code changes regularly; the previous code keeps working for a short time "
           "after it changes, and the room admits up to %n player(s). Joining fails if one side "
           "has symmetric NAT and the other has symmetric or port-restricted NAT.</small>", nullptr, others),
        this);
    privacy->setWordWrap(true);
    layout->addWidget(privacy);

    // Only builds configured with EDEN_P2P_ALLOW_JECH_ONLY=ON lack mainline; say so instead of hiding it.
    if (!P2P::MainlineDhtAvailable()) {
        auto* fallback = new QLabel(
            tr("<small><b>This build lacks the mainline DHT backend.</b> Rooms use the older, slower "
               "DHT node and can take much longer to connect.</small>"),
            this);
        fallback->setWordWrap(true);
        layout->addWidget(fallback);
    }

    // The creator of a room by code with guests may hand the room over to them before leaving (leaving or closing
    // the room does the same on its own); SSC's wording.
    hand_over_button = new QPushButton(tr("Hand over room"), this);
    hand_over_button->setVisible(false);
    connect(hand_over_button, &QPushButton::clicked, this, &P2PRoomWindow::StartHandOver);

    cancel_button = new QPushButton(tr("Cancel"), this);
    cancel_button->setEnabled(false);
    auto* buttons = new QHBoxLayout;
    buttons->addWidget(hand_over_button);
    buttons->addStretch(1);
    buttons->addWidget(cancel_button);
    layout->addLayout(buttons);

    connect(create_button, &QPushButton::clicked, this, &P2PRoomWindow::StartHost);
    connect(join_button, &QPushButton::clicked, this, &P2PRoomWindow::StartJoin);
    connect(code_input, &QLineEdit::returnPressed, this, &P2PRoomWindow::StartJoin);
    connect(cancel_button, &QPushButton::clicked, this, &P2PRoomWindow::CancelSession);
    connect(copy_button, &QPushButton::clicked, this, &P2PRoomWindow::CopyCode);

    // The code label, the status line (the host's line carries the code) and the code field never reach the control
    // socket's ui.tree (Ruling 1328); room.code hands the code to the room's creator instead.
    code_label->setProperty("edenControlSecret", true);
    status->setProperty("edenControlSecret", true);
    code_input->setProperty("edenControlSecret", true);

    if (P2P::ActiveHub()) {
        ShowHosting(); // opened again while this process hosts a room
    }
}

void P2PRoomWindow::UpdateRelayStatus() {
    const auto pairs = g_guest_pairs.lock();
    const auto relayed = pairs ? pairs->RelayingFor() : 0u;
    const bool show = relayed >= 1; // in-room routing needs no setting (R1241)
    relay_status->setVisible(show);
    if (show) {
        relay_status->setText(relayed == 1 ? tr("Routing for 1 player in this room")
                                           : tr("Routing for %1 players in this room").arg(relayed));
    }
}

void P2PRoomWindow::ShowHosting() {
    create_button->setEnabled(false);
    join_button->setEnabled(false);
    code_input->setEnabled(false);
    nickname->setEnabled(false);
    cancel_button->setEnabled(false);
    ShowCode(true);
}

void P2PRoomWindow::ShowCode(bool visible) {
    code_label->setVisible(visible);
    copy_button->setVisible(visible);
    copy_button->setText(tr("Copy"));
    if (visible) {
        UpdateCodeDisplay();
        code_timer->start();
    } else {
        code_timer->stop();
        code_label->clear();
        countdown_label->clear();
        countdown_label->setVisible(false);
        shown_code.clear();
    }
}

void P2PRoomWindow::UpdateCodeDisplay() {
    // One snapshot: what is drawn and what the copy button copies come from it together.
    const auto hub = P2P::ActiveHub();
    const auto shown = hub ? hub->Display() : session ? session->CodeDisplaySnapshot() : P2P::CodeDisplay{};
    if (hub) {
        // The host's line, as SSC words it: waiting for players, then players in the room out of the capacity.
        const auto seats = hub->Seats();
        hand_over_button->setVisible(seats.members >= 2 && !g_handing_over.load() &&
                                     hub->CanHandOver());
        const QString tail = seats.members <= 1
                                 ? tr("waiting for players")
                                 : QStringLiteral("%1/%2").arg(seats.members).arg(seats.capacity);
        if (!g_hand_over_text.isEmpty()) {
            status->setText(g_hand_over_text); // the hand-over's line replaces the code line while it applies
        } else if (!hub->AdmitsNewPlayers()) {
            // A handed-over room keeps its members and admits nobody new (Ruling 710): no code, no New Code.
            create_button->setText(tr("Create Room"));
            create_button->setEnabled(false);
            status->setText(tr("Room by code · %1").arg(tail));
        } else if (hub->Admission() == P2P::HubAdmission::Ended) {
            status->setText(tr("The code expired. Players in the room stay; create a new code to admit more."));
            create_button->setText(tr("New Code"));
            create_button->setEnabled(true);
        } else {
            create_button->setText(tr("New Code"));
            create_button->setEnabled(hub->CanRequestCode());
            // SSC's host line: "Room code: XXXX-XXXX · 4:59 · waiting for players", then "· n/8".
            if (shown.HasCode()) {
                const QString code = QString::fromStdString(shown.shown);
                status->setText(shown.remaining_seconds
                                    ? tr("Room code: %1 · %2 · %3")
                                          .arg(code, QString::fromStdString(
                                                         P2P::CountdownText(*shown.remaining_seconds)),
                                               tail)
                                    : tr("Room code: %1 · %2").arg(code, tail));
            } else {
                status->setText(tr("Refreshing code... · %1").arg(tail));
            }
        }
    } else if (code_timer->isActive() && !session) {
        ShowCode(false); // the hosted room has closed
        hand_over_button->setVisible(false);
        g_hand_over_text.clear();
        create_button->setText(tr("Create Room"));
        SetBusy(false);
        return;
    }
    if (shown.HasCode()) {
        // The adapter's display form "XXXX-XXXX" is drawn and copied as is.
        const auto code = QString::fromStdString(shown.shown);
        const bool fresh = code != shown_code;
        code_label->setText(code);
        shown_code = code;
        copy_button->setEnabled(true);
        if (fresh && session) {
            session->Timeline()->Mark("code_shown", "ui"); // timing: a new code is on screen
        }
        if (shown.remaining_seconds) {
            countdown_label->setText(tr("New code in %1").arg(QString::fromStdString(
                P2P::CountdownText(*shown.remaining_seconds))));
        }
        // A hosted room by code carries the countdown in its status line (SSC's single line).
        countdown_label->setVisible(!hub && shown.remaining_seconds.has_value());
        return;
    }
    // Refreshing: the next code is not ready to be shared yet. Inactive: the room no longer takes a code.
    code_label->setText(shown.state == P2P::CodeDisplay::State::Refreshing ? tr("Refreshing code...")
                                                                            : QString{});
    shown_code.clear();
    copy_button->setEnabled(false);
    countdown_label->setVisible(false);
}

void P2PRoomWindow::CopyCode() {
    if (shown_code.isEmpty()) {
        return;
    }
    QGuiApplication::clipboard()->setText(shown_code);
    copy_button->setText(tr("Copied"));
    QPointer<QPushButton> button{copy_button};
    QTimer::singleShot(1500, this, [button] {
        if (button) {
            button->setText(QObject::tr("Copy"));
        }
    });
}

namespace {
// Sessions being closed on a helper thread. A new attempt waits for zero: only one DHT socket may be open.
std::atomic<int> g_closing{0};
} // namespace

void P2PRoomWindow::Reap(std::unique_ptr<P2P::Session> old) {
    if (!old) {
        return;
    }
    old->Cancel();
    ++g_closing;
    try {
        // The worker notices the cancel within one loop pass (DNS is bounded); its late callbacks find a
        // newer generation, or no window, and are dropped.
        std::thread([s = std::move(old)]() mutable {
            s.reset();
            --g_closing;
        }).detach();
    } catch (const std::system_error&) {
        // No thread available: the lambda (holding the session) was destroyed with the failed constructor,
        // which already joined the worker here.
        --g_closing;
    }
}

bool P2PRoomWindow::StillClosing() {
    if (g_closing.load() == 0) {
        return false;
    }
    hold = QStringLiteral("closing");
    status->setText(tr("Closing the previous attempt. Try again in a moment."));
    return true;
}

void P2PRoomWindow::StartHandOver() {
    const auto hub = P2P::ActiveHub();
    auto member = Network::GetRoomMember().lock();
    if (!hub || !member || g_room_closing.load() || !hub->CanHandOver() || g_handing_over.exchange(true)) {
        return;
    }
    hand_over_button->setVisible(false);
    QPointer<QWidget> owner{parentWidget()};
    try {
        std::thread([hub, member, owner] {
            const auto result = P2P::HandOverRoom(hub, member, HandOverLogLine,
                                                  [owner](P2P::HandOverText text) { ShowHandOverText(owner, text); });
            g_hand_over_kept.store(result == P2P::CreatorHandOver::Cancelled);
            g_handing_over.store(false);
        }).detach();
    } catch (const std::system_error&) {
        g_handing_over.store(false);
    }
}

bool P2PRoomWindow::HandOverOnClose(QWidget* state) {
    if (g_room_closing.load()) {
        return true;
    }
    const auto hub = P2P::ActiveHub();
    auto member = Network::GetRoomMember().lock();
    auto room = Network::GetRoom().lock();
    if (!member || !room || (!hub && !member->IsCodeRoomMember() && !member->CodeSwapRunning())) {
        return false;
    }
    if (g_room_closing.exchange(true)) {
        return true;
    }
    // Remember an in-flight request even if it finishes before the close worker runs.
    const bool joining = g_handing_over.load();
    const bool startable = !joining && hub && hub->CanHandOver() && member->GetMemberCount() >= 2;
    ++g_closing; // a new room waits until this one is closed
    QPointer<QWidget> owner{state};
    try {
        std::thread([hub, member, room, owner, startable, joining] {
            bool kept = false;
            if (startable && !g_handing_over.exchange(true)) {
                const auto result = P2P::HandOverRoom(
                    hub, member, HandOverLogLine,
                    P2P::LeaveStatus([owner](P2P::HandOverText text) { ShowHandOverText(owner, text); }));
                kept = P2P::LeaveKeepsRoom(result);
                g_hand_over_kept.store(kept);
                g_handing_over.store(false);
            } else if (joining || startable || g_handing_over.load()) {
                // The control's hand-over is under way: the close waits for it, at most the window.
                kept = P2P::KeepAfterConcurrentHandOver(hub, g_handing_over, g_hand_over_kept) &&
                       P2P::LeaveKeepsRoom(P2P::CreatorHandOver::Cancelled);
            }
            // R48: Leave leaves. Whatever the hand-over ended in (LeaveKeepsRoom), the room closes for everyone with the
            // normal notice; a cancelled hand-over keeps a room only from the hand-over control (R837 2(c)).
            if (!kept) {
                member->SendLdnGoodbye(); // a committed hand-over already sent it (its commit): nothing is left
                member->Leave();
                if (room->GetState() == Network::Room::State::Open) {
                    room->Destroy();
                }
            }
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [owner, kept] {
                    if (!kept) {
                        g_hand_over_text.clear(); // a kept room shows the "not ready" text until its next status
                    }
                    --g_closing;
                    g_room_closing.store(false);
                    if (kept) {
                        LOG_DEBUG(Frontend, "Kept the room by code after a cancelled hand-over");
                    } else {
                        LOG_DEBUG(Frontend, "Closed the room by code after its hand-over");
                    }
                    if (auto* multiplayer = qobject_cast<MultiplayerState*>(owner.data())) {
                        multiplayer->UpdateNotificationStatus();
                    }
                },
                Qt::QueuedConnection);
        }).detach();
    } catch (const std::system_error&) {
        --g_closing;
        g_room_closing.store(false);
        return false;
    }
    return true;
}

P2PRoomWindow::~P2PRoomWindow() {
    ++generation;
    Reap(std::move(session));
}

void P2PRoomWindow::reject() {
    CancelSession();
    QDialog::reject();
}

void P2PRoomWindow::SetBusy(bool busy) {
    create_button->setEnabled(!busy);
    join_button->setEnabled(!busy);
    code_input->setEnabled(!busy);
    nickname->setEnabled(!busy);
    cancel_button->setEnabled(busy);
}

void P2PRoomWindow::CancelSession() {
    ++generation; // queued progress/done of the cancelled attempt are now ignored
    if (session) {
        Reap(std::move(session));
        LOG_INFO(Network, "P2P: cancelled");
    }
    ShowCode(false);
    status->setText(tr("Cancelled."));
    SetBusy(false);
}

void P2PRoomWindow::SuggestNickname(std::string_view profile_name) {
    if (!nickname->text().isEmpty()) {
        return;
    }
    const auto suggested = Network::P2P::NicknameFromProfileName(profile_name);
    if (suggested.empty()) {
        return;
    }
    nickname->setText(QString::fromStdString(suggested));
    LOG_INFO(Network, "P2P: nickname filled from the user profile");
}

bool P2PRoomWindow::PrepareMember(const char* action) {
    // One line before each refusal or dialog, so a held click is told apart from a network failure in the log.
    if (!nickname->hasAcceptableInput()) {
        // The status line with the field focused, not a modal box: a box behind a game window was never seen.
        LOG_INFO(Network, "P2P: {} held: nickname", action);
        hold = QStringLiteral("nickname");
        status->setText(tr("Enter a nickname (4–20 characters)"));
        nickname->setFocus();
        return false;
    }
    // R761: exact, not inferred from a DHT timeout. Once installed, the automatic transport stays for the session.
    if (Service::LDN::LanOnlineBypassesRoom(Settings::values.ldn_mitm.GetValue(),
                                            Network::NsoLan::GetAutomaticTransport() != nullptr)) {
        LOG_INFO(Network, "P2P: {} held: LAN Online", action);
        hold = QStringLiteral("lan_online");
        status->setText(tr("LAN Online is on. Turn it off in Eden's settings and restart Eden to use a room code."));
        return false;
    }
    if (!Network::GetSelectedNetworkInterface()) {
        LOG_INFO(Network, "P2P: {} held: interface", action);
        hold = QStringLiteral("interface");
        NetworkMessage::ErrorManager::ShowError(
            NetworkMessage::ErrorManager::NO_INTERFACE_SELECTED);
        return false;
    }
    if (const auto member = Network::GetRoomMember().lock()) {
        if (member->GetState() == Network::RoomMember::State::Joining) {
            LOG_INFO(Network, "P2P: {} held: still joining", action);
            hold = QStringLiteral("joining");
            return false;
        }
        if (member->IsConnected()) {
            LOG_INFO(Network, "P2P: {} held: in a room (confirm)", action);
            auto* state = qobject_cast<MultiplayerState*>(parentWidget());
            if (state == nullptr || !state->OnCloseRoom()) {
                LOG_INFO(Network, "P2P: {} held: in a room (kept)", action);
                hold = QStringLiteral("in_room");
                return false;
            }
        }
    }
    UISettings::values.multiplayer_nickname = nickname->text().toStdString();
    emit SaveConfig();
    return true;
}

P2P::SessionOptions P2PRoomWindow::Options() {
    // Defaults: the public BitTorrent bootstrap routers, a local port chosen by the OS.
    P2P::SessionOptions options;
    options.ApplyTestEnvironment();
    // 0.3.2 (Ruling 1289 C2): a room by code admits through a member and through an outside volunteer, both sides.
    options.OfferCodeRoomAdmission();
    // Persistent routing state: its own setting, default on. The path is only computed here; the file is
    // read and replaced on the P2P worker. EDEN_P2P_COLD=1 (ApplyTestEnvironment) always wins over the setting.
    if (UISettings::values.multiplayer_p2p_routing_cache.GetValue()) {
        options.routing_store = P2P::ProcessRoutingStore(
            Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / std::string{P2P::RoutingFileName});
    }
    // Product-clock step marks: a step name and elapsed ms only.
    options.on_mark = [](std::string_view step, std::uint64_t ms, std::string_view source) {
        LOG_INFO(Network, "P2P mark step={} ms={} src={}", step, ms, source);
    };
    // The library's event lines (as Android logs them): endpoints appear only as keyed tags, never in plain form.
    const auto t0 = std::chrono::steady_clock::now();
    options.trace = [t0](const std::string& line) {
        const auto t =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
        LOG_INFO(Network, "P2P trace t={} wall={} {}", t, wall, line);
    };
    return options;
}

void P2PRoomWindow::StartHost() {
    hold.clear();
    if (const auto hub = P2P::ActiveHub()) {
        if (!hub->AdmitsNewPlayers()) {
            return; // a handed-over room takes no new players (Ruling 710)
        }
        // "New Code": a present host asks the existing room for a fresh code; members stay.
        hub->RequestReopen();
        create_button->setEnabled(false);
        status->setText(tr("Refreshing code..."));
        return;
    }
    if (session || StillClosing() || !PrepareMember("create")) {
        return;
    }
    session_host = true;
    last_progress.clear();
    last_failure.clear();
    QPointer<P2PRoomWindow> self{this};
    const auto gen = ++generation;
    const auto options = Options();
    LOG_INFO(Network, "P2P: creating a room backend={}", BackendLabel(options));
    session = P2P::Session::Host(
        options,
        [self, gen](const P2P::Progress& p) {
            QMetaObject::invokeMethod(
                QCoreApplication::instance(), [self, gen, p] { if (self && self->generation == gen) self->OnProgress(p); },
                Qt::QueuedConnection);
        },
        [self, gen](std::optional<P2P::Connection> c, P2P::Failure f) {
            // Shared: the queued call must stay copyable, and the connection is move-only.
            auto held = std::make_shared<std::optional<P2P::Connection>>(std::move(c));
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, gen, held, f] { if (self && self->generation == gen) self->OnDone(std::move(*held), f); },
                Qt::QueuedConnection);
        });
    // The code arrives through the snapshot (Refreshing until the secure room's first acknowledged code); a
    // failed start is reported by OnDone.
    ShowCode(true); // shows the session's code snapshot and follows it
    status->setText(P2P::HubAvailable() ? tr("Tell the other players this code.")
                                         : tr("Tell the other player this code."));
    SetBusy(true);
}

void P2PRoomWindow::StartJoin() {
    if (session) {
        return;
    }
    hold.clear();
    // SSC's texts; an empty field asks for the code, anything else invalid asks for the 8-character code.
    if (code_input->text().trimmed().isEmpty()) {
        hold = QStringLiteral("invalid_code");
        status->setText(tr("Enter the room code"));
        return;
    }
    if (!P2P::NormalizeRoomCode(code_input->text().toStdString())) {
        hold = QStringLiteral("invalid_code");
        status->setText(QString::fromUtf8(P2P::Describe(P2P::Failure::InvalidCode)));
        return;
    }
    if (StillClosing() || !PrepareMember("join")) {
        return;
    }
    session_host = false;
    last_progress.clear();
    last_failure.clear();
    QPointer<P2PRoomWindow> self{this};
    const auto gen = ++generation;
    const auto options = Options();
    LOG_INFO(Network, "P2P: joining a room backend={}", BackendLabel(options));
    session = P2P::Session::Join(
        code_input->text().toStdString(), options,
        [self, gen](const P2P::Progress& p) {
            QMetaObject::invokeMethod(
                QCoreApplication::instance(), [self, gen, p] { if (self && self->generation == gen) self->OnProgress(p); },
                Qt::QueuedConnection);
        },
        [self, gen](std::optional<P2P::Connection> c, P2P::Failure f) {
            // Shared: the queued call must stay copyable, and the connection is move-only.
            auto held = std::make_shared<std::optional<P2P::Connection>>(std::move(c));
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, gen, held, f] { if (self && self->generation == gen) self->OnDone(std::move(*held), f); },
                Qt::QueuedConnection);
        });
    SetBusy(true);
}

void P2PRoomWindow::OnProgress(const P2P::Progress& p) {
    if (!session) {
        return;
    }
    QString text = QString::fromUtf8(P2P::Describe(p.phase));
    last_progress = text;
    if (p.phase == P2P::Phase::JoiningDht) {
        text += tr(" (%n node(s))", nullptr, p.dht_nodes);
    }
    if (p.phase == P2P::Phase::WaitingForPeer || p.phase == P2P::Phase::Punching) {
        text += tr("\nYour network: %1").arg(QString::fromUtf8(P2P::ToString(p.local_nat)));
    }
    status->setText(text);
    LOG_DEBUG(Network, "P2P: {} nodes={} samples={} nat={} candidates={}", P2P::Describe(p.phase),
              p.dht_nodes, p.nat_samples, P2P::ToString(p.local_nat), p.candidates);
}

void P2PRoomWindow::OnDone(std::optional<P2P::Connection> connection, P2P::Failure failure) {
    session.reset();
    ShowCode(false);
    SetBusy(false);
    if (!connection) {
        last_failure = QString::fromUtf8(P2P::Describe(failure));
        status->setText(QString::fromUtf8(P2P::Describe(failure)));
        LOG_WARNING(Network, "P2P: failed: {}", P2P::Describe(failure));
        return;
    }
    LOG_INFO(Network, "P2P: connected as {} local_nat={} peer_nat={} punch_ms={}",
             connection->role == P2P::Role::Host ? "host" : "guest",
             P2P::ToString(connection->local_nat), P2P::ToString(connection->peer_nat),
             connection->punch_ms);
    status->setText(tr("Direct path verified. Joining the room..."));

    const auto nick = nickname->text().toStdString();
    // The room password is the session's own (the adapter's password exporter): never typed, shown or logged. Eden
    // passes it to Create and Join below and wipes its copies once they are handed over.
    // Shared, so the copyable task below can carry the move-only connection (it owns the adapter's socket until
    // the room or the member adopts it). Destroying the last copy closes a socket nobody adopted.
    const auto c = std::make_shared<P2P::Connection>(std::move(*connection));
    connection->WipeRoomPassword();
    if (c->role == P2P::Role::Host && c->hub) {
        // Multi-member room: the hub owns the socket's datagrams first and admits each member by its seat's proof.
        // Only the local creator joins by password, over loopback.
        auto room = Network::GetRoom().lock();
        if (!room || !room->SetCodeRoomGate(c->hub) ||
            !room->SetAllowedPeers({{"127.0.0.1", 0}})) {
            NetworkMessage::ErrorManager::ShowError(NetworkMessage::ErrorManager::COULD_NOT_CREATE_ROOM);
            c->hub.reset(); // the last reference closes the hub
            c->WipeRoomPassword();
            return;
        }
        room->SetRawIntercept(c->hub->MakeIntercept());
        if (!room->Create("Room by code", "", "", c->local_port, c->room_password, c->capacity, nick, {}, {},
                          std::move(c->socket))) {
            room->ClearRawIntercept();
            NetworkMessage::ErrorManager::ShowError(NetworkMessage::ErrorManager::COULD_NOT_CREATE_ROOM);
            LOG_ERROR(Network, "P2P: could not create the room on the hub's port");
            c->hub.reset(); // the last reference closes the hub
            c->WipeRoomPassword();
            return;
        }
        P2P::SetActiveHub(c->hub);
    } else if (c->role == P2P::Role::Host) {
        if (auto room = Network::GetRoom().lock()) {
            // Event hand-off: answer the peer's late PROBEs on the punched port. The responder ends on its
            // own lifetime (10 s, wiped on the room's service loop) or at Destroy.
            if (c->responder) {
                room->SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c->responder));
            }
            // Admit only the verified peer's punched tuple and our own local member, before the password. The
            // room adopts the adapter's socket; a failed Create closes it.
            if (!room->SetAllowedPeers({{DottedIp(c->peer.ip), c->peer.port}, {"127.0.0.1", 0}}) ||
                !room->Create("Direct connection", "", "", c->local_port, c->room_password, 2, nick, {}, {},
                              std::move(c->socket))) {
                room->ClearRawIntercept(); // never left pending for a later ordinary room
                NetworkMessage::ErrorManager::ShowError(
                    NetworkMessage::ErrorManager::COULD_NOT_CREATE_ROOM);
                LOG_ERROR(Network, "P2P: could not create the room on the punched port");
                c->WipeRoomPassword();
                return;
            }
        }
    }
    // Join off the GUI thread: the ENet connect blocks for up to several seconds.
    (void)QtConcurrent::run([c, nick]() {
        auto member = Network::GetRoomMember().lock();
        if (!member) {
            c->WipeRoomPassword();
            return;
        }
        if (c->role == P2P::Role::Host) {
            if (c->hub) {
                // R1250 A: the creator's own messages go to its pair engine first once a guest agreed creator links
                // (none: the room carries them as before).
                P2P::AttachCreatorPairs(member, c->hub);
                member->Join(nick, "127.0.0.1", c->local_port, 0, Network::NoPreferredIP,
                             c->room_password, "", {}, [hub = c->hub](u16 port) {
                                 return hub->BindCreator(port);
                             });
            } else {
                member->Join(nick, "127.0.0.1", c->local_port, 0, Network::NoPreferredIP,
                         c->room_password);
            }
        } else {
            // From the punched port (the adapter's own socket, adopted) to the peer's punched endpoint. ENet
            // retransmits its connect for several seconds, which covers the moment the host takes to create its
            // room.
            const auto ip = DottedIp(c->peer.ip);
            if (c->prover) {
                // Multi-member room: answer the host's per-seat challenge; traffic from anyone but the host
                // (late DHT or rendezvous datagrams) never reaches ENet.
                member->SetCodeRoomProver(c->prover, c->local_report);
                member->SetCodeRoomCapacity(c->capacity); // the early control cap (R744)
                if (c->pairs) {
                    // In-room forwarding is always offered; there is no setting for it (R1241).
                    c->pairs->SetRelayConsentSource([] { return true; });
                    // With pairs: the same demux, plus direct paths to the other guests.
                    P2P::AttachCodeRoomPairs(member, c->pairs, c->peer);
                } else {
                    member->SetRawIntercept(P2P::MakeGuestDemux(c->peer));
                }
            } else if (c->responder) {
                member->SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c->responder));
            }
            member->Join(nick, ip.c_str(), c->peer.port, c->local_port, Network::NoPreferredIP,
                         c->room_password, "", std::move(c->socket));
        }
        c->WipeRoomPassword();
        // The room admitted both players (timing mark only; the room UI follows its own signals).
        if (c->timeline) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (std::chrono::steady_clock::now() < until && member->IsConnected()) {
                const auto state = member->GetState();
                if ((state == Network::RoomMember::State::Joined ||
                     state == Network::RoomMember::State::Moderator) &&
                    member->GetMemberCount() >= 2) {
                    c->timeline->MarkOnce("room_admitted", "room");
                    P2P::SetGameplayTimeline(c->timeline);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
    });
    if (c->role != P2P::Role::Host && c->pairs) {
        g_guest_pairs = c->pairs;
        // A guest of a room by code takes the room over, or follows whoever does, if its creator hands it over.
        FollowRoomHandOver(c->pairs, Options(), c->timeline, nick, QPointer<QWidget>{parentWidget()});
    }
    // The room now owns the join. Closing via reject() would display a cancellation
    // on the next open even after successful admission. Ignore late progress too.
    ++generation;
    status->clear();
    if (c->hub) {
        // The host keeps this window as the room's code panel: the code, its countdown and the player count.
        ShowHosting();
        return;
    }
    QDialog::accept();
}

// --- room.* on the control socket (Ruling 1328) ---------------------------------------------------------------------
// The buttons' own functions on the GUI thread. They return at once: the attempt runs on the session's worker and
// room.status follows it. The code is only read from the snapshot and handed to the caller; nothing here logs it.

QJsonObject P2PRoomWindow::ControlCreate() {
    // While this window hosts a room the button reads New Code; it asks the room for a fresh code.
    const bool new_code = P2P::ActiveHub() != nullptr;
    if (!new_code) {
        // The button's two modal dialogs are refused here instead: no interface selected; leave the current room?
        if (!Network::GetSelectedNetworkInterface()) {
            hold = QStringLiteral("interface");
            return ControlServer::RoomRefusal(hold);
        }
        if (ControlInRoom()) {
            hold = QStringLiteral("in_room");
            return ControlServer::RoomRefusal(hold);
        }
    }
    StartHost();
    if (!hold.isEmpty() || (!new_code && !session)) {
        return ControlServer::RoomRefusal(hold);
    }
    return ControlServer::Success(ControlServer::RoomStatus(ControlSnapshot(this)));
}

QJsonObject P2PRoomWindow::ControlJoin(const QString& code) {
    if (!Network::GetSelectedNetworkInterface()) {
        hold = QStringLiteral("interface");
        return ControlServer::RoomRefusal(hold);
    }
    if (ControlInRoom()) {
        hold = QStringLiteral("in_room");
        return ControlServer::RoomRefusal(hold);
    }
    code_input->setText(code); // as a paste: the field shows the code's display form
    StartJoin();
    if (!session) {
        return ControlServer::RoomRefusal(hold);
    }
    return ControlServer::Success(ControlServer::RoomStatus(ControlSnapshot(this)));
}

bool P2PRoomWindow::ControlCancel() {
    if (!session) {
        return false;
    }
    CancelSession();
    return true;
}

RoomSnapshot P2PRoomWindow::ControlSnapshot(const P2PRoomWindow* owner) {
    using Role = RoomSnapshot::Role;
    RoomSnapshot room;
    if (owner) {
        room.hold = owner->hold;
        room.progress = owner->last_progress;
        room.failure = owner->last_failure;
    }
    const auto take_code = [&room](const P2P::CodeDisplay& shown) {
        if (shown.HasCode()) {
            room.code = QString::fromStdString(shown.shown);
            if (shown.remaining_seconds) {
                room.seconds_left = static_cast<int>(*shown.remaining_seconds);
            }
        }
    };
    const auto member = Network::GetRoomMember().lock();
    if (const auto hub = P2P::ActiveHub()) {
        room.role = Role::Creator;
        const auto seats = hub->Seats();
        room.members = static_cast<int>(seats.members);
        room.capacity = static_cast<int>(seats.capacity);
        room.attaching = static_cast<int>(seats.attaching);
        room.new_code = hub->CanRequestCode();
        if (!hub->AdmitsNewPlayers()) {
            room.admission = QStringLiteral("closed"); // handed over (Ruling 710): no code, no New Code
        } else if (hub->Admission() == P2P::HubAdmission::Open) {
            room.admission = QStringLiteral("open");
            take_code(hub->Display());
        } else {
            room.admission = hub->Admission() == P2P::HubAdmission::Ended ? QStringLiteral("ended")
                                                                          : QStringLiteral("stopped");
        }
    } else if (owner && owner->session) {
        room.role = owner->session_host ? Role::Creating : Role::Joining;
        if (owner->session_host) {
            take_code(owner->session->CodeDisplaySnapshot());
        }
    } else if (member && member->IsConnected()) {
        room.role = member->IsCodeRoomMember() ? Role::Guest : Role::OtherRoom;
        room.members = static_cast<int>(member->GetMemberCount());
        room.capacity = static_cast<int>(member->GetRoomInformation().member_slots);
    } else if (member && member->GetState() == Network::RoomMember::State::Joining) {
        room.role = Role::Joining;
    }
    return room;
}

bool P2PRoomWindow::ControlCodeValid(const QString& code) {
    return !code.trimmed().isEmpty() && P2P::NormalizeRoomCode(code.toStdString()).has_value();
}

bool P2PRoomWindow::ControlInRoom() {
    const auto member = Network::GetRoomMember().lock();
    return member && (member->IsConnected() || member->GetState() == Network::RoomMember::State::Joining);
}
