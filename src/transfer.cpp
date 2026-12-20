#include "lantern/transfer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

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
            throw std::runtime_error("Unable to initialize Windows sockets.");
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
                throw std::runtime_error(socket_error("Configuring socket"));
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
    return std::string(operation) + " failed (socket error " +
           std::to_string(WSAGetLastError()) + ").";
#else
    return std::string(operation) + " failed: " + std::strerror(errno);
#endif
}

bool wait_for_socket(NativeSocket socket, bool writing, std::stop_token stop) {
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
        timeval timeout{};
        timeout.tv_usec = 200000;
#ifdef _WIN32
        const int ready = select(0, writing ? nullptr : &read_set,
                                 writing ? &write_set : nullptr, nullptr, &timeout);
#else
        const int ready = select(socket + 1, writing ? nullptr : &read_set,
                                 writing ? &write_set : nullptr, nullptr, &timeout);
#endif
        if (ready > 0) {
            return true;
        }
        if (ready < 0) {
            throw std::runtime_error(socket_error("Waiting for socket"));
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
            throw std::runtime_error(socket_error("Sending data"));
        }
        sent += static_cast<std::size_t>(count);
    }
    return true;
}

bool receive_exact(NativeSocket socket, char* data, std::size_t size, std::stop_token stop) {
    std::size_t received = 0;
    while (received < size) {
        if (!wait_for_socket(socket, false, stop)) {
            return false;
        }
#ifdef _WIN32
        const int count = ::recv(socket, data + received,
                                 static_cast<int>(std::min<std::size_t>(
                                     size - received, std::numeric_limits<int>::max())),
                                 0);
#else
        const auto count = ::recv(socket, data + received, size - received, 0);
#endif
        if (count == 0) {
            throw std::runtime_error("The connection closed before the transfer finished.");
        }
        if (count < 0) {
            throw std::runtime_error(socket_error("Receiving data"));
        }
        received += static_cast<std::size_t>(count);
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
    throw std::runtime_error("Unable to choose an unused destination filename.");
}

void receive_one(NativeSocket listener,
                const std::filesystem::path& output_directory,
                std::stop_token stop,
                const ProgressCallback& on_progress,
                const StatusCallback& on_status) {
    if (!wait_for_socket(listener, false, stop)) {
        return;
    }

    sockaddr_in peer{};
#ifdef _WIN32
    int peer_size = sizeof(peer);
#else
    socklen_t peer_size = sizeof(peer);
#endif
    Socket client(accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_size));
    if (!client) {
        throw std::runtime_error(socket_error("Accepting connection"));
    }

    std::array<char, 16> header{};
    if (!receive_exact(client.get(), header.data(), header.size(), stop)) {
        return;
    }
    if (std::string_view(header.data(), 4) != "LFT1") {
        throw std::runtime_error("The sender used an unsupported transfer protocol.");
    }

    const auto name_size = read_u32(header.data() + 4);
    const auto file_size = read_u64(header.data() + 8);
    if (name_size == 0 || name_size > max_filename_size) {
        throw std::runtime_error("The sender supplied an invalid filename.");
    }

    std::string incoming_name(name_size, '\0');
    if (!receive_exact(client.get(), incoming_name.data(), incoming_name.size(), stop)) {
        return;
    }
    if (incoming_name.find_first_of("/\\:") != std::string::npos ||
        incoming_name == "." || incoming_name == ".." ||
        incoming_name.find('\0') != std::string::npos) {
        throw std::runtime_error("The sender supplied an unsafe filename.");
    }
    const auto filename = path_from_utf8_impl(incoming_name);
    std::filesystem::create_directories(output_directory);

    const auto destination = unique_destination(output_directory, filename);
    const auto temp_suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    auto temporary_name = destination.filename();
    temporary_name += ".";
    temporary_name += std::to_string(temp_suffix);
    temporary_name += ".part";
    const auto temporary = destination.parent_path() / temporary_name;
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
        throw std::runtime_error("Unable to create the received file.");
    }
    if (on_status) {
        on_status("Receiving " + incoming_name);
    }
    std::vector<char> buffer(buffer_size);
    std::uint64_t completed = 0;
    while (completed < file_size) {
        const auto amount = static_cast<std::size_t>(
            std::min<std::uint64_t>(buffer.size(), file_size - completed));
        if (!receive_exact(client.get(), buffer.data(), amount, stop)) {
            return;
        }
        output.write(buffer.data(), static_cast<std::streamsize>(amount));
        if (!output) {
            throw std::runtime_error("Writing the received file failed.");
        }
        completed += amount;
        if (on_progress) {
            on_progress(completed, file_size);
        }
    }
    output.close();
    if (!output) {
        throw std::runtime_error("Finalizing the received file failed.");
    }

    std::filesystem::rename(temporary, destination);
    cleanup.keep = true;
    const char acknowledgement = 1;
    if (!send_all(client.get(), &acknowledgement, 1, stop)) {
        if (on_status) {
            on_status("File saved; sender disconnected before confirmation.");
        }
        return;
    }
    if (on_status) {
        on_status("Saved " + path_to_utf8(destination));
    }
}

} // namespace

