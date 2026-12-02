// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>

struct TempDirectory {
    std::filesystem::path path;
    TempDirectory()
    {
        const auto root = std::filesystem::temp_directory_path();
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto prefix = "libft8-test." + std::to_string(timestamp) + ".";
        for (int attempt = 0; attempt < 100; ++attempt) {
            path = root / (prefix + std::to_string(attempt));
            if (std::filesystem::create_directory(path)) return;
        }
        throw std::runtime_error("Cannot create test directory");
    }

    ~TempDirectory()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
};
