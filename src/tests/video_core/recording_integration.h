// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "common/common_types.h"

namespace RecordingIntegration {

using namespace std::chrono_literals;

#ifdef _WIN32
inline std::wstring Env(const wchar_t* key) {
    const DWORD length = GetEnvironmentVariableW(key, nullptr, 0);
    if (!length) {
        return {};
    }
    std::wstring result(length, L'\0');
    const DWORD actual = GetEnvironmentVariableW(key, result.data(), length);
    if (!actual || actual >= length) {
        return {};
    }
    result.resize(actual);
    return result;
}

inline std::optional<std::filesystem::path> FindFfmpeg() {
    const auto env = Env(L"EDEN_TEST_FFMPEG");
    if (!env.empty()) {
        const std::filesystem::path path(env);
        if (std::filesystem::is_regular_file(path)) {
            return path;
        }
    }
    const DWORD size = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, 0, nullptr, nullptr);
    if (!size) {
        return std::nullopt;
    }
    std::wstring path(size, L'\0');
    const DWORD actual = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, size, path.data(), nullptr);
    if (!actual || actual >= size) {
        return std::nullopt;
    }
    path.resize(actual);
    return std::filesystem::path(path);
}
#else
inline std::optional<std::filesystem::path> FindFfmpeg() {
    if (const char* env = std::getenv("EDEN_TEST_FFMPEG"); env && *env) {
        std::error_code error;
        if (std::filesystem::is_regular_file(env, error) && access(env, X_OK) == 0) {
            return std::filesystem::path(env);
        }
    }
    const char* env = std::getenv("PATH");
    if (!env) {
        return std::nullopt;
    }
    std::istringstream entries(env);
    std::string entry;
    while (std::getline(entries, entry, ':')) {
        const auto path = std::filesystem::path(entry.empty() ? "." : entry) / "ffmpeg";
        std::error_code error;
        if (std::filesystem::is_regular_file(path, error) && access(path.c_str(), X_OK) == 0) {
            return path;
        }
    }
    return std::nullopt;
}
#endif

struct DecodeResult {
    int exit_code{-1};
    bool timed_out{};
    std::string output;
    std::string errors;
};

