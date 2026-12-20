#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

namespace lantern {

using ProgressCallback = std::function<void(std::uint64_t, std::uint64_t)>;
using StatusCallback = std::function<void(const std::string&)>;

inline constexpr std::uint16_t default_port = 45987;

std::filesystem::path path_from_utf8(std::string_view value);

void send_file(const std::string& ipv4_address,
               std::uint16_t port,
               const std::filesystem::path& file,
               std::stop_token stop,
               ProgressCallback on_progress,
               StatusCallback on_status);

void run_receiver(const std::filesystem::path& output_directory,
                  std::uint16_t port,
                  std::stop_token stop,
                  ProgressCallback on_progress,
                  StatusCallback on_status);

} // namespace lantern
