#include "lantern/transfer.hpp"

#include <algorithm>
#include <array>
#include <thread>
#include <condition_variable>
#include <chrono>
#include <fstream>
#include <limits>
#include <mutex>
#include <atomic>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>
#include <set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace lantern {
namespace {

constexpr std::size_t buffer_size = 256 * 1024;
constexpr std::uint32_t max_filename_size = 4096;

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket invalid_socket = INVALID_SOCKET;

void close_socket(NativeSocket socket) noexcept {
    closesocket(socket);
}

class SocketRuntime {
public:
    SocketRuntime() {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            throw std::runtime_error("无法初始化 Windows 网络组件。");
        }
    }

    ~SocketRuntime() {
        WSACleanup();
    }
};
#else
using NativeSocket = int;
constexpr NativeSocket invalid_socket = -1;

void close_socket(NativeSocket socket) noexcept {
    close(socket);
}

class SocketRuntime {};
#endif

std::string socket_error(const char* operation);

class Socket {
public:
    explicit Socket(NativeSocket value = invalid_socket) : value_(value) {
#if defined(SO_NOSIGPIPE)
        if (value_ != invalid_socket) {
            int enabled = 1;
            if (setsockopt(value_, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) {
                close_socket(value_);
                value_ = invalid_socket;
                throw std::runtime_error(socket_error("配置套接字失败"));
            }
        }
#endif
    }
    ~Socket() {
        if (value_ != invalid_socket) {
            close_socket(value_);
        }
    }

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : value_(other.release()) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) {
            if (value_ != invalid_socket) {
                close_socket(value_);
            }
            value_ = other.release();
        }
        return *this;
    }

    NativeSocket get() const noexcept {
        return value_;
    }

    NativeSocket release() noexcept {
        const auto value = value_;
        value_ = invalid_socket;
        return value;
    }

    explicit operator bool() const noexcept {
        return value_ != invalid_socket;
    }

private:
    NativeSocket value_;
};

std::string socket_error(const char* operation) {
#ifdef _WIN32
    return std::string(operation) + "（套接字错误 " +
           std::to_string(WSAGetLastError()) + "）。";
#else
    return std::string(operation) + "（系统错误 " + std::to_string(errno) + "）。";
#endif
}

bool wait_for_socket(NativeSocket socket, bool writing, std::stop_token stop, bool listener = false) {
    const auto start = std::chrono::steady_clock::now();
    while (!stop.stop_requested()) {
        fd_set read_set;
        fd_set write_set;
        FD_ZERO(&read_set);
        FD_ZERO(&write_set);
        if (writing) {
            FD_SET(socket, &write_set);
        } else {
            FD_SET(socket, &read_set);
        }
        fd_set errors;
        FD_ZERO(&errors);
        FD_SET(socket, &errors);
        timeval timeout{};
        timeout.tv_usec = 200000;
#ifdef _WIN32
        const int ready = select(0, writing ? nullptr : &read_set,
                                 writing ? &write_set : nullptr, &errors, &timeout);
#else
        const int ready = select(socket + 1, writing ? nullptr : &read_set,
                                 writing ? &write_set : nullptr, &errors, &timeout);
#endif
        if (ready > 0) {
            return true;
        }
        if (!listener && std::chrono::steady_clock::now() - start > std::chrono::seconds(30)) {
            throw std::runtime_error("网络等待超时。");
        }
        if (ready < 0) {
            throw std::runtime_error(socket_error("等待网络套接字失败"));
        }
    }
    return false;
}

bool send_all(NativeSocket socket, const char* data, std::size_t size, std::stop_token stop) {
    std::size_t sent = 0;
    while (sent < size) {
        if (!wait_for_socket(socket, true, stop)) {
            return false;
        }
#ifdef _WIN32
        const int count = ::send(socket, data + sent,
                                 static_cast<int>(std::min<std::size_t>(
                                     size - sent, std::numeric_limits<int>::max())),
#if defined(MSG_NOSIGNAL)
                                 MSG_NOSIGNAL);
#else
                                 0);
#endif
#else
        const auto count = ::send(socket, data + sent, size - sent,
#if defined(MSG_NOSIGNAL)
                                  MSG_NOSIGNAL);
#else
                                  0);
#endif
#endif
        if (count <= 0) {
            throw std::runtime_error(socket_error("发送数据失败"));
        }
        sent += static_cast<std::size_t>(count);
    }
    return true;
}

