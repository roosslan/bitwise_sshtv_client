#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#endif

#include "proxy.h"
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <stdexcept>

void closeProxySocket(socket_t socket) noexcept
{
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
}

namespace {

using Clock = std::chrono::steady_clock;
using Addresses = std::unique_ptr<addrinfo, decltype(&freeaddrinfo)>;

struct Socket {
    socket_t fd;

    explicit Socket(socket_t fd) : fd(fd) {}
    Socket(const Socket &) = delete;
    Socket(Socket &&other) noexcept : fd(other.release()) {}
    ~Socket() { if (fd != SSH_INVALID_SOCKET) closeProxySocket(fd); }

    socket_t release() { return std::exchange(fd, SSH_INVALID_SOCKET); }
};

#ifdef _WIN32
using SocketLength = int;
constexpr int sendFlags = 0;
bool inProgress() { return WSAGetLastError() == WSAEWOULDBLOCK; }
bool interrupted() { return WSAGetLastError() == WSAEINTR; }
bool nonblocking(socket_t fd, bool enabled)
{
    u_long mode = enabled;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
}
#else
using SocketLength = socklen_t;
constexpr int sendFlags = MSG_NOSIGNAL;
bool inProgress() { return errno == EINPROGRESS || errno == EAGAIN || errno == EWOULDBLOCK; }
bool interrupted() { return errno == EINTR; }
bool nonblocking(socket_t fd, bool enabled)
{
    const int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, enabled ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) == 0;
}
#endif

bool waitSocket(socket_t fd, bool writing, Clock::time_point deadline)
{
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0)
            throw std::runtime_error("Proxy connection timed out.");
        const int timeout = static_cast<int>(remaining.count());
#ifdef _WIN32
        fd_set ready, errors;
        FD_ZERO(&ready);
        FD_ZERO(&errors);
        FD_SET(fd, &ready);
        FD_SET(fd, &errors);
        timeval interval{timeout / 1000, (timeout % 1000) * 1000};
        const int result = select(0, writing ? nullptr : &ready, writing ? &ready : nullptr,
                                  &errors, &interval);
#else
        pollfd event{fd, static_cast<short>(writing ? POLLOUT : POLLIN), 0};
        const int result = poll(&event, 1, timeout);
#endif
        if (result > 0)
            return true;
        if (result == 0)
            throw std::runtime_error("Proxy connection timed out.");
        if (!interrupted())
            return false;
    }
}

std::string unbracket(const std::string &host)
{
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
        return host.substr(1, host.size() - 2);
    return host;
}

std::string proxyHost(const std::string &server)
{
    auto host = unbracket(server);
    if (host.find('.') == host.npos)
        return host;

    // Expand dotted IPv4 shorthand before passing it to the system resolver.
    // The last component supplies the remaining bytes.
    std::array<uint32_t, 3> parts{};
    std::string_view remaining(host);
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto dot = remaining.find('.');
        const auto part = remaining.substr(0, dot);
        const auto end = part.data() + part.size();
        const auto result = std::from_chars(part.data(), end, parts[i]);
        if (result.ec != std::errc{} || result.ptr != end)
            return host;
        if (dot == remaining.npos) {
            const auto bits = 8 * (4 - i);
            if (i == 0 || parts[i] >= (uint32_t{1} << bits))
                return host;
            uint32_t address = parts[i];
            for (size_t prefix = 0; prefix < i; ++prefix)
                address |= parts[prefix] << (8 * (3 - prefix));
            in_addr ipv4{};
            ipv4.s_addr = htonl(address);
            std::array<char, INET_ADDRSTRLEN> text{};
            if (inet_ntop(AF_INET, &ipv4, text.data(), text.size()))
                return text.data();
            return host;
        }
        if (parts[i] > 255)
            return host;
        remaining.remove_prefix(dot + 1);
    }
    return host;
}

