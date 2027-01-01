// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QPushButton>
#include <QShortcut>
#include <QSpinBox>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>
#include "yuzu/control_server.h"
#include "yuzu/foreground_applet.h"

namespace {
// Records what the application observed when a command ran, so tests can check the exact
// Qt path (for example whether a popup menu had already closed when its action fired).
QLabel* status = nullptr;

void Note(const QString& text) {
    if (status) {
        status->setText(text);
    }
}

// A tree with a context menu; the same shape Eden's game list and input mapping buttons use:
// a stack-allocated QMenu that only exists while exec() runs.
QTreeWidget* ContextTree(QWidget* parent, const QString& name, const QString& prefix) {
    auto* tree = new QTreeWidget{parent};
    tree->setObjectName(name);
    tree->setColumnCount(2);
    auto* item = new QTreeWidgetItem{tree, {QStringLiteral("Test Game"), QStringLiteral("1.0")}};
    item->setCheckState(0, Qt::Unchecked);
    item->setFlags(item->flags() | Qt::ItemIsEditable);
    tree->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(tree, &QTreeWidget::customContextMenuRequested, tree, [tree, prefix](const QPoint& position) {
        QMenu context_menu;
        context_menu.setObjectName(prefix + QStringLiteral("_menu"));
        QAction* configure = context_menu.addAction(QStringLiteral("Configure Game"));
        configure->setObjectName(prefix + QStringLiteral("_configure"));
        QObject::connect(configure, &QAction::triggered, tree, [&context_menu, prefix] {
            Note(prefix + QStringLiteral("_configure fired menu_visible=%1").arg(context_menu.isVisible() ? 1 : 0));
        });
        QAction* disabled = context_menu.addAction(QStringLiteral("Unavailable"));
        disabled->setObjectName(prefix + QStringLiteral("_disabled"));
        disabled->setEnabled(false);
        QObject::connect(disabled, &QAction::triggered, tree, [prefix] { Note(prefix + QStringLiteral("_disabled fired")); });
        context_menu.exec(tree->viewport()->mapToGlobal(position));
        Note(status->text() + QStringLiteral(" | menu closed"));
    });
    return tree;
}

// Stands in for Eden's room-by-code window: its code label, status line and code field hold the code as Eden's do,
// marked the same way, so the server's redaction, policy and job model are tested for real.
class FixtureRoom final : public RoomControl {
public:
    static constexpr const char* Code = "K7QM-4XRP";

    explicit FixtureRoom(QWidget* parent) : window{parent} {
        window.setObjectName(QStringLiteral("fixture_room"));
        auto* room_layout = new QVBoxLayout{&window};
        label = new QLabel{&window};
        label->setObjectName(QStringLiteral("room_code_label"));
        line = new QLabel{&window};
        line->setObjectName(QStringLiteral("room_status"));
        input = new QLineEdit{&window};
        input->setObjectName(QStringLiteral("room_code_input"));
        for (QWidget* widget : {static_cast<QWidget*>(label), static_cast<QWidget*>(line), static_cast<QWidget*>(input)}) {
            widget->setProperty("edenControlSecret", true);
            room_layout->addWidget(widget);
        }
    }

    // The field's rule as the adapter applies it: Crockford Base32, any case, hyphen or space, O/I/L read as 0/1.
    static QString Canonical(QString text) {
        text = text.toUpper();
        text.remove(QLatin1Char('-'));
        text.remove(QLatin1Char(' '));
        text.replace(QLatin1Char('O'), QLatin1Char('0'));
        text.replace(QLatin1Char('I'), QLatin1Char('1'));
        text.replace(QLatin1Char('L'), QLatin1Char('1'));
        const QString alphabet = QStringLiteral("0123456789ABCDEFGHJKMNPQRSTVWXYZ");
        if (text.size() != 8) {
            return {};
        }
        for (const QChar symbol : text) {
            if (!alphabet.contains(symbol)) {
                return {};
            }
        }
        return text;
    }

    RoomSnapshot Snapshot() const override {
        RoomSnapshot room;
        room.role = role;
        room.hold = hold;
        if (role == RoomSnapshot::Role::Creator) {
            room.members = 1;
            room.capacity = 8;
            room.attaching = 0;
            room.admission = admission;
            if (admission == QStringLiteral("open")) {
                room.code = QString::fromLatin1(Code);
                room.seconds_left = seconds_left;
            }
            room.new_code = admission == QStringLiteral("ended") || (!room.code.isEmpty() && seconds_left <= 290);
        } else if (role == RoomSnapshot::Role::Guest) {
            room.members = 2;
            room.capacity = 8;
        }
        return room;
    }

