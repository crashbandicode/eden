// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <utility>

#include "common/common_types.h"
#include "core/hle/service/sockets/descriptor_table.h"
#include "core/internal_network/network.h"

namespace Service::Sockets {

std::pair<s32, Network::Errno> SendWithFlags(DescriptorTable& descriptors, s32 fd,
                                            const DescriptorTable::Entry& descriptor, u32 flags,
                                            std::span<const u8> message,
                                            const Network::SockAddrIn* address, bool send_to);

} // namespace Service::Sockets