std::filesystem::path path_from_utf8(std::string_view value) {
    return path_from_utf8_impl(value);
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
        throw std::runtime_error("Unable to read the selected file: " + file_error.message());
    }
    std::ifstream input(file, std::ios::binary);
    if (!input) {
        throw std::runtime_error("Unable to open the selected file.");
    }

    const auto filename = path_to_utf8(file.filename());
    if (filename.empty() || filename.size() > max_filename_size ||
        filename.find('\0') != std::string::npos) {
        throw std::runtime_error("The selected filename is empty or too long.");
    }

    Socket connection(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!connection) {
        throw std::runtime_error(socket_error("Creating socket"));
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, ipv4_address.c_str(), &address.sin_addr) != 1) {
        throw std::runtime_error("Enter a valid IPv4 address.");
    }
    if (connect(connection.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        throw std::runtime_error(socket_error("Connecting to receiver"));
    }

    std::array<char, 16> header{};
    std::copy_n("LFT1", 4, header.data());
    write_u32(header.data() + 4, static_cast<std::uint32_t>(filename.size()));
    write_u64(header.data() + 8, file_size);
    if (!send_all(connection.get(), header.data(), header.size(), stop) ||
        !send_all(connection.get(), filename.data(), filename.size(), stop)) {
        if (on_status) {
            on_status("Transfer cancelled.");
        }
        return;
    }

    std::vector<char> buffer(buffer_size);
    std::uint64_t completed = 0;
    while (completed < file_size) {
        if (stop.stop_requested()) {
            if (on_status) {
                on_status("Transfer cancelled.");
            }
            return;
        }
        const auto amount = static_cast<std::size_t>(
            std::min<std::uint64_t>(buffer.size(), file_size - completed));
        input.read(buffer.data(), static_cast<std::streamsize>(amount));
        const auto read = input.gcount();
        if (read <= 0) {
            throw std::runtime_error("Reading the selected file failed during transfer.");
        }
        if (!send_all(connection.get(), buffer.data(), static_cast<std::size_t>(read), stop)) {
            if (on_status) {
                on_status("Transfer cancelled.");
            }
            return;
        }
        completed += static_cast<std::uint64_t>(read);
        if (on_progress) {
            on_progress(completed, file_size);
        }
    }

    char acknowledgement = 0;
    if (!receive_exact(connection.get(), &acknowledgement, 1, stop)) {
        if (on_status) {
            on_status("Transfer cancelled.");
        }
        return;
    }
    if (acknowledgement != 1) {
        throw std::runtime_error("The receiver did not confirm the saved file.");
    }
    if (on_status) {
        on_status("Transfer complete.");
    }
}

void run_receiver(const std::filesystem::path& output_directory,
                  std::uint16_t port,
                  std::stop_token stop,
                  ProgressCallback on_progress,
                  StatusCallback on_status) {
    SocketRuntime runtime;
    Socket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!listener) {
        throw std::runtime_error(socket_error("Creating receiver socket"));
    }

    int reuse = 1;
#ifdef _WIN32
    if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse)) != 0) {
#else
    if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
#endif
        throw std::runtime_error(socket_error("Configuring receiver socket"));
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);
    if (bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        throw std::runtime_error(socket_error("Binding receiver socket"));
    }
    sockaddr_in bound_address{};
#ifdef _WIN32
    int bound_address_size = sizeof(bound_address);
#else
    socklen_t bound_address_size = sizeof(bound_address);
#endif
    if (getsockname(listener.get(), reinterpret_cast<sockaddr*>(&bound_address),
                    &bound_address_size) != 0) {
        throw std::runtime_error(socket_error("Reading receiver port"));
    }
    const auto bound_port = ntohs(bound_address.sin_port);
    if (listen(listener.get(), SOMAXCONN) != 0) {
        throw std::runtime_error(socket_error("Listening for incoming transfers"));
    }
    if (on_status) {
        on_status("Listening on port " + std::to_string(bound_port) +
                  "; received files are saved in " + path_to_utf8(output_directory));
    }

    while (!stop.stop_requested()) {
        try {
            receive_one(listener.get(), output_directory, stop, on_progress, on_status);
        } catch (const std::exception& error) {
            if (on_status) {
                on_status(std::string("Transfer failed: ") + error.what());
            }
        }
    }
}

} // namespace lantern