Socket connectProxy(const ProxySettings &proxy, Clock::time_point deadline)
{
    const auto host = proxyHost(proxy.server);
    const auto port = std::to_string(proxy.port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo *resolved = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &resolved) != 0)
        throw std::runtime_error("Could not resolve the proxy server.");
    const Addresses addresses(resolved, freeaddrinfo);
    for (auto *address = addresses.get(); address; address = address->ai_next) {
        Socket socket(::socket(address->ai_family, address->ai_socktype, address->ai_protocol));
        if (socket.fd == SSH_INVALID_SOCKET || !nonblocking(socket.fd, true))
            continue;
        if (connect(socket.fd, address->ai_addr, static_cast<SocketLength>(address->ai_addrlen)) == 0)
            return socket;
        if ((inProgress() || interrupted()) && waitSocket(socket.fd, true, deadline)) {
            int error = 0;
            SocketLength size = sizeof(error);
            if (getsockopt(socket.fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size) == 0 &&
                error == 0)
                return socket;
        }
    }
    throw std::runtime_error("Could not connect to the proxy server.");
}

class ProxyStream {
public:
    ProxyStream(socket_t fd, Clock::time_point deadline) : fd(fd), deadline(deadline) {}

    void write(std::string_view bytes) const
    {
        while (!bytes.empty()) {
            if (!waitSocket(fd, true, deadline))
                throw std::runtime_error("Could not write to the proxy.");
            const auto sent = send(fd, bytes.data(), static_cast<int>(bytes.size()), sendFlags);
            if (sent > 0)
                bytes.remove_prefix(sent);
            else if (sent == 0 || (!inProgress() && !interrupted()))
                throw std::runtime_error("Could not write to the proxy.");
        }
    }

    std::string read(size_t length) const
    {
        std::string bytes(length, '\0');
        for (size_t offset = 0; offset < length;) {
            if (!waitSocket(fd, false, deadline))
                throw std::runtime_error("Could not read the proxy response.");
            const auto received = recv(fd, bytes.data() + offset, static_cast<int>(length - offset), 0);
            if (received > 0)
                offset += received;
            else if (received == 0 || (!inProgress() && !interrupted()))
                throw std::runtime_error("The proxy closed the connection during negotiation.");
        }
        return bytes;
    }

private:
    socket_t fd;
    Clock::time_point deadline;
};

std::string base64(std::string_view value)
{
    constexpr char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    for (size_t i = 0; i < value.size(); i += 3) {
        const auto a = static_cast<unsigned char>(value[i]);
        const unsigned b = i + 1 < value.size() ? static_cast<unsigned char>(value[i + 1]) : 0;
        const unsigned c = i + 2 < value.size() ? static_cast<unsigned char>(value[i + 2]) : 0;
        result += digits[a >> 2];
        result += digits[((a & 3) << 4) | (b >> 4)];
        result += i + 1 < value.size() ? digits[((b & 15) << 2) | (c >> 6)] : '=';
        result += i + 2 < value.size() ? digits[c & 63] : '=';
    }
    return result;
}

void httpConnect(const ProxyStream &stream, const Profile &profile, const std::string &host)
{
    const auto authority = (host.find(':') == host.npos ? host : "[" + host + "]") +
        ":" + std::to_string(profile.port);
    std::string request = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n";
    if (!profile.proxy.username.empty())
        request += "Proxy-Authorization: Basic " + base64(profile.proxy.username + ":" + profile.proxy.password) + "\r\n";
    stream.write(request + "\r\n");

    size_t bytes = 0;
    for (;;) {
        std::string headers;
        // Avoid consuming any part of the SSH banner after the HTTP headers.
        do {
            if (++bytes > 16384)
                throw std::runtime_error("The HTTP proxy response headers are too large.");
            headers += stream.read(1);
        } while (headers.size() < 4 || headers.compare(headers.size() - 4, 4, "\r\n\r\n") != 0);

        if ((headers.compare(0, 9, "HTTP/1.1 ") != 0 && headers.compare(0, 9, "HTTP/1.0 ") != 0) ||
            headers.size() < 13 || headers.find_first_not_of("0123456789", 9) < 12 ||
            (headers[12] != ' ' && headers[12] != '\r'))
            throw std::runtime_error("Invalid response from the HTTP proxy.");
        const auto status = headers.substr(9, 3);
        if (status[0] == '1' && status != "101")
            continue;
        if (status[0] == '2')
            return;
        if (status == "407")
            throw std::runtime_error("The HTTP proxy requires or rejected Basic authentication (407).");
        throw std::runtime_error("The HTTP proxy refused the SSH tunnel (status " + status + ").");
    }
}

