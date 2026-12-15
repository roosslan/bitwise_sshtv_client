#include "profile.h"

#if __has_include(<toml++/toml.hpp>)
#include <toml++/toml.hpp>
#else
#include <toml++/toml.h>
#endif
#include <fstream>
#include <set>
#include <string_view>
#include <stdexcept>

namespace {

bool validPort(int64_t port)
{
    return port > 0 && port <= 65535;
}

bool validAddress(std::string_view host)
{
    return !host.empty() && host.find_first_of(" \t\r\n") == host.npos &&
           host.find('\0') == host.npos;
}

} // namespace

void validateForwardings(const std::vector<ForwardRule> &rules)
{
    std::set<int> serverPorts;
    std::set<std::pair<std::string, int>> clientAddresses;
    for (const auto &rule : rules) {
        if (!validPort(rule.listenPort) || !validPort(rule.targetPort) ||
            !validAddress(rule.listenHost) || !validAddress(rule.targetHost) ||
            rule.targetHost == "*")
            throw std::runtime_error("A forwarding rule requires two addresses and ports from 1 to 65535.");

        const bool inserted = rule.direction == ForwardDirection::serverToClient ?
            serverPorts.insert(rule.listenPort).second :
            clientAddresses.emplace(rule.listenHost, rule.listenPort).second;
        if (!inserted)
            throw std::runtime_error("A forwarding rule already uses that listener.");
    }
}

void validate(const Profile &profile)
{
    if (profile.host.empty() || profile.user.empty() || profile.port < 1 ||
        profile.port > 65535)
        throw std::runtime_error("Enter a host, user and port from 1 to 65535.");
    if (profile.host.find_first_of(" \t\r\n") != std::string::npos ||
        profile.user.find_first_of("\r\n") != std::string::npos ||
        profile.host.find('\0') != std::string::npos ||
        profile.user.find('\0') != std::string::npos ||
        profile.identity.find('\0') != std::string::npos)
        throw std::runtime_error("The profile contains an invalid host, user or key path.");
    validateForwardings(profile.tunnels);
}

