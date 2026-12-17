// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <QApplication>
#include <cstdio>
#include <cstring>
#include "control_adapter.h"
#include "control_server.h"
#include "control_trace.h"
#include "startup_checks.h"

#if YUZU_ROOM
#include <cstring>
#include "dedicated_room/yuzu_room.h"
#endif

#ifndef _WIN32
#include <sys/resource.h>
#else
#include <QScreen>
#endif

#if defined(__APPLE__)
#include <climits>
#include <cstdlib>
#include <cstring>
#endif

#include "main_window.h"

// TODO(crueter): This is very annoying, see if there are any other solutions.
static Qt::HighDpiScaleFactorRoundingPolicy GetHighDpiRoundingPolicy() {
#ifdef _WIN32
    // For Windows, we want to avoid scaling artifacts on fractional scaling ratios.
    // This is done by setting the optimal scaling policy for the primary screen.

    // Create a temporary QApplication.
    int temp_argc = 0;
    char** temp_argv = nullptr;
    QApplication temp{temp_argc, temp_argv};

    // Get the current screen geometry.
    const QScreen* primary_screen = QGuiApplication::primaryScreen();
    if (primary_screen == nullptr) {
        return Qt::HighDpiScaleFactorRoundingPolicy::PassThrough;
    }

    const QRect screen_rect = primary_screen->geometry();
    const qreal real_ratio = primary_screen->devicePixelRatio();
    const qreal real_width = std::trunc(screen_rect.width() * real_ratio);
    const qreal real_height = std::trunc(screen_rect.height() * real_ratio);

    // Recommended minimum width and height for proper window fit.
    // Any screen with a lower resolution than this will still have a scale of 1.
    constexpr qreal minimum_width = 1350.0;
    constexpr qreal minimum_height = 900.0;

    const qreal width_ratio = std::max(1.0, real_width / minimum_width);
    const qreal height_ratio = std::max(1.0, real_height / minimum_height);

    // Get the lower of the 2 ratios and truncate, this is the maximum integer scale.
    const qreal max_ratio = std::trunc(std::min(width_ratio, height_ratio));
    return max_ratio > real_ratio ? Qt::HighDpiScaleFactorRoundingPolicy::Round
                                  : Qt::HighDpiScaleFactorRoundingPolicy::Floor;
#else
    // Other OSes should be better than Windows at fractional scaling.
    return Qt::HighDpiScaleFactorRoundingPolicy::PassThrough;
#endif
}

int main(int argc, char* argv[]) {
    QString control_socket;
    QString control_log;
    QString trace_config;
    bool control_verbose = false;
    bool control_background = false;
    // Remove our flags before both Qt and the legacy game launch parser see them.
    int kept = 1;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--control-help") == 0) {
            std::fputs("Eden local automation:\n"
                       "  --control-socket PATH  Enable a same-user local JSON-lines endpoint\n"
                       "  --control-log PATH     Write rotating control diagnostics\n"
                       "  --trace-config PATH    Load persistent guest trace points before boot\n"
                       "  --control-verbose      Enable Debug emulator logs and console output\n"
                       "  --control-background   Show windows without activating them or grabbing desktop input\n"
                       "                         On Windows in fullscreen, another app can raise Eden\n"
                       "Attach: python3 tools/edenctl.py --socket PATH schema\n"
                       "Bounded run: python3 tools/eden-run.py --output DIR -- /path/to/eden\n", stdout);
            return 0;
        }
        if (std::strcmp(argv[i], "--control-socket") == 0 ||
            std::strcmp(argv[i], "--control-log") == 0 ||
            std::strcmp(argv[i], "--trace-config") == 0) {
            const bool socket = std::strcmp(argv[i], "--control-socket") == 0;
            const bool tracing = std::strcmp(argv[i], "--trace-config") == 0;
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                std::fprintf(stderr, "%s requires a path\n", argv[i]);
                return 2;
            }
            auto& value = tracing ? trace_config : socket ? control_socket : control_log;
            if (!value.isEmpty()) {
                std::fprintf(stderr, "Duplicate %s\n", argv[i]);
                return 2;
            }
            value = QString::fromLocal8Bit(argv[++i]);
            if (value.isEmpty()) {
                std::fputs("Control paths must not be empty\n", stderr);
                return 2;
            }
        } else if (std::strcmp(argv[i], "--control-verbose") == 0) {
            control_verbose = true;
        } else if (std::strcmp(argv[i], "--control-background") == 0) {
            control_background = true;
        } else if (std::strncmp(argv[i], "--control-", 10) == 0) {
            std::fprintf(stderr, "Unknown control option %s; use --control-help\n", argv[i]);
            return 2;
        } else {
            argv[kept++] = argv[i];
        }
    }
    argc = kept;
    argv[argc] = nullptr;
    if (!control_log.isEmpty() && control_socket.isEmpty()) {
        std::fputs("--control-log requires --control-socket\n", stderr);
        return 2;
    }
    if (control_background && control_socket.isEmpty()) {
        std::fputs("--control-background requires --control-socket\n", stderr);
        return 2;
    }
    if (control_background) {
        // Popup menus otherwise grab the real keyboard/mouse even when their
        // windows do not accept focus. Qt's XCB backend reads this at startup.
        qputenv("QT_XCB_NO_GRAB_SERVER", "1");
    }
    if (control_verbose) {
        qputenv("EDEN_CONTROL_VERBOSE", "1");
#ifdef _WIN32
        // The Windows CRT rejects a zero-sized buffered stream.
        std::setvbuf(stdout, nullptr, _IONBF, 0);
#else
        std::setvbuf(stdout, nullptr, _IOLBF, BUFSIZ);
#endif
        std::setvbuf(stderr, nullptr, _IONBF, 0);
    }
    if (!control_socket.isEmpty()) {
        // Platform-native dialogs cannot be discovered through the QObject tree.
        QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    }
    std::vector<std::string> args{argv, argv + argc};
