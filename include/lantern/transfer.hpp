#pragma once

#include <vector>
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

// Per-process payload limits, in bytes per second. Zero means unlimited.
void set_transfer_limits(std::uint64_t download, std::uint64_t upload);

void send_file(const std::string& ipv4_address,
               std::uint16_t port,
               const std::filesystem::path& file,
               std::stop_token stop,
               ProgressCallback on_progress,
               StatusCallback on_status);

struct RemoteFile {
    std::string name;
    std::uint64_t size;
};

using SharedFiles = std::vector<std::filesystem::path>;
using ShareProvider = std::function<SharedFiles()>;
inline constexpr std::size_t max_shares = 4096;

std::vector<RemoteFile> list_files(const std::string& address, std::uint16_t port,
                                   std::stop_token stop);
struct DownloadControl {
    std::function<bool()> pause_requested;
    std::function<void(std::stop_token)> wait_for_resume;
    std::function<void(const std::filesystem::path&)> location;
};

void download_file(const std::string& address, std::uint16_t port, const RemoteFile& file,
                   const std::filesystem::path& directory, std::stop_token stop,
                   ProgressCallback progress, StatusCallback status,
                   const DownloadControl& control = {});

inline constexpr std::uint16_t discovery_port = 45988;
// Peers announce the standard Lantern service. Only use the datagram source as the IP.
void discover_devices(std::stop_token stop, const StatusCallback& on_device);

void run_receiver(const std::filesystem::path& output_directory,
                  std::uint16_t port,
                  std::stop_token stop,
                  ProgressCallback on_progress,
                  StatusCallback on_status,
                  ShareProvider shares = {});

} // namespace lantern