    bool ValidCode(const QString& entry) const override {
        return !Canonical(entry).isEmpty();
    }

    QJsonObject Create() override {
        if (!hold.isEmpty()) {
            return ControlServer::RoomRefusal(hold);
        }
        role = RoomSnapshot::Role::Creator;
        admission = QStringLiteral("open");
        seconds_left = 299;
        label->setText(QString::fromLatin1(Code));
        line->setText(QStringLiteral("Room code: %1 · 4:59 · waiting for players").arg(QString::fromLatin1(Code)));
        return ControlServer::Success(ControlServer::RoomStatus(Snapshot()));
    }

    QJsonObject Join(const QString& entry) override {
        const auto canonical = Canonical(entry);
        input->setText(canonical.left(4) + QLatin1Char('-') + canonical.mid(4)); // the field's display form
        if (!hold.isEmpty()) {
            return ControlServer::RoomRefusal(hold);
        }
        role = RoomSnapshot::Role::Joining;
        return ControlServer::Success(ControlServer::RoomStatus(Snapshot()));
    }

    QJsonObject Leave() override {
        role = RoomSnapshot::Role::None;
        admission.clear();
        label->clear();
        line->clear();
        return ControlServer::Success(ControlServer::RoomStatus(Snapshot()));
    }

    QJsonObject Fixture(ControlServer& server, const QJsonObject& params) {
        const auto action = params.value(QStringLiteral("action")).toString();
        if (action == QStringLiteral("detach")) {
            server.SetRoomControl(nullptr);
        } else if (action == QStringLiteral("age")) {
            seconds_left = 290;
        } else if (action == QStringLiteral("expire")) {
            admission = QStringLiteral("ended");
            label->clear();
            line->setText(QStringLiteral("The code expired. Players in the room stay; create a new code to admit more."));
        } else if (action == QStringLiteral("hand_over")) {
            admission = QStringLiteral("closed");
            label->clear();
        } else if (action == QStringLiteral("admit")) {
            role = RoomSnapshot::Role::Guest;
        } else if (action == QStringLiteral("hold")) {
            hold = params.value(QStringLiteral("reason")).toString();
        } else if (action == QStringLiteral("peek")) {
            return ControlServer::Success(QJsonObject{{QStringLiteral("label"), label->text()},
                                                      {QStringLiteral("status"), line->text()},
                                                      {QStringLiteral("input"), input->text()}});
        } else {
            return ControlServer::Error(QStringLiteral("invalid_params"), QStringLiteral("Unknown fixture room action"));
        }
        return ControlServer::Success();
    }

private:
    QDialog window;
    QLabel* label = nullptr;
    QLabel* line = nullptr;
    QLineEdit* input = nullptr;
    RoomSnapshot::Role role = RoomSnapshot::Role::None;
    QString admission;
    int seconds_left = 299;
    QString hold;
};
} // namespace

