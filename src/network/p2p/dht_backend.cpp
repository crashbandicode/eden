// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <new>

#include "network/p2p/dht_backend.h"
#include "network/p2p/dht_node.h"
#ifdef EDEN_P2P_MAINLINE
#include "network/p2p/dht_mainline.h"
#endif

namespace Network::P2P {

bool MainlineDhtAvailable() {
#ifdef EDEN_P2P_MAINLINE
    return true;
#else
    return false;
#endif
}

std::unique_ptr<DhtBackend> MakeDhtBackend(std::string_view name, std::string& chosen) {
#ifdef EDEN_P2P_MAINLINE
    if (name == "mainline") {
        chosen = "mainline";
        return std::unique_ptr<DhtBackend>{new (std::nothrow) MainlineDht()};
    }
#else
    (void)name;
#endif
    chosen = "jech";
    return std::unique_ptr<DhtBackend>{new (std::nothrow) DhtNode()};
}

} // namespace Network::P2P
