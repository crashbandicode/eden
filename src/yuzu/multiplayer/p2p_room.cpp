// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>

#include <QFont>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include "common/logging.h"
#include "core/internal_network/network_interface.h"
#include "qt_common/config/uisettings.h"
#include "yuzu/multiplayer/message.h"
#include "yuzu/multiplayer/p2p_room.h"
#include "yuzu/multiplayer/state.h"

import network;

namespace P2P = Network::P2P;

namespace {

QString FormatCode(const std::string& code) {
    return QString::fromStdString(code.substr(0, 4) + " " + code.substr(4));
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
           "tells the other the eight-digit code; the other joins with it. The connection is "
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
    code_label->setVisible(false);
    layout->addWidget(code_label);

    auto* join_row = new QHBoxLayout;
    code_input = new QLineEdit(this);
    code_input->setPlaceholderText(tr("Room code (8 digits)"));
    code_input->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("^[0-9 -]{0,11}$")), code_input));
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
           "code expires after 15 minutes and works once. There is no relay: if both networks "
           "use symmetric NAT, a direct connection is not possible.</small>"),
        this);
    privacy->setWordWrap(true);
    layout->addWidget(privacy);

    cancel_button = new QPushButton(tr("Cancel"), this);
    cancel_button->setEnabled(false);
    layout->addWidget(cancel_button, 0, Qt::AlignRight);

    connect(create_button, &QPushButton::clicked, this, &P2PRoomWindow::StartHost);
    connect(join_button, &QPushButton::clicked, this, &P2PRoomWindow::StartJoin);
    connect(code_input, &QLineEdit::returnPressed, this, &P2PRoomWindow::StartJoin);
    connect(cancel_button, &QPushButton::clicked, this, &P2PRoomWindow::CancelSession);
}

P2PRoomWindow::~P2PRoomWindow() {
    // Joins the worker; no callback runs after this.
    session.reset();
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
    if (session) {
        session->Cancel();
        session.reset();
        LOG_INFO(Network, "P2P: cancelled");
    }
    code_label->setVisible(false);
    code_label->clear();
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
    return options;
}

void P2PRoomWindow::StartHost() {
    if (session || !PrepareMember()) {
        return;
    }
    QPointer<P2PRoomWindow> self{this};
    session = P2P::Session::Host(
        Options(),
        [self](const P2P::Progress& p) {
            QMetaObject::invokeMethod(
                self, [self, p] { if (self) self->OnProgress(p); }, Qt::QueuedConnection);
        },
        [self](std::optional<P2P::Connection> c, P2P::Failure f) {
            QMetaObject::invokeMethod(
                self, [self, c, f] { if (self) self->OnDone(c, f); }, Qt::QueuedConnection);
        });
    if (session->Code().empty()) {
        return; // OnDone reports the failure
    }
    code_label->setText(FormatCode(session->Code()));
    code_label->setVisible(true);
    status->setText(tr("Tell the other player this code."));
    SetBusy(true);
    LOG_INFO(Network, "P2P: creating a room");
}

void P2PRoomWindow::StartJoin() {
    if (session) {
        return;
    }
    if (!P2P::NormalizeRoomCode(code_input->text().toStdString())) {
        status->setText(QString::fromUtf8(P2P::Describe(P2P::Failure::InvalidCode)));
        return;
    }
    if (!PrepareMember()) {
        return;
    }
    QPointer<P2PRoomWindow> self{this};
    session = P2P::Session::Join(
        code_input->text().toStdString(), Options(),
        [self](const P2P::Progress& p) {
            QMetaObject::invokeMethod(
                self, [self, p] { if (self) self->OnProgress(p); }, Qt::QueuedConnection);
        },
        [self](std::optional<P2P::Connection> c, P2P::Failure f) {
            QMetaObject::invokeMethod(
                self, [self, c, f] { if (self) self->OnDone(c, f); }, Qt::QueuedConnection);
        });
    SetBusy(true);
    LOG_INFO(Network, "P2P: joining a room");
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
    code_label->setVisible(false);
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
    status->setText(tr("Connected. Joining the room..."));

    const auto nick = nickname->text().toStdString();
    const auto c = *connection;
    if (c.role == P2P::Role::Host) {
        if (auto room = Network::GetRoom().lock()) {
            if (!room->Create("Direct connection", "", "", c.local_port, c.room_password, 2, nick)) {
                NetworkMessage::ErrorManager::ShowError(
                    NetworkMessage::ErrorManager::COULD_NOT_CREATE_ROOM);
                LOG_ERROR(Network, "P2P: could not create the room on the punched port");
                return;
            }
        }
    }
    // Join off the GUI thread: the ENet connect blocks for up to several seconds.
    (void)QtConcurrent::run([c, nick] {
        auto member = Network::GetRoomMember().lock();
        if (!member) {
            return;
        }
        if (c.role == P2P::Role::Host) {
            member->Join(nick, "127.0.0.1", c.local_port, 0, Network::NoPreferredIP,
                         c.room_password);
            return;
        }
        // From the punched port to the peer's punched endpoint. ENet retransmits its connect for several
        // seconds, which covers the moment the host takes to bind its room.
        const auto ip = DottedIp(c.peer.ip);
        member->Join(nick, ip.c_str(), c.peer.port, c.local_port, Network::NoPreferredIP,
                     c.room_password);
    });
    close();
}
