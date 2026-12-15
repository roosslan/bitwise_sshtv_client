#pragma once

#include <array>
#include <filesystem>
#include <optional>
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

struct PaletteField {
    const char *name;
    int index;
};

inline constexpr std::array paletteFields{
    PaletteField{"desktop", 1}, PaletteField{"menu_normal", 2},
    PaletteField{"menu_disabled", 3}, PaletteField{"menu_shortcut", 4},
    PaletteField{"menu_selected", 5}, PaletteField{"menu_selected_disabled", 6},
    PaletteField{"menu_selected_shortcut", 7}, PaletteField{"dialog_frame", 33},
    PaletteField{"dialog_text", 37}, PaletteField{"dialog_label", 38},
    PaletteField{"dialog_button", 41}, PaletteField{"dialog_default_button", 42},
    PaletteField{"dialog_focused_button", 43}, PaletteField{"dialog_disabled_button", 44},
    PaletteField{"dialog_button_shortcut", 45}, PaletteField{"dialog_input", 50},
    PaletteField{"dialog_input_selection", 51},
    PaletteField{"dialog_list_focus", 58}, PaletteField{"dialog_list_selection", 59}
};

using ProfileColors = std::array<std::optional<unsigned char>, paletteFields.size()>;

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
    SftpDirectories sftpStart;
    ProfileColors colors;
};

void validate(const Profile &profile);
void validateForwardings(const std::vector<ForwardRule> &rules);
Profile loadProfile(const std::filesystem::path &path);
void saveProfile(const std::filesystem::path &path, const Profile &profile);
bool sameServer(const Profile &left, const Profile &right);
void saveSftpDirectories(const std::filesystem::path &path, const Profile &profile);
void saveProfileOptions(const std::filesystem::path &path, const Profile &profile);