#if YUZU_ROOM
    if (std::ranges::find(args, "--room") != args.end()) {
        LaunchRoom(argc, argv, true);
        return 0;
    }
#endif

    // show a message on startup
    QString message;
    const auto msg_pos = std::ranges::find(args, "--message");
    const auto msg_next = std::next(msg_pos);
    if (msg_pos != args.end() && msg_next != args.end()) {
        message = QString::fromStdString(*msg_next);
        args.erase(msg_pos, msg_next + 1);
    }

    // ditto but title
    QString title;
    const auto title_pos = std::ranges::find(args, "--title");
    const auto title_next = std::next(title_pos);
    if (title_pos != args.end() && title_next != args.end()) {
        title = QString::fromStdString(*title_next);
        args.erase(title_pos, title_next + 1);
    }

    // rebuild argc/argv
    std::vector<char*> new_argv;
    new_argv.reserve(args.size() + 1);

    for (auto& s : args)
        new_argv.push_back(s.data());

    new_argv.push_back(nullptr);

    int argc2 = static_cast<int>(args.size());
    char** argv2 = new_argv.data();

    // startup checks and such
    bool has_broken_vulkan = false;
    bool is_child = false;
    if (CheckEnvVars(&is_child)) {
        return 0;
    }

    if (StartupChecks(argv[0], &has_broken_vulkan,
                      Settings::values.perform_vulkan_check.GetValue())) {
        return 0;
    }

#ifdef YUZU_CRASH_DUMPS
    Breakpad::InstallCrashHandler();
#endif

    // Increases the maximum open file limit.
    // TODO: This should be common to all frontends.
#ifdef _WIN32
    // MSVCRT limits this to 2048 for some inexplicable (and likely arcane) reason,
    // so we have to account for that as well.
#ifdef __MSVCRT__
    _setmaxstdio(2048);
#else
    _setmaxstdio(8192);
#endif // __MSVCRT__
#elif defined(__unix__) || defined(__APPLE__)
    // Set the max open file limit to 8192, or the hard limit.
    // Most sane systems should not hit the hard limit here.
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rl.rlim_cur = std::min<rlim_t>(8192, rl.rlim_max);
        setrlimit(RLIMIT_NOFILE, &rl);
    }
#endif // _WIN32

#if defined(__APPLE__)
    // Convert the relative path to an absolute path before the chdir
    char resolved[PATH_MAX];
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "-input-profile") == 0) {
            ++i;
        } else if (argv[i][0] != '-' && argv[i][0] != '/' && realpath(argv[i], resolved)) {
            argv[i] = strdup(resolved);
        }
    }

    // If you start a bundle (binary) on OSX without the Terminal, the working directory is "/".
    // But since we require the working directory to be the executable path for the location of
    // the user folder in the Qt Frontend, we need to cd into that working directory
    const auto bin_path = Common::FS::GetBundleDirectory() / "..";
    chdir(Common::FS::PathToUTF8String(bin_path).c_str());
#endif

    QtCommon::SetupApplication();

    auto rounding_policy = GetHighDpiRoundingPolicy();
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(rounding_policy);

#ifdef _WIN32
    QApplication::setStyle(QStringLiteral("windowsvista"));
#endif

    QApplication app(argc2, argv2);
    app.setProperty("edenControlBackground", control_background);

    // Qt changes the locale and causes issues in float conversion using std::to_string() when
    // generating shaders
    setlocale(LC_ALL, "C");

    int result = 0;
    {
        std::unique_ptr<ControlServer> control_server;
        if (!control_socket.isEmpty()) {
            control_server = std::make_unique<ControlServer>();
            QString error;
            if (!control_server->Listen(control_socket, control_log, &error)) {
                std::fprintf(stderr, "Control server: %s\n", error.toLocal8Bit().constData());
                return 2;
            }
        }

        MainWindow main_window{has_broken_vulkan, message, title, trace_config};
        if (!main_window.TraceControl().StartupError().isEmpty()) {
            std::fprintf(stderr, "Trace configuration: %s\n", main_window.TraceControl().StartupError().toLocal8Bit().constData());
            result = 2;
        } else {
            std::unique_ptr<ControlAdapter> control_adapter;
            if (control_server) {
                control_adapter = std::make_unique<ControlAdapter>(main_window, *control_server);
            }
            // After settings have been loaded by MainWindow, apply the filter
            main_window.show();

            app.connect(&app, &QGuiApplication::applicationStateChanged, &main_window, &MainWindow::OnAppFocusStateChanged);
            result = app.exec();
        }
    }

    // forcefully tear down core before static destructors run
    QtCommon::Shutdown();
    return result;
}