std::size_t receive_some(NativeSocket socket, char* data, std::size_t size, std::stop_token stop) {
    if (!wait_for_socket(socket, false, stop)) return 0;
#ifdef _WIN32
    const int count = ::recv(socket, data, static_cast<int>(
        std::min<std::size_t>(size, std::numeric_limits<int>::max())), 0);
#else
    const auto count = ::recv(socket, data, size, 0);
#endif
    if (count == 0) throw std::runtime_error("连接在文件传输完成前已断开。");
    if (count < 0) throw std::runtime_error(socket_error("接收数据失败"));
    return static_cast<std::size_t>(count);
}

bool receive_exact(NativeSocket socket, char* data, std::size_t size, std::stop_token stop) {
    std::size_t received = 0;
    while (received < size) {
        const auto count = receive_some(socket, data + received, size - received, stop);
        if (!count) return false;
        received += count;
    }
    return true;
}

void write_u32(char* output, std::uint32_t value) {
    output[0] = static_cast<char>((value >> 24) & 0xff);
    output[1] = static_cast<char>((value >> 16) & 0xff);
    output[2] = static_cast<char>((value >> 8) & 0xff);
    output[3] = static_cast<char>(value & 0xff);
}

std::uint32_t read_u32(const char* input) {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(input[0])) << 24) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(input[1])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(input[2])) << 8) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(input[3]));
}

void write_u64(char* output, std::uint64_t value) {
    for (int i = 7; i >= 0; --i) {
        output[i] = static_cast<char>(value & 0xff);
        value >>= 8;
    }
}

std::uint64_t read_u64(const char* input) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = (value << 8) | static_cast<unsigned char>(input[i]);
    }
    return value;
}

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

std::filesystem::path path_from_utf8_impl(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const unsigned char character : value) {
        encoded.push_back(static_cast<char8_t>(character));
    }
    return std::filesystem::path(encoded);
}

std::filesystem::path unique_destination(const std::filesystem::path& folder,
                                         const std::filesystem::path& filename) {
    auto candidate = folder / filename;
    if (!std::filesystem::exists(candidate)) {
        return candidate;
    }
    for (std::uint32_t suffix = 1; suffix != std::numeric_limits<std::uint32_t>::max(); ++suffix) {
        const auto name = path_to_utf8(filename.stem()) + " (" + std::to_string(suffix) + ")" +
                          path_to_utf8(filename.extension());
        candidate = folder / path_from_utf8_impl(name);
        if (!std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    throw std::runtime_error("无法为接收文件分配未占用的文件名。");
}

Socket connect_to(const std::string& ipv4_address, std::uint16_t port, std::stop_token stop) {
    Socket connection(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!connection) {
        throw std::runtime_error(socket_error("创建网络套接字失败"));
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, ipv4_address.c_str(), &address.sin_addr) != 1) {
        throw std::runtime_error("请输入有效的 IPv4 地址。");
    }
    const auto fd = connection.get();
#ifdef _WIN32
    u_long mode = 1;
    if (ioctlsocket(fd, FIONBIO, &mode)) throw std::runtime_error("无法配置连接。");
#else
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        throw std::runtime_error("无法配置连接。");
#endif
    if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
#ifdef _WIN32
        const bool pending = WSAGetLastError() == WSAEWOULDBLOCK;
        int length = sizeof(int);
#else
        const bool pending = errno == EINPROGRESS;
        socklen_t length = sizeof(int);
#endif
        int error = 0;
        if (!pending || !wait_for_socket(fd, true, stop) ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) || error)
            throw std::runtime_error("连接接收方失败。");
    }
#ifdef _WIN32
    mode = 0;
    if (ioctlsocket(fd, FIONBIO, &mode)) throw std::runtime_error("无法恢复连接模式。");
#else
    if (fcntl(fd, F_SETFL, flags) < 0) throw std::runtime_error("无法恢复连接模式。");
#endif
    return connection;
}

// All messages use the original 16-byte envelope: verb, name length/count, byte size.
using Header = std::array<char, 16>;

void send_header(NativeSocket socket, std::string_view verb, std::uint32_t count,
                 std::uint64_t size, std::stop_token stop) {
    Header header{};
    std::copy_n(verb.data(), 4, header.data());
    write_u32(header.data() + 4, count);
    write_u64(header.data() + 8, size);
    if (!send_all(socket, header.data(), header.size(), stop)) {
        throw std::runtime_error("请求已取消。");
    }
}

