#pragma once

#include "profile.h"
#include <libssh/libssh.h>
#include <memory>
#include <mutex>
#include <utility>
#include <string>

struct SessionDeleter {
    void operator()(ssh_session session) const;
};
using Session = std::unique_ptr<ssh_session_struct, SessionDeleter>;

Session connectTo(const Profile &profile);
std::string hostFingerprint(ssh_session session);
[[noreturn]] void sshFailure(ssh_session session, const char *context);

std::vector<std::string> availableAlgorithms(AlgorithmGroup group);

class TWindow;

struct InteractiveConnection {
    explicit InteractiveConnection(Session session) : session(std::move(session)) {}

    Session session;
    std::mutex io;
    bool shellOpen = false;
    TWindow *terminal = nullptr;
    TWindow *fileManager = nullptr;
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