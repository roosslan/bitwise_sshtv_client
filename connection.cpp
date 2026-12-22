#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#endif

#include "connection.h"
#include "proxy.h"
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string_view>

namespace {

bool setAlgorithms(ssh_session session, AlgorithmGroup group, const char *names)
{
    const auto set = [session, names](ssh_options_e option) {
        return ssh_options_set(session, option, names) == SSH_OK;
    };
    switch (group) {
        case AlgorithmGroup::keyExchange: return set(SSH_OPTIONS_KEY_EXCHANGE);
        case AlgorithmGroup::hostKey: return set(SSH_OPTIONS_HOSTKEYS);
        case AlgorithmGroup::encryption:
            return set(SSH_OPTIONS_CIPHERS_C_S) && set(SSH_OPTIONS_CIPHERS_S_C);
        case AlgorithmGroup::integrity:
            return set(SSH_OPTIONS_HMAC_C_S) && set(SSH_OPTIONS_HMAC_S_C);
        case AlgorithmGroup::compression: return set(SSH_OPTIONS_COMPRESSION);
    }
    return false;
}

std::string_view algorithmCatalog(AlgorithmGroup group)
{
    switch (group) {
        case AlgorithmGroup::keyExchange:
            return "mlkem768x25519-sha256,sntrup761x25519-sha512,sntrup761x25519-sha512@openssh.com,"
                "curve25519-sha256,curve25519-sha256@libssh.org,ecdh-sha2-nistp521,"
                "ecdh-sha2-nistp384,ecdh-sha2-nistp256,diffie-hellman-group18-sha512,"
                "diffie-hellman-group16-sha512,diffie-hellman-group14-sha256,"
                "diffie-hellman-group-exchange-sha256,diffie-hellman-group14-sha1";
        case AlgorithmGroup::hostKey:
            return "ssh-ed25519,rsa-sha2-512,rsa-sha2-256,ecdsa-sha2-nistp521,"
                "ecdsa-sha2-nistp384,ecdsa-sha2-nistp256,ssh-rsa";
        case AlgorithmGroup::encryption:
            return "chacha20-poly1305@openssh.com,aes256-gcm@openssh.com,aes128-gcm@openssh.com,"
                "aes256-ctr,aes192-ctr,aes128-ctr,aes256-cbc,aes192-cbc,aes128-cbc,3des-cbc";
        case AlgorithmGroup::integrity:
            return "hmac-sha2-512-etm@openssh.com,hmac-sha2-256-etm@openssh.com,"
                "hmac-sha2-512,hmac-sha2-256,hmac-sha1-etm@openssh.com,hmac-sha1";
        case AlgorithmGroup::compression:
            return "none,zlib@openssh.com,zlib";
    }
    return {};
}

} // namespace

std::vector<std::string> availableAlgorithms(AlgorithmGroup group)
{
    Session probe(ssh_new());
    if (!probe)
        throw std::runtime_error("Could not allocate an SSH session.");
    auto names = algorithmCatalog(group);
    std::vector<std::string> supported;
    while (!names.empty()) {
        const auto comma = names.find(',');
        const std::string name(names.substr(0, comma));
        if (setAlgorithms(probe.get(), group, name.c_str()))
            supported.push_back(name);
        if (comma == names.npos)
            break;
        names.remove_prefix(comma + 1);
    }
    return supported;
}

void SessionDeleter::operator()(ssh_session session) const
{
    ssh_disconnect(session);
    ssh_free(session);
    if (proxySocket != SSH_INVALID_SOCKET)
        closeProxySocket(proxySocket);
}

void sshFailure(ssh_session session, const char *context)
{
    const auto *detail = ssh_get_error(session);
    throw std::runtime_error(detail && *detail ? std::string(context) + ": " + detail : context);
}

bool authenticateSshKeyOrNone(ssh_session session)
{
    const int result = ssh_userauth_none(session, nullptr);
    if (result == SSH_AUTH_SUCCESS)
        return true;
    if (result == SSH_AUTH_ERROR)
        sshFailure(session, "Could not begin SSH authentication");
    return (ssh_userauth_list(session, nullptr) & SSH_AUTH_METHOD_PUBLICKEY) &&
           ssh_userauth_publickey_auto(session, nullptr, nullptr) == SSH_AUTH_SUCCESS;
}

