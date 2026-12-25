// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <QtConcurrent/QtConcurrent>
#include "core/core.h"
#include "core/hle/service/ldn/ldn_mitm_runtime.h"
#include "core/internal_network/network_interface.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "ui_configure_network.h"
#include "yuzu/configuration/configure_network.h"

import common.settings;

ConfigureNetwork::ConfigureNetwork(const Core::System& system_, QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::ConfigureNetwork>()), system{system_} {
    ui->setupUi(this);
    connect(ui->lan_online, &QCheckBox::clicked, this, [this](bool enabled) {
        if (enabled) {
            ui->airplane_mode->setChecked(false);
        }
    });
    for (const auto& iface : Network::GetAvailableNetworkInterfaces())
        ui->network_interface->addItem(QString::fromStdString(iface.name));
    this->SetConfiguration();
}

ConfigureNetwork::~ConfigureNetwork() = default;

void ConfigureNetwork::ApplyConfiguration() {
    if (!system.IsPoweredOn()) {
        const auto interface_name = ui->network_interface->currentText().toStdString();
        const bool mitm = ui->ldn_backend->currentIndex() == 1;
        if (Settings::values.network_interface.GetValue() != interface_name ||
            Settings::values.ldn_mitm.GetValue() != mitm) {
            QtCommon::system->GetLdnMitm().Stop();
        }
        Settings::values.network_interface = interface_name;
        Settings::values.ldn_mitm = mitm;
    }
    Settings::values.airplane_mode = ui->airplane_mode->isChecked();
    Settings::values.lan_online = ui->lan_online->isChecked();
    Settings::values.p2p_relay_consent = ui->p2p_relay_consent->isChecked();
    UISettings::values.lan_online_tls = ui->lan_online_tls->isChecked();
    Settings::values.lan_online_extra_destinations =
        ui->lan_online_extra_destinations->text().trimmed().toStdString();
}

void ConfigureNetwork::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigureNetwork::RetranslateUI() {
    ui->retranslateUi(this);
}

void ConfigureNetwork::SetConfiguration() {
    const bool runtime_lock = !system.IsPoweredOn();
    auto const network_interface = Settings::values.network_interface.GetValue();
    auto const airplane_mode = Settings::values.airplane_mode.GetValue();
    ui->network_interface->setCurrentText(QString::fromStdString(network_interface));
    ui->network_interface->setEnabled(runtime_lock);
    ui->ldn_backend->setCurrentIndex(Settings::values.ldn_mitm.GetValue() ? 1 : 0);
    ui->ldn_backend->setEnabled(runtime_lock);
    ui->airplane_mode->setChecked(airplane_mode);
    ui->lan_online->setChecked(Settings::values.lan_online.GetValue());
    ui->lan_online->setEnabled(runtime_lock);
    // Read by the room member's engine while a room is joined, so this can change at any time.
    ui->p2p_relay_consent->setChecked(Settings::values.p2p_relay_consent.GetValue());
    ui->lan_online_tls->setChecked(UISettings::values.lan_online_tls.GetValue());
    ui->lan_online_tls->setEnabled(runtime_lock);
    // Read on every lookup and connect, so this can change while a game runs.
    ui->lan_online_extra_destinations->setText(
        QString::fromStdString(Settings::values.lan_online_extra_destinations.GetValue()));
#if !defined(__linux__) && !defined(_WIN32)
    ui->lan_online->setEnabled(false);
    ui->lan_online_tls->setEnabled(false);
#endif
}