Header read_header(NativeSocket socket, std::stop_token stop) {
    Header header{};
    if (!receive_exact(socket, header.data(), header.size(), stop)) {
        throw std::runtime_error("请求已取消。");
    }
    return header;
}

std::string_view verb(const Header& header) {
    return {header.data(), 4};
}

bool valid_name(std::string_view name) {
    return !name.empty() && name.size() <= max_filename_size &&
           name.back() != '.' && name.back() != ' ' &&
           name.find_first_of("/\\:") == name.npos &&
           std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32; });
}

RemoteFile read_entry(NativeSocket socket, const Header& header, std::stop_token stop,
                      std::string_view expected = "LFT1") {
    const auto length = read_u32(header.data() + 4);
    if (verb(header) != expected || !length || length > max_filename_size) {
        throw std::runtime_error("文件已变化或取消共享，请刷新列表。");
    }
    std::string name(length, '\0');
    if (!receive_exact(socket, name.data(), length, stop) || !valid_name(name)) {
        throw std::runtime_error("无效的文件名。");
    }
    return {name, read_u64(header.data() + 8)};
}

void send_entry(NativeSocket socket, const RemoteFile& file, std::stop_token stop,
                std::string_view command = "LFT1") {
    if (!valid_name(file.name)) {
        throw std::runtime_error("文件名无效。");
    }
    send_header(socket, command, static_cast<std::uint32_t>(file.name.size()), file.size, stop);
    if (!send_all(socket, file.name.data(), file.name.size(), stop)) {
        throw std::runtime_error("请求已取消。");
    }
}

// Reserve short time slots across all streams in one direction. Waits are
// interruptible so cancelling a throttled download never waits for the queue.
class Bandwidth {
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    std::condition_variable_any changed;
    Clock::time_point next{};
    std::uint64_t rate = 0;
public:
    void set(std::uint64_t value) {
        std::lock_guard lock(mutex);
        if (value == rate) return;
        rate = value;
        next = Clock::now();
        changed.notify_all();
    }

    std::size_t chunk(std::size_t wanted) {
        std::lock_guard lock(mutex);
        return rate ? std::min<std::uint64_t>(wanted, std::max<std::uint64_t>(1, rate / 32)) : wanted;
    }

    std::size_t reserve(std::size_t wanted, std::stop_token stop) {
        std::unique_lock lock(mutex);
        const auto limit = rate;
        if (!limit) return wanted;
        auto bytes = std::min<std::uint64_t>(wanted, std::max<std::uint64_t>(1, limit / 32));
        next = std::max(next, Clock::now()) +
               std::chrono::nanoseconds(bytes * 1000000000ULL / limit);
        const auto deadline = next;
        changed.wait_until(lock, stop, deadline, [&] { return rate != limit; });
        return bytes;
    }
};

Bandwidth incoming, outgoing;

void write_file_data(NativeSocket socket, std::ifstream& input, const RemoteFile& file,
                     std::stop_token stop, const ProgressCallback& on_progress,
                     const StatusCallback& on_status, std::uint64_t offset = 0,
                     const std::uint64_t* revision = nullptr) {
    const auto file_size = file.size;
    if (offset && !input.seekg(static_cast<std::streamoff>(offset)))
        throw std::runtime_error("无法定位续传位置。");
    send_entry(socket, file, stop, revision ? "LFT2" : "LFT1");
    if (revision) send_header(socket, "POS2", 0, *revision, stop);
    if (on_progress) on_progress(offset, file_size);
    std::vector<char> buffer(buffer_size);
    std::uint64_t completed = offset;
    while (completed < file_size) {
        if (stop.stop_requested()) {
            if (on_status) {
                on_status("传输已取消。");
            }
            return;
        }
        const auto amount = outgoing.reserve(
            std::min<std::uint64_t>(buffer.size(), file_size - completed), stop);
        if (stop.stop_requested()) return;
        input.read(buffer.data(), static_cast<std::streamsize>(amount));
        const auto read = input.gcount();
        if (read <= 0) {
            throw std::runtime_error("传输过程中读取所选文件失败。");
        }
        if (!send_all(socket, buffer.data(), static_cast<std::size_t>(read), stop)) {
            if (on_status) {
                on_status("传输已取消。");
            }
            return;
        }
        completed += static_cast<std::uint64_t>(read);
        if (on_progress) {
            on_progress(completed, file_size);
        }
    }

    char acknowledgement = 0;
    if (!receive_exact(socket, &acknowledgement, 1, stop)) {
        if (on_status) {
            on_status("传输已取消。");
        }
        return;
    }
    if (acknowledgement != 1) {
        throw std::runtime_error("接收方未确认文件已保存。");
    }
    if (on_status) {
        on_status("传输完成。");
    }
}