Profile loadProfile(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot open the profile.");
    const auto doc = toml::parse(input);
    const auto port = doc["port"].value<int64_t>();
    if (!port || *port < 1 || *port > 65535)
        throw std::runtime_error("The TOML profile requires a port from 1 to 65535.");
    Profile profile{doc["host"].value_or(""), doc["user"].value_or(""),
                    doc["identity"].value_or(""), static_cast<int>(*port)};
    if (const auto *algorithms = doc["algorithms"].as_table()) {
        for (size_t group = 0; group < algorithmFields.size(); ++group) {
            const auto entry = (*algorithms)[algorithmFields[group]];
            if (!entry)
                continue;
            const auto *list = entry.as_array();
            if (!list)
                throw std::runtime_error("An algorithm group must be a TOML array of names.");
            std::set<std::string> seen;
            for (const auto &item : *list) {
                const auto name = item.value<std::string>();
                if (!name || name->empty() || name->find_first_not_of(
                        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.@") != name->npos ||
                    !seen.insert(*name).second)
                    throw std::runtime_error("An algorithm group contains an invalid or duplicate name.");
                profile.algorithms[group].push_back(*name);
            }
        }
    } else if (doc.contains("algorithms")) {
        throw std::runtime_error("The algorithms section must be a TOML table.");
    }

    if (const auto *colors = doc["colors"].as_table()) {
        for (size_t i = 0; i < paletteFields.size(); ++i) {
            const auto entry = (*colors)[paletteFields[i].name];
            if (!entry)
                continue;
            const auto color = entry.value<int64_t>();
            if (!color || *color < 0 || *color > 255)
                throw std::runtime_error("A profile color must be a palette attribute from 0 to 255.");
            profile.colors[i] = static_cast<unsigned char>(*color);
        }
    } else if (doc.contains("colors")) {
        throw std::runtime_error("The colors section must be a TOML table.");
    }

    if (const auto *rules = doc["forwardings"].as_array()) {
        for (const auto &rule : *rules) {
            const auto *table = rule.as_table();
            if (!table)
                throw std::runtime_error("Each forwarding rule must be a TOML table.");
            const auto direction = (*table)["direction"].value_or(std::string_view{});
            const auto listenPort = (*table)["listen_port"].value_or<int64_t>(0);
            const auto targetPort = (*table)["target_port"].value_or<int64_t>(0);
            if ((direction != "C2S" && direction != "S2C") ||
                !validPort(listenPort) || !validPort(targetPort))
                throw std::runtime_error("Invalid forwarding direction or port in the profile.");
            profile.tunnels.push_back({
                direction == "S2C" ? ForwardDirection::serverToClient : ForwardDirection::clientToServer,
                (*table)["listen_host"].value_or("127.0.0.1"), static_cast<int>(listenPort),
                (*table)["target_host"].value_or(""), static_cast<int>(targetPort)
            });
        }
    } else if (doc.contains("forwardings")) {
        throw std::runtime_error("The forwardings section must be a TOML array of tables.");
    }

    profile.sftp.local = doc["sftp"]["local_directory"].value_or("");
    profile.sftp.remote = doc["sftp"]["remote_directory"].value_or("");
    profile.sftpStart.local = doc["sftp"]["local_start_directory"].value_or("");
    profile.sftpStart.remote = doc["sftp"]["remote_start_directory"].value_or("");
    validate(profile);
    return profile;
}

namespace {

void setSftpDirectories(toml::table &doc, const SftpDirectories &directories)
{
    if (!doc.contains("sftp"))
        doc.insert("sftp", toml::table{});
    auto *sftp = doc["sftp"].as_table();
    if (!sftp)
        throw std::runtime_error("The SFTP section must be a TOML table.");
    sftp->insert_or_assign("local_directory", directories.local);
    sftp->insert_or_assign("remote_directory", directories.remote);
}

void setProfileOptions(toml::table &doc, const Profile &profile)
{
    if (!profile.sftpStart.local.empty() || !profile.sftpStart.remote.empty()) {
        if (!doc.contains("sftp"))
            doc.insert("sftp", toml::table{});
    }
    if (auto *sftp = doc["sftp"].as_table()) {
        const auto update = [sftp](const char *key, const std::string &path) {
            if (path.empty())
                sftp->erase(key);
            else
                sftp->insert_or_assign(key, path);
        };
        update("local_start_directory", profile.sftpStart.local);
        update("remote_start_directory", profile.sftpStart.remote);
    }

    toml::table algorithms;
    if (const auto *saved = doc["algorithms"].as_table())
        algorithms = *saved;
    for (size_t i = 0; i < algorithmFields.size(); ++i) {
        toml::array list;
        for (const auto &name : profile.algorithms[i])
            list.push_back(name);
        if (list.empty())
            algorithms.erase(algorithmFields[i]);
        else
            algorithms.insert_or_assign(algorithmFields[i], std::move(list));
    }
    if (algorithms.empty())
        doc.erase("algorithms");
    else
        doc.insert_or_assign("algorithms", std::move(algorithms));

    toml::table colors;
    if (const auto *saved = doc["colors"].as_table())
        colors = *saved;
    for (size_t i = 0; i < paletteFields.size(); ++i) {
        if (profile.colors[i])
            colors.insert_or_assign(paletteFields[i].name, static_cast<int>(*profile.colors[i]));
        else
            colors.erase(paletteFields[i].name);
    }
    if (colors.empty())
        doc.erase("colors");
    else
        doc.insert_or_assign("colors", std::move(colors));
}

void writeProfileDocument(const std::filesystem::path &path, const toml::table &doc)
{
    namespace fs = std::filesystem;
    const auto parent = path.parent_path();
    auto staging = parent / ".sshtv-profile";
    for (unsigned index = 1; !fs::create_directory(staging); ++index)
        staging = parent / (".sshtv-profile-" + std::to_string(index));
    const auto temporary = staging / "profile.toml";
    std::error_code ignored;
    try {
        std::ofstream output(temporary, std::ios::binary);
        output << doc << '\n';
        output.close();
        if (!output)
            throw std::runtime_error("Could not write the profile.");
        fs::rename(temporary, path);
    } catch (...) {
        fs::remove(temporary, ignored);
        fs::remove(staging, ignored);
        throw;
    }
    fs::remove(staging, ignored);
}

} // namespace

void saveProfile(const std::filesystem::path &path, const Profile &profile)
{
    validate(profile);
    toml::table doc{{"host", profile.host}, {"user", profile.user},
                    {"identity", profile.identity}, {"port", profile.port}};
    setProfileOptions(doc, profile);

    toml::array rules;
    for (const auto &rule : profile.tunnels) {
        rules.push_back(toml::table{
            {"direction", rule.direction == ForwardDirection::clientToServer ? "C2S" : "S2C"},
            {"listen_host", rule.listenHost}, {"listen_port", rule.listenPort},
            {"target_host", rule.targetHost}, {"target_port", rule.targetPort}
        });
    }
    if (!rules.empty())
        doc.insert("forwardings", std::move(rules));
    if (!profile.sftp.local.empty() || !profile.sftp.remote.empty())
        setSftpDirectories(doc, profile.sftp);
    writeProfileDocument(path, doc);
}

bool sameServer(const Profile &left, const Profile &right)
{
    return left.host == right.host && left.user == right.user && left.port == right.port;
}

void saveSftpDirectories(const std::filesystem::path &path, const Profile &profile)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot open the profile for an SFTP directory update.");
    auto doc = toml::parse(input);
    input.close();
    if (doc["host"].value_or(std::string{}) != profile.host ||
        doc["user"].value_or(std::string{}) != profile.user ||
        doc["port"].value_or<int64_t>(0) != profile.port)
        throw std::runtime_error("The profile now belongs to a different SSH server.");
    setSftpDirectories(doc, profile.sftp);
    writeProfileDocument(path, doc);
}

void saveProfileOptions(const std::filesystem::path &path, const Profile &profile)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot open the profile for an Options update.");
    auto doc = toml::parse(input);
    input.close();
    if (doc["host"].value_or(std::string{}) != profile.host ||
        doc["user"].value_or(std::string{}) != profile.user ||
        doc["port"].value_or<int64_t>(0) != profile.port)
        throw std::runtime_error("The profile now belongs to a different SSH server.");
    setProfileOptions(doc, profile);
    writeProfileDocument(path, doc);
}