void socksConnect(const ProxyStream &stream, const Profile &profile, const std::string &host)
{
    const auto &proxy = profile.proxy;
    const char method = proxy.username.empty() ? '\x00' : '\x02';
    stream.write(std::string{'\x05', '\x01', method});
    const auto greeting = stream.read(2);
    if (greeting != std::string{'\x05', method})
        throw std::runtime_error("The SOCKS5 proxy did not accept the requested authentication method.");
    if (method == '\x02') {
        std::string credentials{'\x01', static_cast<char>(proxy.username.size())};
        credentials += proxy.username;
        credentials += static_cast<char>(proxy.password.size());
        credentials += proxy.password;
        stream.write(credentials);
        if (stream.read(2) != std::string("\x01\x00", 2))
            throw std::runtime_error("The SOCKS5 proxy rejected the username or password.");
    }

    std::string request("\x05\x01\x00", 3);
    std::array<char, 16> address{};
    if (inet_pton(AF_INET, host.c_str(), address.data()) == 1) {
        request += '\x01';
        request.append(address.data(), 4);
    } else if (inet_pton(AF_INET6, host.c_str(), address.data()) == 1) {
        request += '\x04';
        request.append(address.data(), address.size());
    } else {
        if (host.size() > 255)
            throw std::runtime_error("The SSH hostname is too long for SOCKS5.");
        request += '\x03';
        request += static_cast<char>(host.size());
        request += host;
    }
    request += static_cast<char>(profile.port >> 8);
    request += static_cast<char>(profile.port & 255);
    stream.write(request);

    const auto reply = stream.read(4);
    if (reply[0] != '\x05' || reply[2] != '\x00')
        throw std::runtime_error("Invalid response from the SOCKS5 proxy.");
    if (reply[1] != '\x00')
        throw std::runtime_error("The SOCKS5 proxy refused the SSH tunnel (code " +
                                 std::to_string(static_cast<unsigned char>(reply[1])) + ").");
    size_t length;
    switch (reply[3]) {
        case '\x01': length = 4; break;
        case '\x03': length = static_cast<unsigned char>(stream.read(1)[0]); break;
        case '\x04': length = 16; break;
        default: throw std::runtime_error("Invalid address type returned by the SOCKS5 proxy.");
    }
    stream.read(length + 2);
}

} // namespace

void attachProxy(Session &session, const Profile &profile, std::chrono::seconds timeout)
{
    validateProxy(profile.proxy);
    const auto host = unbracket(profile.host);
    if (host.empty() || host.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.:%") != host.npos)
        throw std::runtime_error("Enter an SSH hostname or IP address for the proxy tunnel.");
    const auto deadline = Clock::now() + timeout;
    auto socket = connectProxy(profile.proxy, deadline);
    const ProxyStream stream(socket.fd, deadline);
    if (profile.proxy.type == ProxyType::http)
        httpConnect(stream, profile, host);
    else
        socksConnect(stream, profile, host);
    if (!nonblocking(socket.fd, false))
        throw std::runtime_error("Could not prepare the proxy socket for SSH.");
    if (ssh_options_set(session.get(), SSH_OPTIONS_FD, &socket.fd) != SSH_OK)
        sshFailure(session.get(), "Could not configure the SSH proxy socket");
    session.get_deleter().proxySocket = socket.release();
}