void save_file(NativeSocket socket, const RemoteFile& entry,
               const std::filesystem::path& output_directory, std::stop_token stop,
               const ProgressCallback& on_progress, const StatusCallback& on_status,
               const DownloadControl& control = {},
               const std::function<NativeSocket(std::uint64_t, const std::filesystem::path&)>& reconnect = {}) {
    const auto& incoming_name = entry.name;
    const auto file_size = entry.size;
    const auto filename = path_from_utf8_impl(incoming_name);
    if (filename.has_parent_path() || path_to_utf8(filename) != incoming_name) {
        throw std::runtime_error("无效的接收文件名。");
    }
    std::filesystem::create_directories(output_directory);

    static std::atomic_uint64_t next_id{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto temporary = output_directory /
        ((reconnect ? "Lantern-" : ".lantern-") + std::to_string(stamp) + "-" + std::to_string(next_id++) + ".part");
    struct RemoveTemporary {
        std::filesystem::path path;
        bool keep = false;
        ~RemoveTemporary() {
            if (!keep) {
                std::error_code ignored;
                std::filesystem::remove(path, ignored);
            }
        }
    } cleanup{temporary};

    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("无法创建接收文件，请检查磁盘空间和目录权限。");
    }
    if (control.location) control.location(temporary);
    if (on_status) {
        on_status("正在接收：" + incoming_name);
    }
    if (on_progress) on_progress(0, file_size);
    std::vector<char> buffer(buffer_size);
    std::uint64_t completed = 0;
    while (completed < file_size) {
        if (control.pause_requested && control.wait_for_resume && control.pause_requested() && reconnect) {
            output.flush();
            if (!output) throw std::runtime_error("暂停时写入磁盘失败。");
            socket = reconnect(completed, temporary);
            if (stop.stop_requested()) return;
        }
        // A slow sender may only provide a few bytes at a time. Report those
        // immediately instead of waiting for a full 256 KiB buffer.
        const auto capacity = incoming.chunk(std::min<std::uint64_t>(buffer.size(), file_size - completed));
        const auto amount = receive_some(socket, buffer.data(), capacity, stop);
        if (!amount) return;
        for (std::size_t left = amount; left; ) {
            left -= incoming.reserve(left, stop);
            if (stop.stop_requested()) return;
        }
        output.write(buffer.data(), static_cast<std::streamsize>(amount));
        if (!output) {
            throw std::runtime_error("写入接收文件失败，请检查磁盘空间和目录权限。");
        }
        completed += amount;
        if (on_progress) {
            on_progress(completed, file_size);
        }
    }
    if (stop.stop_requested()) return;
    output.close();
    if (!output) {
        throw std::runtime_error("保存接收文件失败。");
    }

    // The listener and a foreground download may finish the same name together.
    static std::mutex commit_mutex;
    std::filesystem::path destination;
    {
        std::lock_guard lock(commit_mutex);
        if (stop.stop_requested()) return;
        destination = unique_destination(output_directory, filename);
        std::filesystem::rename(temporary, destination);
    }
    cleanup.keep = true;
    if (control.location) control.location(destination);
    const char acknowledgement = 1;
    if (!send_all(socket, &acknowledgement, 1, stop)) {
        if (on_status) {
            on_status("文件已保存；发送方在收到确认前断开连接。");
        }
        return;
    }
    if (on_status) {
        on_status("已保存：" + path_to_utf8(destination));
    }
}

struct SharedEntry {
    std::filesystem::path path;
    std::string name;
};

