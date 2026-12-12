#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "ui.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {

using Clock = std::chrono::steady_clock;

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle invalidSocket = INVALID_SOCKET;
constexpr int sendFlags = 0;
constexpr int writeSide = SD_SEND;
constexpr int wouldBlock = WSAEWOULDBLOCK;
using AddressLength = int;
int socketError() { return WSAGetLastError(); }
void closeSocket(SocketHandle handle) { closesocket(handle); }
bool setNonblocking(SocketHandle handle)
{
    u_long enabled = 1;
    return ioctlsocket(handle, FIONBIO, &enabled) == 0;
}
bool connecting(int error) { return error == WSAEWOULDBLOCK; }
bool canWrite(SocketHandle handle)
{
    WSAPOLLFD fd{handle, POLLWRNORM, 0};
    return WSAPoll(&fd, 1, 0) > 0;
}
#else
using SocketHandle = int;
constexpr SocketHandle invalidSocket = -1;
constexpr int sendFlags = MSG_NOSIGNAL;
constexpr int writeSide = SHUT_WR;
constexpr int wouldBlock = EAGAIN;
using AddressLength = socklen_t;
int socketError() { return errno; }
void closeSocket(SocketHandle handle) { close(handle); }
bool setNonblocking(SocketHandle handle)
{
    const int flags = fcntl(handle, F_GETFL);
    return flags >= 0 && fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
}
bool connecting(int error) { return error == EINPROGRESS; }
bool canWrite(SocketHandle handle)
{
    pollfd fd{handle, POLLOUT, 0};
    return poll(&fd, 1, 0) > 0;
}
#endif

class Socket {
public:
    explicit Socket(SocketHandle handle = invalidSocket) : value(handle) {}
    Socket(Socket &&other) noexcept : value(std::exchange(other.value, invalidSocket)) {}
    Socket &operator=(Socket &&other) noexcept
    {
        std::swap(value, other.value);
        return *this;
    }
    ~Socket() { if (*this) closeSocket(value); }
    explicit operator bool() const { return value != invalidSocket; }
    SocketHandle get() const { return value; }

private:
    SocketHandle value;
};

struct ChannelCloser {
    void operator()(ssh_channel channel) const { ssh_channel_free(channel); }
};
using Channel = std::unique_ptr<ssh_channel_struct, ChannelCloser>;
using Addresses = std::unique_ptr<addrinfo, decltype(&freeaddrinfo)>;

Addresses resolve(const std::string &host, int port, int flags)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = flags;
    addrinfo *addresses = nullptr;
    const auto service = std::to_string(port);
    const auto result = getaddrinfo(host == "*" ? nullptr : host.c_str(),
                                   service.c_str(), &hints, &addresses);
    if (result != 0)
        throw std::runtime_error("Cannot resolve " + host + " (" + std::to_string(result) + ").");
    return Addresses(addresses, freeaddrinfo);
}

Socket listenLocally(const ForwardRule &rule)
{
    auto addresses = resolve(rule.listenHost, rule.listenPort, AI_PASSIVE);
    int lastError = 0;
    for (auto *address = addresses.get(); address; address = address->ai_next) {
        Socket listener(socket(address->ai_family, address->ai_socktype, address->ai_protocol));
        if (!listener) {
            lastError = socketError();
            continue;
        }
        const int yes = 1;
#ifdef _WIN32
        setsockopt(listener.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<const char *>(&yes), sizeof(yes));
#else
        setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
        if (setNonblocking(listener.get()) &&
            bind(listener.get(), address->ai_addr, static_cast<AddressLength>(address->ai_addrlen)) == 0 &&
            listen(listener.get(), 32) == 0)
            return listener;
        lastError = socketError();
    }
    throw std::runtime_error("Could not listen on " + rule.listenHost + ":" +
        std::to_string(rule.listenPort) + " (socket error " + std::to_string(lastError) + ").");
}

struct PendingSocket {
    Socket socket;
    bool ready = false;
};

PendingSocket connectNext(const addrinfo *&address)
{
    for (; address; address = address->ai_next) {
        Socket client(socket(address->ai_family, address->ai_socktype, address->ai_protocol));
        if (!client || !setNonblocking(client.get()))
            continue;
        const int result = connect(client.get(), address->ai_addr,
                                   static_cast<AddressLength>(address->ai_addrlen));
        if (result == 0 || connecting(socketError())) {
            address = address->ai_next;
            return {std::move(client), result == 0};
        }
    }
    throw std::runtime_error("Could not connect to the local target.");
}

struct Listener {
    ForwardRule rule;
    Socket socket;
};

struct Buffer {
    std::array<char, 8192> bytes{};
    size_t read = 0;
    size_t end = 0;

    bool empty() const { return read == end; }
    size_t size() const { return end - read; }
    char *data() { return bytes.data() + read; }
    void filled(int length) { read = 0; end = static_cast<size_t>(length); }
};

