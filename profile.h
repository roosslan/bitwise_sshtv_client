#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <vector>

enum class ForwardDirection { clientToServer, serverToClient };

struct ForwardRule {
    ForwardDirection direction = ForwardDirection::clientToServer;
    std::string listenHost = "127.0.0.1";
    int listenPort = 0;
    std::string targetHost = "127.0.0.1";
    int targetPort = 0;
};

enum class AlgorithmGroup { keyExchange, hostKey, encryption, integrity, compression };

inline constexpr std::array algorithmFields{
    "key_exchange", "host_key", "encryption", "data_integrity", "compression"
};

using AlgorithmLists = std::array<std::vector<std::string>, algorithmFields.size()>;

struct SftpDirectories {
    std::string local;
    std::string remote;
};

struct Profile {
    std::string host;
    std::string user;
    std::string identity;
    int port = 22;
    AlgorithmLists algorithms;
    std::vector<ForwardRule> tunnels;
    SftpDirectories sftp;
};

void validate(const Profile &profile);
void validateForwardings(const std::vector<ForwardRule> &rules);
Profile loadProfile(const std::filesystem::path &path);
void saveProfile(const std::filesystem::path &path, const Profile &profile);
bool sameServer(const Profile &left, const Profile &right);
void saveSftpDirectories(const std::filesystem::path &path, const Profile &profile);
