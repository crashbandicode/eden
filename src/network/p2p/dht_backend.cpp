// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <new>

#include "network/p2p/dht_backend.h"
#include "network/p2p/dht_node.h"
#ifdef EDEN_P2P_MAINLINE
#include "network/p2p/dht_mainline.h"
#endif

namespace Network::P2P {

ValueDeliveries::Kind ValueDeliveries::OnReport(std::uint64_t value, std::size_t reporters,
                                                std::size_t min_reporters, std::uint64_t rereport_ms,
                                                std::uint64_t now_ms) {
    const auto it = sent.find(value);
    if (it == sent.end()) {
        if (reporters < min_reporters) {
            return Kind::None;
        }
        sent[value] = Delivery{reporters, now_ms};
        return Kind::Admit;
    }
    Delivery& last = it->second;
    if (last.reporters < 2 && reporters >= 2) {
        last = Delivery{reporters, now_ms};
        return Kind::Upgrade;
    }
    if (rereport_ms != 0 && now_ms >= last.ms + rereport_ms) {
        last = Delivery{reporters, now_ms};
        return Kind::Rereport;
    }
    return Kind::None;
}

bool MainlineDhtAvailable() {
#ifdef EDEN_P2P_MAINLINE
    return true;
#else
    return false;
#endif
}

std::string_view ResolveDhtBackend(std::string_view requested) {
    if (requested == "jech") {
        return "jech";
    }
    if (requested == "mainline") {
        return MainlineDhtAvailable() ? "mainline" : "";
    }
    return MainlineDhtAvailable() ? "mainline" : "jech";
}

std::unique_ptr<DhtBackend> MakeDhtBackend(std::string_view name, std::string& chosen) {
    chosen = std::string{ResolveDhtBackend(name)};
#ifdef EDEN_P2P_MAINLINE
    if (chosen == "mainline") {
        return std::unique_ptr<DhtBackend>{new (std::nothrow) MainlineDht()};
    }
#endif
    if (chosen == "jech") {
        return std::unique_ptr<DhtBackend>{new (std::nothrow) DhtNode()};
    }
    return nullptr;
}

} // namespace Network::P2P