class ForwardedConnection {
public:
    ForwardedConnection(Listener &listener, Socket client, Channel channel,
                        std::string source, int sourcePort) :
        socket(std::move(client)), channel(std::move(channel)), rule(listener.rule),
        origin(std::move(source)), originPort(sourcePort), socketReady(true) {}

    ForwardedConnection(Channel channel, const ForwardRule &rule) :
        channel(std::move(channel)), rule(rule), addresses(resolve(rule.targetHost, rule.targetPort, 0)),
        nextAddress(addresses.get()), channelReady(true)
    {
        nextLocalTarget();
    }

    bool pump()
    {
        if ((!socketReady || !channelReady) && Clock::now() >= deadline)
            throw std::runtime_error("Forwarding connection timed out.");
        if (!socketReady) {
            if (!canWrite(socket.get()))
                return true;
            int error = 0;
            AddressLength size = sizeof(error);
            if (getsockopt(socket.get(), SOL_SOCKET, SO_ERROR,
                           reinterpret_cast<char *>(&error), &size) != 0 || error != 0)
                nextLocalTarget();
            else
                socketReady = true;

            if (!socketReady)
                return true;
        }

        if (!channelReady) {
            const int result = ssh_channel_open_forward(channel.get(), rule.targetHost.c_str(),
                rule.targetPort, origin.c_str(), originPort);
            if (result == SSH_AGAIN)
                return true;
            if (result != SSH_OK)
                throw std::runtime_error("The SSH server declined or could not open the target connection.");
            channelReady = true;
        }

        pumpToSsh();
        pumpToLocal();
        return !(sentEof && closedWrite);
    }

private:
    Socket socket;
    Channel channel;
    ForwardRule rule;
    std::string origin;
    int originPort = 0;
    Addresses addresses{nullptr, freeaddrinfo};
    const addrinfo *nextAddress = nullptr;
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(12);
    Buffer toSsh;
    Buffer toLocal;
    bool socketReady = false;
    bool channelReady = false;
    bool localEof = false;
    bool remoteEof = false;
    bool sentEof = false;
    bool closedWrite = false;

    void nextLocalTarget()
    {
        auto client = connectNext(nextAddress);
        socketReady = client.ready;
        socket = std::move(client.socket);
    }

    void pumpToSsh()
    {
        if (toSsh.empty() && !localEof) {
            const int count = recv(socket.get(), toSsh.bytes.data(), toSsh.bytes.size(), 0);
            if (count > 0)
                toSsh.filled(count);
            else if (count == 0)
                localEof = true;
            else if (socketError() != wouldBlock)
                throw std::runtime_error("Forwarded TCP socket could not be read.");
        }
        if (!toSsh.empty()) {
            const int count = ssh_channel_write(channel.get(), toSsh.data(),
                                                static_cast<uint32_t>(toSsh.size()));
            if (count > 0)
                toSsh.read += count;
            else if (count == SSH_ERROR)
                throw std::runtime_error("Forwarded SSH channel could not be written.");
        }
        if (localEof && toSsh.empty() && !sentEof) {
            const int result = ssh_channel_send_eof(channel.get());
            if (result == SSH_ERROR)
                throw std::runtime_error("Forwarded SSH channel could not send EOF.");
            sentEof = result == SSH_OK;
        }
    }

    void pumpToLocal()
    {
        if (toLocal.empty() && !remoteEof) {
            const int count = ssh_channel_read_nonblocking(channel.get(), toLocal.bytes.data(),
                                                           toLocal.bytes.size(), 0);
            if (count > 0)
                toLocal.filled(count);
            else if (count == SSH_ERROR)
                throw std::runtime_error("Forwarded SSH channel could not be read.");
            else
                remoteEof = ssh_channel_is_eof(channel.get()) || ssh_channel_is_closed(channel.get());
        }
        if (!toLocal.empty()) {
            const int count = send(socket.get(), toLocal.data(), static_cast<int>(toLocal.size()), sendFlags);
            if (count > 0)
                toLocal.read += count;
            else if (count < 0 && socketError() != wouldBlock)
                throw std::runtime_error("Forwarded TCP socket could not be written.");
        }
        if (remoteEof && toLocal.empty() && !closedWrite) {
            shutdown(socket.get(), writeSide);
            closedWrite = true;
        }
    }
};

std::string ruleLabel(const ForwardRule &rule)
{
    return std::string(rule.direction == ForwardDirection::clientToServer ? "C2S " : "S2C ") +
        rule.listenHost + ":" + std::to_string(rule.listenPort) + " -> " +
        rule.targetHost + ":" + std::to_string(rule.targetPort);
}

class ForwardingView : public TListViewer {
public:
    ForwardingView(TRect bounds, TScrollBar *bar, Session ssh, std::vector<ForwardRule> rules) :
        TListViewer(bounds, 1, nullptr, bar), thread(&ForwardingView::run, this,
                                                    std::move(ssh), std::move(rules))
    {
        growMode = gfGrowHiX | gfGrowHiY;
        lines.push_back("Starting configured listeners...");
        setRange(1);
    }

