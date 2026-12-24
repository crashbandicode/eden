// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <string>
#include <system_error>
#include <thread>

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
#include "core/internal_network/network_interface.h"
#include "network/p2p/dht_backend.h"
#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"
#include "qt_common/config/uisettings.h"
#include "yuzu/multiplayer/message.h"
#include "yuzu/multiplayer/p2p_room.h"
#include "yuzu/multiplayer/state.h"

import common.fs;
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

    auto* privacy = new QLabel(
        tr("<small>Privacy: creating or joining a room publishes your public IP address and "
           "port on the BitTorrent DHT, where anyone who looks up the code can see them. The "
           "room code changes regularly; the previous code keeps working for a short time "
           "after it changes, and the room admits up to %n player(s). There is no relay: if both "
           "networks use symmetric NAT, a direct connection is not possible.</small>", nullptr, others),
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

    cancel_button = new QPushButton(tr("Cancel"), this);
    cancel_button->setEnabled(false);
    layout->addWidget(cancel_button, 0, Qt::AlignRight);

    connect(create_button, &QPushButton::clicked, this, &P2PRoomWindow::StartHost);
    connect(join_button, &QPushButton::clicked, this, &P2PRoomWindow::StartJoin);
    connect(code_input, &QLineEdit::returnPressed, this, &P2PRoomWindow::StartJoin);
    connect(cancel_button, &QPushButton::clicked, this, &P2PRoomWindow::CancelSession);
    connect(copy_button, &QPushButton::clicked, this, &P2PRoomWindow::CopyCode);

    if (P2P::ActiveHub()) {
        ShowHosting(); // opened again while this process hosts a room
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
        if (hub->Admission() == P2P::HubAdmission::Ended) {
            status->setText(tr("The code expired. Players in the room stay; create a new code to admit more."));
            create_button->setText(tr("New Code"));
            create_button->setEnabled(true);
        } else {
            create_button->setText(tr("Create Room"));
            create_button->setEnabled(false);
            // SSC's host line: "Room code: XXXX-XXXX · 4:59 · waiting for players", then "· n/8".
            const QString tail = seats.members <= 1
                                     ? tr("waiting for players")
                                     : QStringLiteral("%1/%2").arg(seats.members).arg(seats.capacity);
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
    status->setText(tr("Closing the previous attempt. Try again in a moment."));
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

bool P2PRoomWindow::PrepareMember() {
    if (!nickname->hasAcceptableInput()) {
        NetworkMessage::ErrorManager::ShowError(NetworkMessage::ErrorManager::USERNAME_NOT_VALID);
        return false;
    }
    if (!Network::GetSelectedNetworkInterface()) {
        NetworkMessage::ErrorManager::ShowError(
            NetworkMessage::ErrorManager::NO_INTERFACE_SELECTED);
        return false;
    }
    if (const auto member = Network::GetRoomMember().lock()) {
        if (member->GetState() == Network::RoomMember::State::Joining) {
            return false;
        }
        if (member->IsConnected()) {
            auto* state = qobject_cast<MultiplayerState*>(parentWidget());
            if (state == nullptr || !state->OnCloseRoom()) {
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
    return options;
}

void P2PRoomWindow::StartHost() {
    if (const auto hub = P2P::ActiveHub()) {
        // "New Code": a present host asks the existing room for a fresh code; members stay.
        hub->RequestReopen();
        create_button->setEnabled(false);
        status->setText(tr("Refreshing code..."));
        return;
    }
    if (session || StillClosing() || !PrepareMember()) {
        return;
    }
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
    // SSC's texts; an empty field asks for the code, anything else invalid asks for the 8-character code.
    if (code_input->text().trimmed().isEmpty()) {
        status->setText(tr("Enter the room code"));
        return;
    }
    if (!P2P::NormalizeRoomCode(code_input->text().toStdString())) {
        status->setText(QString::fromUtf8(P2P::Describe(P2P::Failure::InvalidCode)));
        return;
    }
    if (StillClosing() || !PrepareMember()) {
        return;
    }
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
                member->SetCodeRoomProver(c->prover);
                if (c->pairs) {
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
