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

    auto* explain = new QLabel(
        tr("Play with one other person without a room server. One player creates a room and "
           "tells the other the 8-character code (like ABCD-1234); the other joins with it. The connection is "
           "made directly between the two computers."),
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
    // R577/R675: a copy button next to the code. It copies the shown "XXXX-XXXX" and never logs it.
    copy_button = new QPushButton(tr("Copy"), this);
    copy_button->setToolTip(tr("Copy the room code to the clipboard"));
    // R635: the seconds left of a rotating code, under the code like an authenticator app.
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
    // R675: the field keeps the whole edit as typed, with ASCII a-z upper-cased; nothing is stripped or truncated, so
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
           "after it changes, and the room admits one player. There is no relay: if both "
           "networks use symmetric NAT, a direct connection is not possible.</small>"),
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
    const auto shown = session ? session->CodeDisplaySnapshot() : P2P::CodeDisplay{};
    if (shown.HasCode()) {
        // R675: the adapter's display form "XXXX-XXXX" is drawn and copied as is.
        const auto code = QString::fromStdString(shown.shown);
        const bool fresh = code != shown_code;
        code_label->setText(code);
        shown_code = code;
        copy_button->setEnabled(true);
        if (fresh && session) {
            session->Timeline()->Mark("code_shown", "ui"); // R636: a new code is on screen
        }
        if (shown.remaining_seconds) {
            countdown_label->setText(tr("New code in %1").arg(QString::fromStdString(
                P2P::CountdownText(*shown.remaining_seconds))));
        }
        countdown_label->setVisible(shown.remaining_seconds.has_value());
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
    // R645 (D) persistent routing state: its own setting, default on (Ruling 655). The path is only computed here; the file is
    // read and replaced on the P2P worker. EDEN_P2P_COLD=1 (ApplyTestEnvironment) always wins over the setting.
    if (UISettings::values.multiplayer_p2p_routing_cache.GetValue()) {
        options.routing_store = P2P::ProcessRoutingStore(
            Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / std::string{P2P::RoutingFileName});
    }
    // R636 product-clock step marks: a step name and elapsed ms only.
    options.on_mark = [](std::string_view step, std::uint64_t ms, std::string_view source) {
        LOG_INFO(Network, "P2P mark step={} ms={} src={}", step, ms, source);
    };
    return options;
}

void P2PRoomWindow::StartHost() {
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
            // Shared: the queued call must stay copyable, and the connection is move-only (R644).
            auto held = std::make_shared<std::optional<P2P::Connection>>(std::move(c));
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, gen, held, f] { if (self && self->generation == gen) self->OnDone(std::move(*held), f); },
                Qt::QueuedConnection);
        });
    // The code arrives through the snapshot (Refreshing until the secure room's first acknowledged code); a
    // failed start is reported by OnDone.
    ShowCode(true); // shows the session's code snapshot and follows it
    status->setText(tr("Tell the other player this code."));
    SetBusy(true);
}

void P2PRoomWindow::StartJoin() {
    if (session) {
        return;
    }
    // R682: SSC's texts; an empty field asks for the code, anything else invalid asks for the 8-character code.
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
            // Shared: the queued call must stay copyable, and the connection is move-only (R644).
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
    // The room password is the session's own (the adapter's R636 exporter): never typed, shown or logged. Eden
    // passes it to Create and Join below and wipes its copies once they are handed over.
    // Shared, so the copyable task below can carry the move-only connection (it owns the adapter's socket until
    // the room or the member adopts it; R644). Destroying the last copy closes a socket nobody adopted.
    const auto c = std::make_shared<P2P::Connection>(std::move(*connection));
    connection->WipeRoomPassword();
    if (c->role == P2P::Role::Host) {
        if (auto room = Network::GetRoom().lock()) {
            // R576 event hand-off: answer the peer's late PROBEs on the punched port. The responder ends on its
            // own lifetime (10 s, wiped on the room's service loop) or at Destroy.
            if (c->responder) {
                room->SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c->responder));
            }
            // Admit only the verified peer's punched tuple and our own local member, before the password. The
            // room adopts the adapter's socket (R644); a failed Create closes it.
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
            member->Join(nick, "127.0.0.1", c->local_port, 0, Network::NoPreferredIP,
                         c->room_password);
        } else {
            // From the punched port (the adapter's own socket, adopted: R644) to the peer's punched endpoint. ENet
            // retransmits its connect for several seconds, which covers the moment the host takes to create its
            // room.
            const auto ip = DottedIp(c->peer.ip);
            if (c->responder) {
                member->SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c->responder));
            }
            member->Join(nick, ip.c_str(), c->peer.port, c->local_port, Network::NoPreferredIP,
                         c->room_password, "", std::move(c->socket));
        }
        c->WipeRoomPassword();
        // R636: the room admitted both players (timing mark only; the room UI follows its own signals).
        if (c->timeline) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (std::chrono::steady_clock::now() < until && member->IsConnected()) {
                const auto state = member->GetState();
                if ((state == Network::RoomMember::State::Joined ||
                     state == Network::RoomMember::State::Moderator) &&
                    member->GetMemberCount() == 2) {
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
    QDialog::accept();
}
