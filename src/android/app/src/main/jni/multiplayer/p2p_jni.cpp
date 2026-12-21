// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// JNI for decentralized two-player rooms (src/network/p2p). The Kotlin side starts a session, polls the status
// text, and cancels. On success the ordinary room takes over here: the creator hosts a two-member room on the
// punched port and joins it; the joiner joins the peer from the punched port. Logs carry no code or address.

#include <jni.h>

#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "common/logging.h"
#include "network/p2p/session.h"

import common.android;
import network;

namespace P2P = Network::P2P;

namespace {

enum class P2PState : jint { Idle = 0, Running = 1, Connected = 2, Failed = 3 };

struct P2PContext {
    std::mutex mutex;
    std::unique_ptr<P2P::Session> session;
    std::string status;
    P2PState state = P2PState::Idle;
};

P2PContext& Context() {
    static P2PContext context;
    return context;
}

std::string DottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

void SetStatus(P2PState state, std::string text) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    c.state = state;
    c.status = std::move(text);
}

void OnProgress(const P2P::Progress& p) {
    std::string text = P2P::Describe(p.phase);
    if (p.phase == P2P::Phase::WaitingForPeer || p.phase == P2P::Phase::Punching) {
        text += std::string{"\nYour network: "} + P2P::ToString(p.local_nat);
    }
    SetStatus(P2PState::Running, std::move(text));
}

// Runs on the session's worker thread; never resets the session itself.
void OnDone(std::optional<P2P::Connection> connection, P2P::Failure failure,
            const std::string& nickname) {
    if (!connection) {
        LOG_WARNING(Network, "P2P: failed: {}", P2P::Describe(failure));
        SetStatus(P2PState::Failed, P2P::Describe(failure));
        return;
    }
    const auto& c = *connection;
    LOG_INFO(Network, "P2P: connected as {} local_nat={} peer_nat={} punch_ms={}",
             c.role == P2P::Role::Host ? "host" : "guest", P2P::ToString(c.local_nat),
             P2P::ToString(c.peer_nat), c.punch_ms);
    auto member = Network::GetRoomMember().lock();
    if (!member) {
        SetStatus(P2PState::Failed, "Network is not initialised.");
        return;
    }
    if (c.role == P2P::Role::Host) {
        auto room = Network::GetRoom().lock();
        if (!room || !room->Create("Direct connection", "", "", c.local_port, c.room_password, 2,
                                   nickname)) {
            SetStatus(P2PState::Failed, "Could not create the room on the connected port.");
            return;
        }
        member->Join(nickname, "127.0.0.1", c.local_port, 0, Network::NoPreferredIP,
                     c.room_password);
    } else {
        const auto ip = DottedIp(c.peer.ip);
        member->Join(nickname, ip.c_str(), c.peer.port, c.local_port, Network::NoPreferredIP,
                     c.room_password);
    }
    const bool in_room = member->IsConnected();
    SetStatus(in_room ? P2PState::Connected : P2PState::Failed,
              in_room ? "Connected." : "Connected directly, but joining the room failed.");
}

// A finished session's worker has made its last call; joining it here (under the lock) is safe.
void ClearFinished(P2PContext& c) {
    if (c.session && c.state != P2PState::Running) {
        c.session.reset();
    }
}

bool CanStart() {
    auto member = Network::GetRoomMember().lock();
    return member && member->GetState() != Network::RoomMember::State::Joining &&
           !member->IsConnected();
}

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCreate(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring username) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    ClearFinished(c);
    if (c.session || !CanStart()) {
        return Common::Android::ToJString(env, "");
    }
    const auto nickname = Common::Android::GetJString(env, username);
    P2P::SessionOptions options;
    options.ApplyTestEnvironment();
    c.state = P2PState::Running;
    c.status = P2P::Describe(P2P::Phase::DerivingKey);
    c.session = P2P::Session::Host(
        options, OnProgress,
        [nickname](std::optional<P2P::Connection> conn, P2P::Failure f) { OnDone(conn, f, nickname); });
    LOG_INFO(Network, "P2P: creating a room");
    return Common::Android::ToJString(env, c.session->Code());
}

JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PJoin(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring code, jstring username) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    ClearFinished(c);
    const auto code_text = Common::Android::GetJString(env, code);
    if (c.session || !CanStart() || !P2P::NormalizeRoomCode(code_text)) {
        return JNI_FALSE;
    }
    const auto nickname = Common::Android::GetJString(env, username);
    P2P::SessionOptions options;
    options.ApplyTestEnvironment();
    c.state = P2PState::Running;
    c.status = P2P::Describe(P2P::Phase::DerivingKey);
    c.session = P2P::Session::Join(
        code_text, options, OnProgress,
        [nickname](std::optional<P2P::Connection> conn, P2P::Failure f) { OnDone(conn, f, nickname); });
    LOG_INFO(Network, "P2P: joining a room");
    return JNI_TRUE;
}

JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PStatus(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    return Common::Android::ToJString(env, c.status);
}

JNIEXPORT jint JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PState(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    return static_cast<jint>(c.state);
}

/// Cancels a running session, or clears a finished one. Joins the worker outside the lock.
JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCancel(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    std::unique_ptr<P2P::Session> old;
    {
        auto& c = Context();
        std::scoped_lock lock{c.mutex};
        old = std::move(c.session);
        if (c.state == P2PState::Running) {
            c.state = P2PState::Idle;
            c.status = P2P::Describe(P2P::Failure::Cancelled);
        } else if (c.state != P2PState::Connected) {
            c.state = P2PState::Idle;
        }
    }
    if (old) {
        old->Cancel();
    }
    old.reset();
}

} // extern "C"
