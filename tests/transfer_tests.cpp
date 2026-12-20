#include "lantern/transfer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void write_file(const std::filesystem::path& path, const std::vector<char>& bytes) {
    std::ofstream output(path, std::ios::binary);
    require(static_cast<bool>(output), "Could not create test input.");
    if (!bytes.empty()) {
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    require(static_cast<bool>(output), "Could not write test input.");
}

std::vector<char> read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input), "Could not open received test file.");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

struct TemporaryDirectory {
    std::filesystem::path path;

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

} // namespace

int main() {
    try {
        TemporaryDirectory temp{
            std::filesystem::temp_directory_path() /
            ("lantern-transfer-test-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))};
        const auto input_directory = temp.path / "input";
        const auto output_directory = temp.path / "received";
        std::filesystem::create_directories(input_directory);

        const auto source = input_directory / "sample.bin";
        std::vector<char> payload(2 * 1024 * 1024 + 17);
        for (std::size_t index = 0; index < payload.size(); ++index) {
            payload[index] = static_cast<char>((index * 37) & 0xff);
        }
        write_file(source, payload);
        const auto empty_source = input_directory / "empty.bin";
        write_file(empty_source, {});
        const auto unicode_source = input_directory / lantern::path_from_utf8("sample-文件.bin");
        const std::vector<char> unicode_payload{'L', 'A', 'N', 0, '!'};
        write_file(unicode_source, unicode_payload);

        std::mutex mutex;
        std::condition_variable changed;
        bool listening = false;
        std::uint16_t port = 0;
        int saved_count = 0;
        std::string receiver_error;

        std::atomic_bool sharing{true}, share_directory{false};
        write_file(input_directory / "private.txt", {'x'});
        std::jthread receiver([&](std::stop_token stop) {
            try {
                lantern::run_receiver(
                    output_directory, 0, stop, {},
                    [&](const std::string& status) {
                        std::lock_guard lock(mutex);
                        constexpr std::string_view prefix = "正在监听端口 ";
                        if (status.starts_with(prefix)) {
                            const auto end = status.find(';', prefix.size());
                            port = static_cast<std::uint16_t>(
                                std::stoul(status.substr(prefix.size(), end - prefix.size())));
                            listening = true;
                        } else if (status.starts_with("已保存：")) {
                            ++saved_count;
                        } else if (status.starts_with("传输失败：")) {
                            receiver_error = status;
                        }
                        changed.notify_all();
                    }, [&] {
                        if (share_directory.load()) return lantern::SharedFiles{output_directory};
                        return sharing.load() ? lantern::SharedFiles{source, empty_source, unicode_source}
                                              : lantern::SharedFiles{};
                    });
            } catch (const std::exception& error) {
                std::lock_guard lock(mutex);
                receiver_error = error.what();
                changed.notify_all();
            }
        });

        {
            std::unique_lock lock(mutex);
            require(changed.wait_for(lock, std::chrono::seconds(5), [&] {
                        return listening || !receiver_error.empty();
                    }),
                    "Receiver did not start listening.");
            require(receiver_error.empty(), receiver_error);
        }

        lantern::send_file("127.0.0.1", port, source, {}, {}, {});
        lantern::send_file("127.0.0.1", port, empty_source, {}, {}, {});
        lantern::send_file("127.0.0.1", port, source, {}, {}, {});
        lantern::send_file("127.0.0.1", port, unicode_source, {}, {}, {});

        {
            std::unique_lock lock(mutex);
            require(changed.wait_for(lock, std::chrono::seconds(5), [&] {
                        return saved_count == 4 || !receiver_error.empty();
                    }),
                    "Receiver did not finish all incoming files.");
            require(receiver_error.empty(), receiver_error);
        }

        const auto files = lantern::list_files("127.0.0.1", port, {});
        require(files.size() == 3 && files[0].name == "sample.bin" &&
                files[0].size == payload.size() && files[1].size == 0 &&
                files[2].name == "sample-文件.bin", "Invalid shared list.");
        const auto downloads = temp.path / "downloads";
        std::uint64_t previous = 0;
        int events = 0;
        lantern::download_file("127.0.0.1", port, files[0], downloads, {},
            [&](auto done, auto total) {
                require(total == payload.size() && done >= previous && done <= total,
                        "Invalid download progress.");
                previous = done;
                ++events;
            }, {});
        require(previous == payload.size() && events > 2, "Missing progress.");
        for (const auto& file : files) {
            lantern::download_file("127.0.0.1", port, file, downloads, {}, {}, {});
        }
        require(read_file(downloads / "sample.bin") == payload &&
                read_file(downloads / "sample (1).bin") == payload &&
                read_file(downloads / "empty.bin").empty() &&
                read_file(downloads / unicode_source.filename()) == unicode_payload,
                "Downloaded content mismatch.");
        // Pause twice, check the flushed file and ensure the listener is free.
        lantern::DownloadControl control;
        std::filesystem::path active;
        std::uint64_t written = 0;
        int pauses = 0;
        control.location = [&](const auto& path) { active = path; };
        control.pause_requested = [&] { return written > 0 && pauses < 2; };
        control.wait_for_resume = [&](std::stop_token) {
            require(active.extension() == ".part" && std::filesystem::file_size(active) == written,
                    "Paused file missing or not flushed.");
            require(lantern::list_files("127.0.0.1", port, {}).size() == 3,
                    "Pause blocked other clients.");
            ++pauses;
        };
        lantern::download_file("127.0.0.1", port, files[0], downloads, {},
            [&](auto done, auto) {
                require(done >= written, "Resume reset progress.");
                written = done;
            }, {}, control);
        require(pauses == 2 && active == downloads / "sample (2).bin" &&
                read_file(active) == payload, "Resumed download or final location incorrect.");

        std::stop_source cancel;
        control.pause_requested = [] { return true; };
        control.wait_for_resume = [&](std::stop_token) { cancel.request_stop(); };
        lantern::download_file("127.0.0.1", port, files[0], downloads, cancel.get_token(),
                               {}, {}, control);
        require(!std::filesystem::exists(active), "Cancelled download left temporary file.");

        std::stop_source active_cancel;
        control.pause_requested = [] { return false; };
        const auto cancelled_dir = temp.path / "cancelled";
        lantern::download_file("127.0.0.1", port, files[0], cancelled_dir,
            active_cancel.get_token(), [&](auto done, auto total) {
                if (done && done < total) active_cancel.request_stop();
            }, {}, control);
        require(active_cancel.stop_requested() && std::filesystem::is_empty(cancelled_dir),
                "Active cancellation left a partial or final file.");
        require(lantern::list_files("127.0.0.1", port, {}).size() == 3,
                "Service unavailable after cancellation.");
        control.pause_requested = [] { return true; };
        const auto original_time = std::filesystem::last_write_time(source);
        control.wait_for_resume = [&](std::stop_token) {
            std::filesystem::last_write_time(source, original_time + std::chrono::seconds(10));
        };
        bool changed_rejected = false;
        try {
            lantern::download_file("127.0.0.1", port, files[0], downloads, {}, {}, {}, control);
        } catch (const std::runtime_error& error) {
            changed_rejected = std::string(error.what()).find("源文件已变化") != std::string::npos;
        }
        require(changed_rejected && !std::filesystem::exists(active),
                "Source change did not invalidate the download.");

        // Both directions are exercised on loopback. The aggregate rate should
        // be one limit for the two clients, not one independent limit per file.
        for (bool upload : {true, false}) {
            const auto dir = temp.path / (upload ? "upload-limit" : "download-limit");
            constexpr auto rate = 4ULL * 1024 * 1024;
            lantern::set_transfer_limits(upload ? 0 : rate, upload ? rate : 0);
            std::atomic<int> started{0};
            auto transfer = [&] {
                lantern::download_file("127.0.0.1", port, files[0], dir, {},
                    [&](auto done, auto) {
                        if (done != 0) return;
                        ++started;
                        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                        while (started < 2 && std::chrono::steady_clock::now() < deadline)
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        require(started == 2, "Receiver serialized concurrent downloads.");
                    }, {});
            };
            const auto start = std::chrono::steady_clock::now();
            auto first = std::async(std::launch::async, transfer);
            auto second = std::async(std::launch::async, transfer);
            first.get();
            second.get();
            const double elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count();
            lantern::set_transfer_limits(0, 0);
            std::cout << (upload ? "Upload" : "Download") << " 4 MiB in " << elapsed << "s\n";
            require(elapsed >= 0.95, "Shared rate limit exceeded.");
            require(read_file(dir / "sample.bin") == payload &&
                    read_file(dir / "sample (1).bin") == payload, "Concurrent data mismatch.");
        }

        // Slow upstreams must report progress before an entire buffer arrives.
        std::stop_source slow_cancel;
        lantern::set_transfer_limits(0, 16 * 1024);
        lantern::download_file("127.0.0.1", port, files[0], cancelled_dir, slow_cancel.get_token(),
            [&](auto done, auto) {
                if (done) {
                    slow_cancel.request_stop();
                    require(done < 256 * 1024, "Slow transfer stalled until buffer filled.");
                }
            }, {});
        lantern::set_transfer_limits(0, 0);
        require(slow_cancel.stop_requested() && std::filesystem::is_empty(cancelled_dir),
                "Throttled transfer not cancelled cleanly.");
        auto rejected = [&](const lantern::RemoteFile& file) {
            try {
                lantern::download_file("127.0.0.1", port, file, downloads, {}, {}, {});
            } catch (const std::runtime_error&) {
                return true;
            }
            return false;
        };
        require(rejected({"private.txt", 1}), "Unshared file exposed.");
        require(rejected({"sample.bin", 1}), "Stale size accepted.");
        sharing = false;
        require(lantern::list_files("127.0.0.1", port, {}).empty() && rejected(files[0]),
                "Revoked share still accessible.");

        share_directory = true;
        require(lantern::list_files("127.0.0.1", port, {}).size() == 4,
                "Received files were not shared.");
        const auto sub = output_directory / "nested";
        std::filesystem::create_directories(sub / ".hidden");
        write_file(sub / ".hidden" / "secret.txt", {'x'});
        write_file(sub / "pending.part", {'x'});
        write_file(sub / "sample.bin", unicode_payload);
#ifndef _WIN32
        std::filesystem::create_directory_symlink(input_directory, sub / "link");
        std::filesystem::create_symlink(source, sub / "alias");
#endif
        const auto updated = lantern::list_files("127.0.0.1", port, {});
        const auto nested = std::find_if(updated.begin(), updated.end(), [](const auto& item) {
            return item.name == "nested - sample.bin";
        });
        require(updated.size() == 5 && nested != updated.end(), "Unexpected directory contents.");
        lantern::download_file("127.0.0.1", port, *nested, downloads, {}, {}, {});
        require(read_file(downloads / nested->name) == unicode_payload, "Wrong nested file.");
        std::filesystem::remove(sub / "sample.bin");
        require(rejected(*nested), "Removed file still shared.");

        receiver.request_stop();
        receiver.join();

        require(read_file(output_directory / "sample.bin") == payload,
                "The transferred file contents did not match.");
        require(read_file(output_directory / "sample (1).bin") == payload,
                "A repeated filename overwrote or corrupted the existing file.");
        require(std::filesystem::file_size(output_directory / "empty.bin") == 0,
                "An empty file was not transferred correctly.");
        require(read_file(output_directory / lantern::path_from_utf8("sample-文件.bin")) ==
                    unicode_payload,
                "The UTF-8 filename or file contents were not preserved.");
        std::cout << "Transfer integration tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Transfer integration test failed: " << error.what() << '\n';
        return 1;
    }
}