// Rebuild on each LIST/GET so additions and removals are visible immediately.
// The wire format accepts a single filename, never a client-supplied path.
std::vector<SharedEntry> expand_shares(const SharedFiles& roots, std::stop_token stop) {
    namespace fs = std::filesystem;
    std::vector<SharedEntry> result;
    std::set<fs::path> seen;
    std::set<std::string> names;
    auto add = [&](const fs::path& path, const fs::path& relative) {
        if (!seen.insert(path.lexically_normal()).second) return;
        std::string prefix;
        for (const auto& part : relative.parent_path()) {
            prefix += path_to_utf8(part) + " - ";
        }
        const auto filename = path_to_utf8(path.filename());
        if (prefix.size() + filename.size() > 255) prefix.clear();
        auto name = prefix + filename;
        if (!valid_name(name)) return;
        for (int n = 2; !names.insert(name).second; ++n) {
            name = prefix + path_to_utf8(path.stem()) + " (" + std::to_string(n) +
                   ")" + path_to_utf8(path.extension());
        }
        result.push_back({path, std::move(name)});
    };
    for (const auto& root : roots) {
        if (stop.stop_requested() || result.size() >= max_shares) break;
        std::error_code ec;
        const auto status = fs::symlink_status(root, ec);
        if (fs::is_regular_file(status)) {
            add(root, root.filename());
            continue;
        }
        if (!fs::is_directory(status)) continue;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        while (!ec && it != fs::recursive_directory_iterator{} &&
               !stop.stop_requested() && result.size() < max_shares) {
            const auto& path = it->path();
            const auto name = path_to_utf8(path.filename());
            const auto type = it->symlink_status(ec);
            if (ec || name.starts_with('.') || fs::is_symlink(type)) {
                it.disable_recursion_pending();
            } else if (fs::is_regular_file(type) && !name.ends_with(".part")) {
                add(path, path.lexically_relative(root));
            }
            it.increment(ec);
        }
    }
    return result;
}

void receive_one(NativeSocket listener, std::mutex& accept_mutex,
                const std::filesystem::path& output_directory,
                std::stop_token stop,
                const ProgressCallback& on_progress,
                const StatusCallback& on_status, const ShareProvider& shares) {
    std::unique_lock accept_lock(accept_mutex);
    if (!wait_for_socket(listener, false, stop, true)) {
        return;
    }

    sockaddr_in peer{};
#ifdef _WIN32
    int peer_size = sizeof(peer);
#else
    socklen_t peer_size = sizeof(peer);
#endif
    Socket client(accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_size));
    accept_lock.unlock();
    if (!client) {
        throw std::runtime_error(socket_error("接受网络连接失败"));
    }

    const auto socket = client.get();
    const auto header = read_header(socket, stop);
    if (verb(header) == "LFT1") {
        save_file(socket, read_entry(socket, header, stop), output_directory,
                  stop, on_progress, on_status);
        return;
    }
    const bool listing = verb(header) == "LST1";
    const bool resumable = verb(header) == "GET2";
    if (!listing && !resumable && verb(header) != "GET1") {
        throw std::runtime_error("不支持的请求。");
    }
    const auto request = listing ? RemoteFile{} : read_entry(socket, header, stop, verb(header));
    std::uint64_t offset = 0;
    if (resumable) {
        const auto pos = read_header(socket, stop);
        offset = read_u64(pos.data() + 8);
        if (verb(pos) != "POS2" || offset > request.size)
            throw std::runtime_error("无效的续传位置。");
    }
    std::vector<RemoteFile> entries;
    // Only local selections supply paths. Never resolve a peer-supplied path.
    for (const auto& [path, name] : expand_shares(shares ? shares() : SharedFiles{}, stop)) {
        std::error_code ec;
        if ((!listing && name != request.name) ||
            !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec))) {
            continue;
        }
        const auto size = std::filesystem::file_size(path, ec);
        if (ec) continue;
        if (listing) {
            entries.push_back({name, size});
            if (entries.size() == max_shares) break;
        } else if (size == request.size) {
            std::ifstream input(path, std::ios::binary);
            if (!input) break;
            if (on_status) on_status("正在提供：" + name);
            std::uint64_t revision = 0;
            if (resumable) {
                revision = static_cast<std::uint64_t>(std::filesystem::last_write_time(path)
                                                      .time_since_epoch().count());
            }
            write_file_data(socket, input, request, stop, on_progress, on_status,
                            offset, resumable ? &revision : nullptr);
            return;
        }
    }
    if (!listing) {
        send_header(socket, "ERR1", 0, 0, stop);
        return;
    }
    send_header(socket, "LST1", static_cast<std::uint32_t>(entries.size()), 0, stop);
    for (const auto& entry : entries) send_entry(socket, entry, stop);
}

} // namespace

