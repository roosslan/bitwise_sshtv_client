#pragma once

#include "profile.h"
#include <libssh/libssh.h>
#include <memory>
#include <mutex>
#include <utility>
#include <string>
#include <string_view>

struct SessionDeleter {
    socket_t proxySocket = SSH_INVALID_SOCKET;
    void operator()(ssh_session session) const;
};
using Session = std::unique_ptr<ssh_session_struct, SessionDeleter>;

Session connectTo(const Profile &profile);
std::string sshConnectionAddress(ssh_session session, const Profile &profile);
std::string hostFingerprint(ssh_session session);
[[noreturn]] void sshFailure(ssh_session session, const char *context);

std::vector<std::string> availableAlgorithms(AlgorithmGroup group);

class TWindow;

enum class FileTransferMode { sftp, scp, fish, count };

struct SshPassword {
    char value[512]{};

    ~SshPassword()
    {
        volatile char *bytes = value;
        for (size_t i = 0; i < sizeof(value); ++i)
            bytes[i] = '\0';
    }
};

bool authenticateSshKeyOrNone(ssh_session session);
bool isSshPasswordPrompt(std::string_view prompt);
void authenticateCachedSsh(ssh_session session, const SshPassword *password);

inline const char *fileManagerTitle(FileTransferMode mode)
{
    switch (mode) {
        case FileTransferMode::scp: return "SCP file manager";
        case FileTransferMode::fish: return "Shell link file manager";
        default: return "SFTP file manager";
    }
}

struct InteractiveConnection {
    InteractiveConnection(Session session, Profile profile, std::filesystem::path profilePath) :
        session(std::move(session)), profile(std::move(profile)), profilePath(std::move(profilePath))
    {}

    Session session;
    Profile profile;
    std::filesystem::path profilePath;
    std::mutex io;
    std::shared_ptr<const SshPassword> password;
    bool shellOpen = false;
    bool shellExited = false;
    TWindow *terminal = nullptr;
    std::array<TWindow *, static_cast<size_t>(FileTransferMode::count)> fileManagers{};

    TWindow *&manager(FileTransferMode mode) { return fileManagers[static_cast<size_t>(mode)]; }
};

class BlockingSsh {
public:
    explicit BlockingSsh(InteractiveConnection &connection) :
        lock(connection.io), session(connection.session.get()), previous(ssh_is_blocking(session))
    {
        ssh_set_blocking(session, 1);
    }
    ~BlockingSsh() { ssh_set_blocking(session, previous); }

private:
    std::unique_lock<std::mutex> lock;
    ssh_session session;
    int previous;
};
