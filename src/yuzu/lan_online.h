// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
import common.types;

class QWidget;

namespace LanOnline {
// Called on the UI thread, before guest threads start. Empty string means ready.
QString Prepare(QWidget* parent, u64 title_id);
} // namespace LanOnline