std::filesystem::path path_from_utf8(std::string_view value) {
    return path_from_utf8_impl(value);
}

void set_transfer_limits(std::uint64_t download, std::uint64_t upload) {
    incoming.set(download);
    outgoing.set(upload);
}

void send_file(const std::string& ipv4_address,
               std::uint16_t port,
               const std::filesystem::path& file,
               std::stop_token stop,
               ProgressCallback on_progress,
               StatusCallback on_status) {
    SocketRuntime runtime;
    std::error_code file_error;
    const auto file_size = std::filesystem::file_size(file, file_error);
    if (file_error) {
        throw std::runtime_error("无法读取所选文件（系统错误 " +
                                 std::to_string(file_error.value()) + "）。");
    }
    std::ifstream input(file, std::ios::binary);
    if (!input) {
        throw std::runtime_error("无法打开所选文件。");
    }

    const auto connection = connect_to(ipv4_address, port, stop);
    write_file_data(connection.get(), input, {path_to_utf8(file.filename()), file_size},
                    stop, on_progress, on_status);
}

std::vector<RemoteFile> list_files(const std::string& address, std::uint16_t port,
                                   std::stop_token stop) {
    SocketRuntime runtime;
    const auto connection = connect_to(address, port, stop);
    const auto socket = connection.get();
    send_header(socket, "LST1", 0, 0, stop);
    const auto header = read_header(socket, stop);
    const auto count = read_u32(header.data() + 4);
    if (verb(header) != "LST1" || count > max_shares) {
        throw std::runtime_error("对方返回了无效的文件列表。");
    }
    std::vector<RemoteFile> files;
    for (std::uint32_t i = 0; i < count; ++i) {
        files.push_back(read_entry(socket, read_header(socket, stop), stop));
    }
    return files;
}

void download_file(const std::string& address, std::uint16_t port, const RemoteFile& file,
                   const std::filesystem::path& directory, std::stop_token stop,
                   ProgressCallback progress, StatusCallback status, const DownloadControl& control) {
    SocketRuntime runtime;
    Socket connection;
    bool modern = control.pause_requested && control.wait_for_resume;
    std::uint64_t revision = 0;
    auto request = [&](std::uint64_t offset, bool first) {
        connection = connect_to(address, port, stop);
        auto socket = connection.get();
        send_entry(socket, file, stop, modern ? "GET2" : "GET1");
        if (modern) send_header(socket, "POS2", 0, offset, stop);
        const auto entry = read_entry(socket, read_header(socket, stop), stop,
                                      modern ? "LFT2" : "LFT1");
        if (entry.name != file.name || entry.size != file.size)
            throw std::runtime_error("远端文件信息已变化，请刷新。");
        if (modern) {
            const auto pos = read_header(socket, stop);
            const auto stamp = read_u64(pos.data() + 8);
            if (verb(pos) != "POS2" || (!first && stamp != revision))
                throw std::runtime_error("暂停期间源文件已变化，请重新下载。");
            revision = stamp;
        }
    };
    try {
        request(0, true);
    } catch (const std::runtime_error&) {
        if (!modern || stop.stop_requested()) throw;
        // Older peers only implement GET1.
        connection = Socket{};
        modern = false;
        request(0, true);
    }
    auto resume = [&](std::uint64_t offset, const std::filesystem::path& partial) {
        connection = Socket{};
        control.wait_for_resume(stop);
        if (stop.stop_requested()) return invalid_socket;
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(partial)) ||
            std::filesystem::file_size(partial) != offset)
            throw std::runtime_error("临时文件已变化，请重新下载。");
        request(offset, false);
        if (!modern && offset) {
            // A legacy peer must replay the prefix. Verify it before appending.
            std::ifstream saved(partial, std::ios::binary);
            std::vector<char> local(buffer_size), remote(buffer_size);
            while (offset) {
                const auto n = std::min<std::uint64_t>(offset, buffer_size);
                if (!receive_exact(connection.get(), remote.data(), n, stop)) return invalid_socket;
                if (!saved.read(local.data(), n) || !std::equal(local.begin(), local.begin()+n, remote.begin()))
                    throw std::runtime_error("源文件已变化，请重新下载。");
                offset -= n;
            }
        }
        return connection.get();
    };
    save_file(connection.get(), file, directory, stop, progress, status, control, resume);
}