int main(int argc, char** argv) {
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app{argc, argv};
    const auto args = app.arguments();
    const auto argument = [&](const QString& flag) {
        const int index = args.indexOf(flag);
        return index >= 0 && index + 1 < args.size() ? args[index + 1] : QString{};
    };
    ControlServer server;
    QString error;
    if (!server.Listen(argument(QStringLiteral("--control-socket")), argument(QStringLiteral("--control-log")), &error)) {
        qCritical("%s", qPrintable(error));
        return 2;
    }
    QMainWindow main;
    main.setObjectName(QStringLiteral("main"));
    main.setWindowTitle(QStringLiteral("Eden control test fixture"));
    auto* container = new QWidget{&main};
    auto* layout = new QVBoxLayout{container};
    auto* spin = new QSpinBox{container};
    spin->setObjectName(QStringLiteral("volume"));
    spin->setRange(0, 100);
    layout->addWidget(spin);
    auto* line = new QLineEdit{container};
    line->setObjectName(QStringLiteral("filename"));
    layout->addWidget(line);
    auto* combo = new QComboBox{container};
    combo->setObjectName(QStringLiteral("renderer"));
    combo->addItems({QStringLiteral("Vulkan"), QStringLiteral("OpenGL")});
    layout->addWidget(combo);
    auto* disabled = new QPushButton{QStringLiteral("Unavailable"), container};
    disabled->setObjectName(QStringLiteral("disabled"));
    disabled->setEnabled(false);
    layout->addWidget(disabled);
    layout->addWidget(ContextTree(container, QStringLiteral("games"), QStringLiteral("ctx")));
    status = new QLabel{QStringLiteral("idle"), container};
    status->setObjectName(QStringLiteral("status"));
    // A colour no theme paints, so screenshot tests can prove the pixels came from this window.
    status->setAutoFillBackground(true);
    status->setStyleSheet(QStringLiteral("QLabel { background-color: #ff00ff; color: #000000; }"));
    status->setMinimumHeight(32);
    layout->addWidget(status);
    main.setCentralWidget(container);

    auto* menu = main.menuBar()->addMenu(QStringLiteral("Test"));
    menu->setObjectName(QStringLiteral("test_menu"));
    auto* action = menu->addAction(QStringLiteral("Configure"));
    action->setObjectName(QStringLiteral("configure"));
    QObject::connect(action, &QAction::triggered, &main, [&main] {
        QDialog dialog{&main};
        dialog.setObjectName(QStringLiteral("configuration"));
        auto* dialog_layout = new QVBoxLayout{&dialog};
        auto* box = new QDialogButtonBox{QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog};
        box->button(QDialogButtonBox::Ok)->setObjectName(QStringLiteral("accept"));
        dialog_layout->addWidget(new QLabel{QStringLiteral("A modal dialog controlled through the same endpoint"), &dialog});
        dialog_layout->addWidget(ContextTree(&dialog, QStringLiteral("dialog_games"), QStringLiteral("dlg")));
        dialog_layout->addWidget(box);
        QObject::connect(box, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        QObject::connect(box, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        dialog.exec();
    });
    auto* checkable = menu->addAction(QStringLiteral("Fullscreen"));
    checkable->setObjectName(QStringLiteral("fullscreen"));
    checkable->setCheckable(true);
    QObject::connect(checkable, &QAction::triggered, &main, [](bool checked) { Note(QStringLiteral("fullscreen triggered=%1").arg(checked ? 1 : 0)); });

    // A second top-level window, like Eden's detached render window or multiplayer lobby.
    QWidget secondary;
    secondary.setObjectName(QStringLiteral("secondary"));
    auto* secondary_layout = new QVBoxLayout{&secondary};
    auto* secondary_button = new QPushButton{QStringLiteral("Secondary"), &secondary};
    secondary_button->setObjectName(QStringLiteral("secondary_button"));
    QObject::connect(secondary_button, &QPushButton::clicked, &secondary, [] { Note(QStringLiteral("secondary clicked")); });
    secondary_layout->addWidget(secondary_button);

    // Window-modal dialog on the main window, the modality Eden's applets use.
    auto* window_modal = menu->addAction(QStringLiteral("Window modal"));
    window_modal->setObjectName(QStringLiteral("window_modal"));
    QObject::connect(window_modal, &QAction::triggered, &main, [&main] {
        QDialog dialog{&main};
        dialog.setObjectName(QStringLiteral("window_modal_dialog"));
        dialog.setWindowModality(Qt::WindowModal);
        auto* dialog_layout = new QVBoxLayout{&dialog};
        auto* box = new QDialogButtonBox{QDialogButtonBox::Ok, &dialog};
        box->button(QDialogButtonBox::Ok)->setObjectName(QStringLiteral("window_modal_accept"));
        dialog_layout->addWidget(box);
        QObject::connect(box, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        dialog.exec();
    });

    // Hotkey-only commands: a QShortcut without any QAction, as Eden's HotkeyRegistry creates.
    auto* bare_shortcut = new QShortcut{QKeySequence{QStringLiteral("F10")}, &main};
    bare_shortcut->setObjectName(QStringLiteral("bare_shortcut"));
    bare_shortcut->setContext(Qt::ApplicationShortcut);
    QObject::connect(bare_shortcut, &QShortcut::activated, &main, [] { Note(QStringLiteral("bare_shortcut fired")); });
    auto* disabled_shortcut = new QShortcut{QKeySequence{QStringLiteral("F11")}, &main};
    disabled_shortcut->setObjectName(QStringLiteral("disabled_shortcut"));
    disabled_shortcut->setEnabled(false);
    QObject::connect(disabled_shortcut, &QShortcut::activated, &main, [] { Note(QStringLiteral("disabled_shortcut fired")); });

    QString renderer_mode = QStringLiteral("stopped");
    server.SetRendererCapture([&](ControlServer::FrameCallback callback) -> QJsonObject {
        if (renderer_mode == QStringLiteral("stopped"))
            return ControlServer::Error(QStringLiteral("not_running"), QStringLiteral("Fixture renderer is stopped"));
        if (renderer_mode == QStringLiteral("busy"))
            return ControlServer::Error(QStringLiteral("busy"), QStringLiteral("Fixture renderer is busy"));
        const int delay = renderer_mode == QStringLiteral("late") ? 5300 : 60;
        QTimer::singleShot(delay, &main, [done = std::move(callback)] {
            QImage pixels(96, 64, QImage::Format_RGB32);
            pixels.fill(Qt::red);
            done(pixels);
        });
        return {};
    });
    ForegroundApplet applets;
    applets.frame = [] { return qint64{37}; };
    server.SetAppletTracker(&applets);
    QDialog applet_window{&main};
    applet_window.setObjectName(QStringLiteral("fixture_applet"));
    auto* applet_layout = new QVBoxLayout{&applet_window};
    auto* applet_input = new QLineEdit{&applet_window};
    applet_layout->addWidget(applet_input);
    QObject::connect(&applet_window, &QDialog::finished, &main, [&](int result) {
        applets.Clear(&applet_window);
        Note(result == QDialog::Accepted ? applet_input->text() : QStringLiteral("cancelled"));
    });
    FixtureRoom room{&main};
    server.SetRoomControl(&room);
    server.SetHandler([&](const QString& method, const QJsonObject& params) {
        if (method == QStringLiteral("fixture.room")) {
            return room.Fixture(server, params);
        }
        if (method == QStringLiteral("fixture.renderer")) {
            renderer_mode = params.value(QStringLiteral("mode")).toString();
            return ControlServer::Success();
        }
        if (method == QStringLiteral("fixture.applet")) {
            const auto kind = params.value(QStringLiteral("kind")).toString();
            const QStringList actions{QStringLiteral("ok"), QStringLiteral("cancel")};
            if (kind == QStringLiteral("software_keyboard")) {
                applet_input->clear();
                applets.Show(&applet_window, {{QStringLiteral("kind"), kind},
                    {QStringLiteral("mode"), QStringLiteral("normal")}, {QStringLiteral("max_length"), 12}},
                    actions, true, [&](bool cancel, const std::optional<QString>& text) {
                        if (text && text->size() > 12) return QStringLiteral("Maximum length is 12");
                        if (text) applet_input->setText(*text);
                        if (cancel) applet_window.reject();
                        else applet_window.accept();
                        return QString{};
                    });
            } else if (kind == QStringLiteral("error")) {
                applets.ShowDialog(&applet_window, {{QStringLiteral("kind"), kind},
                    {QStringLiteral("error_code"), QStringLiteral("2123-0004")},
                    {QStringLiteral("text"), QStringLiteral("Fixture error")}}, actions);
            } else {
                return ControlServer::Error(QStringLiteral("invalid_params"), QStringLiteral("Unknown fixture applet"));
            }
            applet_window.open();
            return ControlServer::Success();
        }
        if (method == QStringLiteral("status")) {
            return ControlServer::Success(QJsonObject{{QStringLiteral("fixture"), true}});
        }
        if (method == QStringLiteral("fixture.note")) {
            return ControlServer::Success(QJsonObject{{QStringLiteral("text"), status ? status->text() : QString{}}});
        }
        if (method == QStringLiteral("fixture.deactivate")) {
            // Simulates the operator's terminal holding focus; no widget is the active window.
            QT_WARNING_PUSH
            QT_WARNING_DISABLE_DEPRECATED
            QApplication::setActiveWindow(nullptr);
            QT_WARNING_POP
            return ControlServer::Success(QJsonObject{{QStringLiteral("active_window"), QApplication::activeWindow() != nullptr}});
        }
        return ControlServer::Error(QStringLiteral("unknown_method"), QStringLiteral("Unknown fixture command"));
    });
    main.resize(600, 400);
    main.show();
    secondary.resize(200, 100);
    secondary.show();
    if (args.contains(QStringLiteral("--test-hang"))) {
        QTimer::singleShot(1500, &app, [] { QThread::sleep(60); });
    }
    if (args.contains(QStringLiteral("--test-memory"))) {
        QTimer::singleShot(1500, &app, [] { QByteArray allocation{768 * 1024 * 1024, 'x'}; QThread::sleep(60); });
    }
    return app.exec();
}