bool isSshPasswordPrompt(std::string_view prompt)
{
    const auto first = prompt.find_first_not_of(" \t");
    if (first == prompt.npos)
        return false;
    const auto last = prompt.find_last_not_of(" \t:");
    if (last == prompt.npos || last < first)
        return false;
    std::string label(prompt.substr(first, last - first + 1));
    std::transform(label.begin(), label.end(), label.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    constexpr std::string_view prefix = "password for ";
    constexpr std::string_view suffix = "'s password";
    return label == "password" ||
           (label.size() > prefix.size() && label.compare(0, prefix.size(), prefix) == 0 &&
            label.find_first_of(" \t", prefix.size()) == label.npos) ||
           (label.size() > suffix.size() &&
            label.compare(label.size() - suffix.size(), suffix.size(), suffix) == 0 &&
            label.find_first_of(" \t") == label.size() - suffix.size() + 2);
}

static int authenticateCachedPassword(ssh_session session, const char *password)
{
    const int methods = ssh_userauth_list(session, nullptr);
    if (methods & SSH_AUTH_METHOD_PASSWORD)
        return ssh_userauth_password(session, nullptr, password);
    if (!(methods & SSH_AUTH_METHOD_INTERACTIVE))
        return SSH_AUTH_DENIED;

    bool answered = false;
    for (int round = 0; round < 8; ++round) {
        const int result = ssh_userauth_kbdint(session, nullptr, nullptr);
        if (result != SSH_AUTH_INFO)
            return result;
        const int count = ssh_userauth_kbdint_getnprompts(session);
        if (count == 0)
            continue;
        char echo = 1;
        const char *prompt = count == 1 ? ssh_userauth_kbdint_getprompt(session, 0, &echo) : nullptr;
        if (answered || echo || !prompt || !isSshPasswordPrompt(prompt))
            return SSH_AUTH_DENIED;
        if (ssh_userauth_kbdint_setanswer(session, 0, password) != SSH_OK)
            return SSH_AUTH_ERROR;
        answered = true;
    }
    return SSH_AUTH_DENIED;
}

void authenticateCachedSsh(ssh_session session, const SshPassword *password)
{
    if (authenticateSshKeyOrNone(session))
        return;
    if (password && authenticateCachedPassword(session, password->value) == SSH_AUTH_SUCCESS)
        return;
    throw std::runtime_error("SSH authentication failed with the existing login. Sign in again.");
}

Session connectTo(const Profile &profile)
{
    Session session(ssh_new());
    if (!session)
        throw std::runtime_error("Could not allocate an SSH session.");
    const unsigned port = profile.port;
    const long timeout = 8;
    const bool processConfig = false;
    if (ssh_options_set(session.get(), SSH_OPTIONS_PROCESS_CONFIG, &processConfig) != SSH_OK ||
        ssh_options_set(session.get(), SSH_OPTIONS_HOST, profile.host.c_str()) != SSH_OK ||
        ssh_options_set(session.get(), SSH_OPTIONS_USER, profile.user.c_str()) != SSH_OK ||
        ssh_options_set(session.get(), SSH_OPTIONS_PORT, &port) != SSH_OK ||
        ssh_options_set(session.get(), SSH_OPTIONS_TIMEOUT, &timeout) != SSH_OK)
        sshFailure(session.get(), "Could not configure SSH");

    if (!profile.identity.empty() &&
        ssh_options_set(session.get(), SSH_OPTIONS_IDENTITY, profile.identity.c_str()) != SSH_OK)
        throw std::runtime_error("Could not configure the private key.");

    for (size_t index = 0; index < profile.algorithms.size(); ++index) {
        const auto group = static_cast<AlgorithmGroup>(index);
        const auto &names = profile.algorithms[index];
        std::string list;
        for (const auto &name : names) {
            if (!setAlgorithms(session.get(), group, name.c_str()))
                sshFailure(session.get(), algorithmFields[index]);
            if (!list.empty())
                list += ',';
            list += name;
        }
        if (!list.empty() && !setAlgorithms(session.get(), group, list.c_str()))
            sshFailure(session.get(), algorithmFields[index]);
    }

    if (profile.proxy.enabled)
        attachProxy(session, profile, std::chrono::seconds(timeout));
    if (ssh_connect(session.get()) != SSH_OK)
        sshFailure(session.get(), "SSH connection failed");
    return session;
}

std::string sshConnectionAddress(ssh_session session, const Profile &profile)
{
    // Through a proxy the socket peer is the proxy, not the SSH server.
    if (!profile.proxy.enabled) {
        sockaddr_storage peer{};
#ifdef _WIN32
        int length = sizeof(peer);
#else
        socklen_t length = sizeof(peer);
#endif
        auto *address = reinterpret_cast<sockaddr *>(&peer);
        char numericHost[NI_MAXHOST]{};
        if (getpeername(ssh_get_fd(session), address, &length) == 0 &&
            getnameinfo(address, length, numericHost, sizeof(numericHost), nullptr, 0, NI_NUMERICHOST) == 0)
            return numericHost;
    }
    return profile.host;
}

std::string hostFingerprint(ssh_session session)
{
    ssh_key rawKey = nullptr;
    if (ssh_get_server_publickey(session, &rawKey) != SSH_OK)
        sshFailure(session, "Could not read the server key");
    const std::unique_ptr<ssh_key_struct, decltype(&ssh_key_free)> key(rawKey, ssh_key_free);

    unsigned char *hash = nullptr;
    size_t length = 0;
    if (ssh_get_publickey_hash(key.get(), SSH_PUBLICKEY_HASH_SHA256, &hash, &length) != SSH_OK)
        sshFailure(session, "Could not hash the server key");
    char *fingerprint = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, length);
    ssh_clean_pubkey_hash(&hash);
    if (!fingerprint)
        throw std::runtime_error("Could not format the server fingerprint.");
    const std::unique_ptr<char, decltype(&ssh_string_free_char)>
        formatted(fingerprint, ssh_string_free_char);
    return formatted.get();
}
