#pragma once

#include "profile.h"
#include <libssh/libssh.h>
#include <memory>
#include <string>

struct SessionDeleter {
    void operator()(ssh_session session) const;
};
using Session = std::unique_ptr<ssh_session_struct, SessionDeleter>;

Session connectTo(const Profile &profile);
std::string hostFingerprint(ssh_session session);
[[noreturn]] void sshFailure(ssh_session session, const char *context);

std::vector<std::string> availableAlgorithms(AlgorithmGroup group);