#ifdef _WIN32
inline DecodeResult Decode(const std::filesystem::path& ffmpeg,
                           const std::filesystem::path& input) {
    DecodeResult result;
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read_out{}, write_out{}, read_err{}, write_err{};
    if (!CreatePipe(&read_out, &write_out, &security, 0) ||
        !CreatePipe(&read_err, &write_err, &security, 0)) {
        if (read_out) {
            CloseHandle(read_out);
        }
        if (write_out) {
            CloseHandle(write_out);
        }
        result.errors = "CreatePipe failed";
        return result;
    }
    SetHandleInformation(read_out, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(read_err, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = L"\"" + ffmpeg.native() + L"\" -nostdin -v error -i \"" + input.native() +
                       L"\" -fps_mode passthrough -f framemd5 -";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write_out;
    startup.hStdError = write_err;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(ffmpeg.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &process)) {
        result.errors = "CreateProcessW failed: " + std::to_string(GetLastError());
        CloseHandle(write_out);
        CloseHandle(read_out);
        CloseHandle(write_err);
        CloseHandle(read_err);
        return result;
    }
    CloseHandle(write_out);
    CloseHandle(write_err);
    CloseHandle(process.hThread);
    const auto read_available = [](HANDLE pipe, std::string& destination) {
        DWORD available{};
        while (PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) && available) {
            std::array<char, 4096> chunk{};
            DWORD read{};
            const DWORD count = std::min<DWORD>(available, static_cast<DWORD>(chunk.size()));
            if (!ReadFile(pipe, chunk.data(), count, &read, nullptr) || !read) {
                break;
            }
            destination.append(chunk.data(), read);
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + 120s;
    for (;;) {
        read_available(read_out, result.output);
        read_available(read_err, result.errors);
        if (WaitForSingleObject(process.hProcess, 10) == WAIT_OBJECT_0) {
            read_available(read_out, result.output);
            read_available(read_err, result.errors);
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(process.hProcess, 124);
            WaitForSingleObject(process.hProcess, 5000);
            result.timed_out = true;
            break;
        }
    }
    DWORD code{};
    GetExitCodeProcess(process.hProcess, &code);
    result.exit_code = static_cast<int>(code);
    CloseHandle(process.hProcess);
    CloseHandle(read_out);
    CloseHandle(read_err);
    return result;
}
#else
inline DecodeResult Decode(const std::filesystem::path& ffmpeg,
                           const std::filesystem::path& input) {
    DecodeResult result;
    using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    File out(std::tmpfile(), &std::fclose);
    File err(std::tmpfile(), &std::fclose);
    if (!out || !err) {
        result.errors = "tmpfile failed";
        return result;
    }
    const int out_fd = fileno(out.get());
    const int err_fd = fileno(err.get());
    if (out_fd < 0 || err_fd < 0) {
        result.errors = "fileno failed";
        return result;
    }
    const char* executable = ffmpeg.c_str();
    const char* input_path = input.c_str();
    char* const args[] = {
        const_cast<char*>(executable),  const_cast<char*>("-nostdin"),
        const_cast<char*>("-v"),        const_cast<char*>("error"),
        const_cast<char*>("-i"),        const_cast<char*>(input_path),
        const_cast<char*>("-fps_mode"), const_cast<char*>("passthrough"),
        const_cast<char*>("-f"),        const_cast<char*>("framemd5"),
        const_cast<char*>("-"),         nullptr,
    };
    const pid_t child = fork();
    if (child < 0) {
        result.errors = "fork failed";
        return result;
    }
    if (child == 0) {
        if (dup2(out_fd, STDOUT_FILENO) < 0 || dup2(err_fd, STDERR_FILENO) < 0) {
            _exit(127);
        }
        execv(executable, args);
        _exit(127);
    }
    struct ChildGuard {
        pid_t pid;
        bool reaped{};
        void KillAndReap() {
            if (!reaped) {
                kill(pid, SIGKILL);
                int status{};
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                }
                reaped = true;
            }
        }
        ~ChildGuard() {
            KillAndReap();
        }
    } guard{child, false};
    const auto deadline = std::chrono::steady_clock::now() + 120s;
    int status{};
    for (;;) {
        const pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child) {
            guard.reaped = true;
            result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            break;
        }
        if (waited < 0 && errno != EINTR) {
            const int wait_error = errno;
            if (wait_error == ECHILD) {
                guard.reaped = true;
            } else {
                guard.KillAndReap();
            }
            result.errors = "waitpid failed";
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            guard.KillAndReap();
            result.timed_out = true;
            break;
        }
        std::this_thread::sleep_for(10ms);
    }
    const auto read_file = [](std::FILE* file, std::string& text) {
        std::rewind(file);
        std::array<char, 4096> chunk{};
        while (const std::size_t size = std::fread(chunk.data(), 1, chunk.size(), file)) {
            text.append(chunk.data(), size);
        }
    };
    read_file(out.get(), result.output);
    read_file(err.get(), result.errors);
    return result;
}
#endif

struct FrameHashes {
    int count{};
    std::set<std::string> unique;
    bool dimensions{};
};

inline FrameHashes ParseHashes(const std::string& output, u32 width, u32 height) {
    FrameHashes hashes;
    std::istringstream lines(output);
    std::string line;
    const auto dimensions = std::to_string(width) + "x" + std::to_string(height);
    while (std::getline(lines, line)) {
        if (line.starts_with("#dimensions") && line.find(dimensions) != std::string::npos) {
            hashes.dimensions = true;
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto comma = line.rfind(',');
        if (comma == std::string::npos) {
            continue;
        }
        std::string hash = line.substr(comma + 1);
        hash.erase(
            std::remove_if(hash.begin(), hash.end(),
                           [](unsigned char c) { return c == ' ' || c == '\r' || c == '\t'; }),
            hash.end());
        if (!hash.empty()) {
            ++hashes.count;
            hashes.unique.insert(hash);
        }
    }
    return hashes;
}

inline void FillPattern(std::vector<u8>& data, u32 width, u32 height, u32 frame) {
    const u32 block_x = (frame * 17) % (width - 32);
    for (u32 y = 0; y < height; ++y) {
        for (u32 x = 0; x < width; ++x) {
            const auto p = (static_cast<std::size_t>(y) * width + x) * 4;
            data[p] = static_cast<u8>((x + frame) % 256);
            data[p + 1] = static_cast<u8>((y + frame * 3) % 256);
            data[p + 2] = static_cast<u8>((x / 4 + y / 4) % 256);
            data[p + 3] = 255;
            if (x >= block_x && x < block_x + 32 && y >= 32 && y < 64) {
                data[p] = 255;
                data[p + 1] = 255;
                data[p + 2] = 255;
            }
            if (x < 16 && y < 16) {
                data[p] = static_cast<u8>(frame);
                data[p + 1] = static_cast<u8>(frame * 7);
                data[p + 2] = static_cast<u8>(frame * 13);
            }
        }
    }
}

} // namespace RecordingIntegration