    ~ForwardingView() override
    {
        stop = true;
        thread.join();
    }

    void getText(char *dest, short item, short maxLen) override
    {
        const auto text = displayText(lines.at(item));
        std::snprintf(dest, static_cast<size_t>(maxLen) + 1, "%s", text.c_str());
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evBroadcast && event.message.command == cmTimerExpired) {
            std::vector<std::string> added;
            {
                const std::lock_guard<std::mutex> guard(lock);
                added.swap(messages);
            }
            if (!added.empty()) {
                for (auto &text : added) {
                    logLine(text);
                    lines.push_back(std::move(text));
                }
                if (lines.size() > 200)
                    lines.erase(lines.begin(), lines.end() - 200);
                setRange(static_cast<short>(lines.size()));
                focusItem(range - 1);
                drawView();
            }
        }
        TListViewer::handleEvent(event);
    }

private:
    std::atomic<bool> stop{false};
    std::mutex lock;
    std::vector<std::string> messages;
    std::vector<std::string> lines;
    std::thread thread;

    void report(std::string text)
    {
        const std::lock_guard<std::mutex> guard(lock);
        if (messages.size() < 200)
            messages.push_back(std::move(text));
    }

    void run(Session session, std::vector<ForwardRule> rules)
    {
        try {
            relay(session.get(), std::move(rules));
        } catch (const std::exception &error) {
            report(error.what());
        }
        report("Port forwarding session stopped.");
    }

    void relay(ssh_session session, std::vector<ForwardRule> rules)
    {
        std::vector<Listener> local;
        std::vector<ForwardRule> reverse;
        std::vector<ForwardedConnection> active;
        for (auto &rule : rules) {
            if (stop)
                return;
            try {
                const auto label = ruleLabel(rule);
                if (rule.direction == ForwardDirection::clientToServer) {
                    auto listener = listenLocally(rule);
                    local.push_back({std::move(rule), std::move(listener)});
                } else {
                    const char *address = rule.listenHost == "*" ? "" : rule.listenHost.c_str();
                    if (ssh_channel_listen_forward(session, address, rule.listenPort, nullptr) != SSH_OK)
                        sshFailure(session, "Server could not start reverse forwarding");
                    reverse.push_back(std::move(rule));
                }
                report("Listening: " + label);
            } catch (const std::exception &error) {
                report(error.what());
            }
        }
        if (local.empty() && reverse.empty())
            return;
        ssh_set_blocking(session, 0);

        constexpr size_t limit = 64;
        while (!stop && ssh_is_connected(session)) {
            for (auto &listener : local) {
                if (active.size() >= limit)
                    break;
                sockaddr_storage peer{};
                AddressLength length = sizeof(peer);
                Socket client(accept(listener.socket.get(), reinterpret_cast<sockaddr *>(&peer), &length));
                if (!client || !setNonblocking(client.get()))
                    continue;
                char host[NI_MAXHOST]{};
                char service[NI_MAXSERV]{};
                if (getnameinfo(reinterpret_cast<sockaddr *>(&peer), length, host, sizeof(host),
                                service, sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV) != 0)
                    continue;
                Channel channel(ssh_channel_new(session));
                if (!channel)
                    throw std::runtime_error("Could not allocate a forwarding channel.");
                active.emplace_back(listener, std::move(client), std::move(channel),
                                    host, std::stoi(service));
            }
            // This also processes SSH packets while every listener is idle.
            int port = 0;
            Channel inbound(ssh_channel_open_forward_port(session, 0, &port, nullptr, nullptr));
            if (inbound && active.size() < limit) {
                const auto rule = std::find_if(reverse.begin(), reverse.end(),
                    [port](const ForwardRule &candidate) { return candidate.listenPort == port; });
                if (rule != reverse.end()) {
                    try {
                        active.emplace_back(std::move(inbound), *rule);
                    } catch (const std::exception &error) {
                        report(ruleLabel(*rule) + ": " + error.what());
                    }
                }
            }

            active.erase(std::remove_if(active.begin(), active.end(), [this](auto &connection) {
                try {
                    return !connection.pump();
                } catch (const std::exception &error) {
                    report(error.what());
                    return true;
                }
            }), active.end());
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    }
};

} // namespace

TWindow *createForwardingWindow(TRect bounds, Session session, std::vector<ForwardRule> rules)
{
    auto window = std::make_unique<TWindow>(bounds, "Port forwardings", wnNoNumber);
    window->helpCtx = forwardingContext;
    auto bar = std::make_unique<TScrollBar>(TRect(window->size.x - 1, 1,
                                                window->size.x, window->size.y - 1));
    bar->growMode = gfGrowLoX | gfGrowHiX | gfGrowHiY;
    auto view = std::make_unique<ForwardingView>(
        TRect(1, 1, window->size.x - 1, window->size.y - 1), bar.get(),
        std::move(session), std::move(rules));
    window->insert(bar.release());
    window->insert(view.release());
    return window.release();
}