void discover_devices(std::stop_token stop, const StatusCallback& on_device) {
    SocketRuntime runtime;
    Socket udp(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    int enabled = 1;
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_port = htons(discovery_port);
    if (!udp || setsockopt(udp.get(), SOL_SOCKET, SO_BROADCAST,
                           reinterpret_cast<const char*>(&enabled), sizeof(enabled)) ||
        bind(udp.get(), reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)))
        throw std::runtime_error("设备发现不可用，请检查 UDP 45988 或手动输入 IP");

    // Only announce our presence. No subnet probes or automatic TCP connections.
    endpoint.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    std::array<char, 16> beacon{'L','A','N','T','E','R','N','1'};
    using Clock = std::chrono::steady_clock;
    write_u64(beacon.data()+8, std::chrono::high_resolution_clock::now().time_since_epoch().count());
    auto next = Clock::now();
    while (!stop.stop_requested()) {
        if (Clock::now() >= next) {
            sendto(udp.get(), beacon.data(), static_cast<int>(beacon.size()), 0,
                   reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint));
            next = Clock::now() + std::chrono::seconds(3);
        }
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(udp.get(), &reads);
        timeval timeout{0, 200000};
        const int ready = select(static_cast<int>(udp.get()+1), &reads, nullptr, nullptr, &timeout);
        if (ready < 0) throw std::runtime_error("设备发现已停止，请手动输入 IP");
        if (!ready) continue;
        std::array<char, 17> packet{};
        sockaddr_in from{};
#ifdef _WIN32
        int size = sizeof(from);
#else
        socklen_t size = sizeof(from);
#endif
        const auto n = recvfrom(udp.get(), packet.data(), static_cast<int>(packet.size()), 0,
                                reinterpret_cast<sockaddr*>(&from), &size);
        if (n != 16 ||
            !std::equal(beacon.begin(), beacon.begin()+8, packet.begin()) ||
            std::equal(beacon.begin(), beacon.end(), packet.begin())) continue;
        char ip[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip))) on_device(ip);
    }
}

void run_receiver(const std::filesystem::path& output_directory,
                  std::uint16_t port,
                  std::stop_token stop,
                  ProgressCallback on_progress,
                  StatusCallback on_status,
                  ShareProvider shares) {
    SocketRuntime runtime;
    Socket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!listener) {
        throw std::runtime_error(socket_error("创建接收套接字失败"));
    }

    int reuse = 1;
#ifdef _WIN32
    if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse)) != 0) {
#else
    if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
#endif
        throw std::runtime_error(socket_error("配置接收套接字失败"));
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        throw std::runtime_error(socket_error("绑定接收端口失败"));
    }
    sockaddr_in bound_address{};
#ifdef _WIN32
    int bound_address_size = sizeof(bound_address);
#else
    socklen_t bound_address_size = sizeof(bound_address);
#endif
    if (getsockname(listener.get(), reinterpret_cast<sockaddr*>(&bound_address),
                    &bound_address_size) != 0) {
        throw std::runtime_error(socket_error("读取接收端口失败"));
    }
    const auto bound_port = ntohs(bound_address.sin_port);
    if (listen(listener.get(), SOMAXCONN) != 0) {
        throw std::runtime_error(socket_error("启动接收监听失败"));
    }
    if (on_status) {
        on_status("正在监听端口 " + std::to_string(bound_port) +
                  "；接收文件保存至 " + path_to_utf8(output_directory));
    }

    // Only accept is serialized. Independent clients can stream concurrently.
    std::mutex accept_mutex;
    std::stop_source shutdown;
    std::stop_callback interrupt(stop, [&] { shutdown.request_stop(); });
    std::vector<std::jthread> workers;
    for (int i = 0; i < 8; ++i) {
        workers.emplace_back([&](std::stop_token worker_stop) {
            std::stop_callback on_exit(worker_stop, [&] { shutdown.request_stop(); });
            while (!shutdown.stop_requested()) {
                try {
                    receive_one(listener.get(), accept_mutex, output_directory, shutdown.get_token(),
                                on_progress, on_status, shares);
                } catch (const std::exception& error) {
                    if (on_status) on_status(std::string("传输失败：") + error.what());
                }
            }
        });
    }
    for (auto& worker : workers) worker.join();
}

} // namespace lantern
