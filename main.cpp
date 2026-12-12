#include "ui.h"
#include <tvision/compat/borland/dos.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <future>
#include <stdexcept>
#include <utility>

namespace {

std::deque<std::string> activity;
size_t logVersion = 0;

class ParentFirstFiles : public TFileCollection {
public:
    explicit ParentFirstFiles(ccIndex capacity) : TFileCollection(capacity, 5) {}

private:
    int compare(void *left, void *right) override
    {
        const auto &a = *static_cast<const TSearchRec *>(left);
        const auto &b = *static_cast<const TSearchRec *>(right);
        const bool aParent = std::strcmp(a.name, "..") == 0;
        const bool bParent = std::strcmp(b.name, "..") == 0;
        if (aParent != bParent)
            return aParent ? -1 : 1;
        const int byName = std::strcmp(a.name, b.name);
        if (byName == 0)
            return 0;
        const bool aDirectory = (a.attr & FA_DIREC) != 0;
        const bool bDirectory = (b.attr & FA_DIREC) != 0;
        return aDirectory != bDirectory ? (aDirectory ? 1 : -1) : byName;
    }
};

class ProfileBrowser : public TFileDialog {
public:
    ProfileBrowser() : TWindowInit(initFrame),
        TFileDialog("*.toml", "Choose TOML profile path", "~F~ile name", fdOKButton, 1)
    {
        putParentFirst();
    }

    Boolean valid(ushort command) override
    {
        const auto result = TFileDialog::valid(command);
        if (!result)
            putParentFirst();
        return result;
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evKeyDown && event.keyDown.keyCode == kbBack && current == fileList) {
            clearEvent(event);
            if (hasParent()) {
                char parent[MAXPATH] = "..";
                fileName->setData(parent);
                endModal(cmFileOpen);
            }
            return;
        }
        TFileDialog::handleEvent(event);
    }

private:
    bool hasParent() const
    {
        auto *files = fileList->list();
        return files && files->getCount() > 0 &&
            std::strcmp(files->at(0)->name, "..") == 0;
    }

    void putParentFirst()
    {
        auto *files = fileList->list();
        if (!files || files->getCount() < 2 || hasParent() ||
            std::strcmp(files->at(files->getCount() - 1)->name, "..") != 0)
            return;

        auto *ordered = new ParentFirstFiles(files->getCount());
        for (ccIndex i = 0; i < files->getCount(); ++i)
            ordered->insert(files->at(i));
        files->removeAll();
        fileList->newList(ordered);
    }
};

std::filesystem::path lastProfileState()
{
    namespace fs = std::filesystem;
    fs::path directory;
#ifdef _WIN32
    if (const auto *appData = _wgetenv(L"APPDATA"); appData && *appData)
        directory = appData;
    else if (const auto *localAppData = _wgetenv(L"LOCALAPPDATA"); localAppData && *localAppData)
        directory = localAppData;
#else
    if (const auto *config = std::getenv("XDG_CONFIG_HOME"); config && *config &&
        fs::path(config).is_absolute())
        directory = config;
    else if (const auto *home = std::getenv("HOME"); home && *home)
        directory = fs::path(home) / ".config";
#endif
    return directory.empty() ? fs::path{} : directory / "bitwise-sshtv" / "last-profile";
}

class LogView : public TListViewer {
public:
    explicit LogView(TRect bounds, TScrollBar *bar) : TListViewer(bounds, 1, nullptr, bar)
    {
        growMode = gfGrowHiX | gfGrowHiY;
        refresh();
    }

    void getText(char *dest, short item, short maxLen) override
    {
        std::snprintf(dest, static_cast<size_t>(maxLen) + 1, "%s", activity.at(item).c_str());
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evBroadcast && event.message.command == cmTimerExpired)
            refresh();
        TListViewer::handleEvent(event);
    }

private:
    size_t version = 0;

    void refresh()
    {
        if (version == logVersion)
            return;
        const bool atEnd = range == 0 || focused >= range - 1;
        setRange(static_cast<short>(activity.size()));
        if (atEnd && range)
            focusItem(range - 1);
        drawView();
        version = logVersion;
    }
};

class PasswordLine : public TInputLine {
public:
    using TInputLine::TInputLine;

    void draw() override
    {
        char mask[512];
        const auto length = std::char_traits<char>::length(data);
        std::fill_n(mask, length, '*');
        mask[length] = '\0';
        auto *secret = std::exchange(data, mask);
        TInputLine::draw();
        data = secret;
    }

    void handleEvent(TEvent &event) override
    {
        if ((event.what == evCommand &&
             (event.message.command == cmCopy || event.message.command == cmCut)) ||
            (event.what == evKeyDown &&
             (event.keyDown.keyCode == kbCtrlIns || event.keyDown.keyCode == kbCtrlC ||
              event.keyDown.keyCode == kbCtrlX || event.keyDown.keyCode == kbShiftDel))) {
            clearEvent(event);
            return;
        }
        TInputLine::handleEvent(event);
    }

    ~PasswordLine() override { std::fill_n(data, maxLen + 1, '\0'); }
};

} // namespace

TInputLine *addField(TDialog &dialog, int row, const char *label, int limit,
                     const std::string &initial, bool password)
{
    const TRect bounds(16, row, dialog.size.x - 3, row + 1);
    auto *input = password ? new PasswordLine(bounds, limit + 1) : new TInputLine(bounds, limit + 1);
    std::string padded(static_cast<size_t>(limit) + 1, '\0');
    initial.copy(padded.data(), limit);
    input->setData(padded.data());
    dialog.insert(input);
    dialog.insert(new TLabel(TRect(2, row, 15, row + 1), label, input));
    return input;
}

void addButtons(TDialog &dialog, const char *primary)
{
    const int row = dialog.size.y - 3;
    dialog.insert(new TButton(TRect(dialog.size.x - 30, row, dialog.size.x - 16, row + 2),
                              primary, cmOK, bfDefault));
    dialog.insert(new TButton(TRect(dialog.size.x - 15, row, dialog.size.x - 3, row + 2),
                              "Cancel", cmCancel, bfNormal));
}

Dialog makeDialog(int width, int height, const char *title)
{
    Dialog dialog(new TDialog(TRect(0, 0, width, height), title));
    dialog->options |= ofCentered;
    return dialog;
}

namespace {

enum class ConnectionMode { terminal, forwarding, reconnect };

class ClientApplication : public TApplication {
public:
    ClientApplication() : TProgInit(initStatus, initMenu, initDeskTop)
    {
        setTimer(30, 30);
        disableCommand(cmSftp);
        disableCommand(cmScp);
        disableCommand(cmFish);
        disableCommand(cmReconnect);
        logLine("Bitwise SSHTV Client started");
        restoreLastProfile();
    }

    void handleEvent(TEvent &event) override
    {
        TApplication::handleEvent(event);
        if (event.what == evBroadcast && event.message.command == cmTimerExpired) {
            finishConnection();
            updateSftpCommand();
            return;
        }
        if (event.what != evCommand)
            return;

        try {
            switch (event.message.command) {
                case cmReconnect: startReconnect(); break;
                case cmSsh: startConnection(ConnectionMode::terminal); break;
                case cmSftp: openFileManager(FileTransferMode::sftp); break;
                case cmScp: openFileManager(FileTransferMode::scp); break;
                case cmFish: openFileManager(FileTransferMode::fish); break;
                case cmLoadProfile: profileFile(false, false); break;
                case cmSaveProfile: profileFile(true, false); break;
                case cmSaveProfileAs: profileFile(true, true); break;
                case cmEditForwardings: applyForwardings(); break;
                case cmKeyExchange: case cmHostKey: case cmEncryption: case cmIntegrity: case cmCompression: {
                    const auto group = event.message.command - cmKeyExchange;
                    editAlgorithms(static_cast<AlgorithmGroup>(group), profile.algorithms[group]);
                    break;
                }
                case cmLog: showLog(); break;
                case cmColors: colors(); break;
                case cmAbout:
                    messageBox("Bitwise SSHTV Client " BITWISE_SSHTV_VERSION
                               "\nTurbo Vision, libssh and libvterm\n(c) Rasa, www.sborka.dev",
                               mfInformation | mfOKButton);
                    break;
                default: return;
            }
        } catch (const std::exception &error) {
            showError(error.what());
        }
        clearEvent(event);
    }

private:
    Profile profile;
    Profile pendingProfile;
    std::filesystem::path pendingProfilePath;
    std::vector<std::weak_ptr<InteractiveConnection>> connections;
    std::future<Session> pending;
    std::weak_ptr<InteractiveConnection> reconnectTarget;
    ConnectionMode pendingMode = ConnectionMode::terminal;
    std::vector<ForwardRule> pendingRules;
    std::filesystem::path profilePath;
    bool restoreNamedProfile = false;
    bool completing = false;

    static TMenuBar *initMenu(TRect rect)
    {
        rect.b.y = rect.a.y + 1;
        auto &session = *new TSubMenu("~S~ession", kbAltS)
            + *new TMenuItem("~S~SH terminal", cmSsh, kbNoKey, hcNoContext, "F2")
            + *new TMenuItem("~R~econnect SSH", cmReconnect, kbNoKey, hcNoContext, "Ctrl-F9")
            + *new TMenuItem("SF~T~P file manager", cmSftp, kbNoKey)
            + *new TMenuItem("S~C~P file manager", cmScp, kbNoKey)
            + *new TMenuItem("S~h~ell link file manager", cmFish, kbNoKey)
            + newLine()
            + *new TMenuItem("~L~oad profile", cmLoadProfile, kbNoKey, hcNoContext, "F4")
            + *new TMenuItem("Sa~v~e profile", cmSaveProfile, kbNoKey, hcNoContext, "F6")
            + *new TMenuItem("Save profile ~a~s...", cmSaveProfileAs, kbShiftF6, hcNoContext, "Shift-F6")
            + newLine()
            + *new TMenuItem("Edit port ~f~orwardings", cmEditForwardings, kbNoKey)
            + *new TMenuItem("Show lo~g~", cmLog, kbNoKey, hcNoContext, "F8")
            + newLine()
            + *new TMenuItem("E~x~it", cmQuit, kbAltX, hcNoContext, "Alt-X");
        auto &options = *new TSubMenu("~O~ptions", kbAltO)
            + *new TMenuItem("~C~olors", cmColors, kbNoKey)
            + newLine()
            + *new TMenuItem("~K~ey exchange", cmKeyExchange, kbNoKey)
            + *new TMenuItem("~H~ost key", cmHostKey, kbNoKey)
            + *new TMenuItem("~E~ncryption", cmEncryption, kbNoKey)
            + *new TMenuItem("~D~ata integrity", cmIntegrity, kbNoKey)
            + *new TMenuItem("Co~m~pression", cmCompression, kbNoKey);
        auto &help = *new TSubMenu("~H~elp", kbAltH)
            + *new TMenuItem("~A~bout", cmAbout, kbNoKey);
        return new TMenuBar(rect, session + options + help);
    }

    static TStatusLine *initStatus(TRect rect)
    {
        rect.a.y = rect.b.y - 1;
        auto &defaultKeys = *new TStatusDef(0, 0xffff)
            + *new TStatusItem("~F2~ SSH", kbF2, cmSsh)
            + *new TStatusItem("~F3~ SFTP", kbF3, cmSftp)
            + *new TStatusItem("~F4~ Load", kbF4, cmLoadProfile)
            + *new TStatusItem("~F6~ Save", kbF6, cmSaveProfile)
            + *new TStatusItem("~F8~ Log", kbF8, cmLog)
            + *new TStatusItem("~F10~ Menu", kbF10, cmMenu)
            + *new TStatusItem("~Alt-X~ Exit", kbAltX, cmQuit)
            + *new TStatusItem(nullptr, kbAltF3, cmClose);
        auto &fileKeys = *new TStatusDef(fileContext, fileContext)
            + *new TStatusItem("~Ins~ Mark", kbIns, cmMarkFile)
            + *new TStatusItem("~F3~ View", kbF3, cmViewFile)
            + *new TStatusItem("~F4~ Edit", kbF4, cmEditFile)
            + *new TStatusItem("~F5~ Copy", kbF5, cmCopyFile)
            + *new TStatusItem("~F6~ Move", kbF6, cmMoveFile)
            + *new TStatusItem("~F7~ Mkdir", kbF7, cmMakeDirectory)
            + *new TStatusItem("~F8~ Del", kbF8, cmRecycle)
            + *new TStatusItem("~F10~ Close", kbF10, cmCloseFileManager)
            + *new TStatusItem(nullptr, kbAltF3, cmClose)
            + *new TStatusItem(nullptr, kbAltF10, cmMenu)
            + *new TStatusItem(nullptr, kbCtrlF7, cmChangeFolder);
        auto &terminalKeys = *new TStatusDef(terminalContext, terminalContext)
            + *new TStatusItem("~F2~ SFTP", kbF2, cmSftp)
            + *new TStatusItem("~Ctrl-F9~ Reconnect", kbCtrlF9, cmReconnect)
            + *new TStatusItem("~Ctrl-F8~ Log", kbCtrlF8, cmLog)
            + *new TStatusItem("~Alt-F10~ Menu", kbAltF10, cmMenu)
            + *new TStatusItem("~Alt-F3~ Close", kbAltF3, cmClose)
            + *new TStatusItem("~Alt-X~ Exit", kbAltX, cmQuit);
        return new TStatusLine(rect, fileKeys + terminalKeys + defaultKeys);
    }

    bool editProfile(const char *title, const char *action)
    {
        auto dialog = makeDialog(62, 14, title);
        auto *host = addField(*dialog, 2, "~H~ost", 255, profile.host);
        auto *user = addField(*dialog, 4, "~U~ser", 255, profile.user);
        auto *port = addField(*dialog, 6, "~P~ort", 5, std::to_string(profile.port));
        auto *key = addField(*dialog, 8, "Private ~k~ey", 1023, profile.identity);
        addButtons(*dialog, action);
        host->select();

        while (deskTop->execView(dialog.get()) == cmOK) {
            int number = 0;
            const auto end = port->data + std::char_traits<char>::length(port->data);
            const auto parsed = std::from_chars(port->data, end, number);
            if (parsed.ec != std::errc{} || parsed.ptr != end)
                number = 0;
            Profile edited = profile;
            edited.host = host->data;
            edited.user = user->data;
            edited.identity = key->data;
            edited.port = number;
            try {
                validate(edited);
                if (!sameServer(edited, profile))
                    edited.sftp = {};
                profile = std::move(edited);
                return true;
            } catch (const std::exception &error) {
                showError(error.what());
            }
        }
        return false;
    }

    void profileFile(bool save, bool saveAs)
    {
        if (save)
            validate(profile);
        if (save && !saveAs && !profilePath.empty()) {
            writeProfile(profilePath);
            return;
        }
        class ProfilePathDialog : public TDialog {
        public:
            static constexpr ushort browseCommand() { return 146; }

            explicit ProfilePathDialog(const char *title) :
                TWindowInit(initFrame), TDialog(TRect(0, 0, 62, 8), title)
            {
                options |= ofCentered;
            }

            void handleEvent(TEvent &event) override
            {
                if (event.what == evCommand && event.message.command == browseCommand()) {
                    clearEvent(event);
                    endModal(browseCommand());
                    return;
                }
                TDialog::handleEvent(event);
            }
        };

        auto *pathDialog = new ProfilePathDialog(save ? "Save TOML profile as" : "Load TOML profile");
        const Dialog dialog(pathDialog);
        auto *file = addField(*dialog, 2, "~F~ile path", 1023,
                              save ? profilePath.u8string() : std::string{});
        if (save)
            dialog->insert(new TButton(TRect(3, 5, 17, 7), "~B~rowse...",
                                       pathDialog->browseCommand(), bfNormal));
        addButtons(*dialog, save ? "Save" : "Load");
        file->select();
        while (true) {
            const auto command = deskTop->execView(dialog.get());
            if (command == pathDialog->browseCommand()) {
                auto *picker = new ProfileBrowser();
                const Dialog pickerOwner(picker);
                const auto pickedCommand = deskTop->execView(picker);
                if (pickedCommand == cmFileOpen || pickedCommand == cmOK) {
                    char picked[std::max<size_t>(MAXPATH, 1024)]{};
                    picker->getFileName(picked);
                    if (std::char_traits<char>::length(picked) > static_cast<size_t>(file->maxLen))
                        showError("The selected profile path is too long.");
                    else
                        file->setData(picked);
                }
                file->select();
                continue;
            }
            if (command != cmOK)
                return;
            try {
                if (!*file->data)
                    throw std::runtime_error("Enter the TOML profile path.");
                auto path = std::filesystem::absolute(std::filesystem::u8path(file->data));
                if (save && !path.has_extension())
                    path += ".toml";
                if (save) {
                    if (std::filesystem::exists(path) && !confirm("Replace this profile?"))
                        continue;
                    writeProfile(path);
                } else {
                    profile = loadProfile(path);
                    profilePath = path;
                    restoreNamedProfile = true;
                    rememberLastProfile();
                    logLine("Loaded profile for " + profile.host);
                    messageBox(("Loaded profile for " + profile.host + ".").c_str(),
                               mfInformation | mfOKButton);
                }
                return;
            } catch (const std::exception &error) {
                showError(error.what());
            }
        }
    }

    void restoreLastProfile()
    {
        try {
            const auto state = lastProfileState();
            if (state.empty())
                return;
            std::ifstream input(state, std::ios::binary);
            const std::string saved{std::istreambuf_iterator<char>(input), {}};
            if (!saved.empty()) {
                try {
                    const auto path = std::filesystem::u8path(saved);
                    profile = loadProfile(path);
                    profilePath = path;
                    restoreNamedProfile = true;
                    logLine("Restored last profile for " + profile.host);
                    return;
                } catch (const std::exception &error) {
                    logLine(std::string("Could not restore the last profile: ") + error.what());
                }
            }

            const auto fallback = state.parent_path() / "last-connection.toml";
            if (std::filesystem::exists(fallback)) {
                profile = loadProfile(fallback);
                logLine("Restored last connection fields for " + profile.host);
            }
        } catch (const std::exception &error) {
            logLine(std::string("Could not restore connection fields: ") + error.what());
        }
    }

    void rememberLastProfile(bool useNamedProfile = true)
    {
        try {
            const auto state = lastProfileState();
            if (state.empty())
                return;
            const auto folder = state.parent_path();
            std::filesystem::create_directories(folder);
            Profile connectionFields;
            connectionFields.host = profile.host;
            connectionFields.user = profile.user;
            connectionFields.port = profile.port;
            connectionFields.identity = profile.identity;
            saveProfile(folder / "last-connection.toml", connectionFields);
            auto staging = folder / ".last-profile";
            for (unsigned index = 1; !std::filesystem::create_directory(staging); ++index)
                staging = folder / (".last-profile-" + std::to_string(index));
            const auto temporary = staging / "path";
            std::error_code ignored;
            try {
                std::ofstream output(temporary, std::ios::binary);
                if (useNamedProfile)
                    output << profilePath.u8string();
                output.close();
                if (!output)
                    throw std::runtime_error("Could not write the profile path.");
                std::filesystem::rename(temporary, state);
            } catch (...) {
                std::filesystem::remove(temporary, ignored);
                std::filesystem::remove(staging, ignored);
                throw;
            }
            std::filesystem::remove(staging, ignored);
        } catch (const std::exception &error) {
            logLine(std::string("Could not remember the last profile: ") + error.what());
        }
    }

    void writeProfile(const std::filesystem::path &path)
    {
        saveProfile(path, profile);
        for (const auto &item : connections) {
            if (auto connection = item.lock(); connection && sameServer(connection->profile, profile) &&
                (connection->profilePath.empty() || connection->profilePath == profilePath))
                connection->profilePath = path;
        }
        profilePath = path;
        restoreNamedProfile = true;
        rememberLastProfile();
        logLine("Saved profile for " + profile.host);
        messageBox("Profile saved.", mfInformation | mfOKButton);
    }

    void closeForwardings()
    {
        auto *view = deskTop->firstThat([](TView *candidate, void *) -> Boolean {
            return candidate->helpCtx == forwardingContext;
        }, nullptr);
        if (view)
            static_cast<TWindow *>(view)->close();
    }

    void applyForwardings()
    {
        if (pending.valid() || completing) {
            showError("A connection is already being established.");
            return;
        }
        if (!editForwardings(profile.tunnels))
            return;
        if (profile.tunnels.empty()) {
            closeForwardings();
            return;
        }
        startConnection(ConnectionMode::forwarding);
    }

    void startConnection(ConnectionMode mode)
    {
        if (pending.valid() || completing) {
            showError("A connection is already being established.");
            return;
        }
        const char *title = mode == ConnectionMode::forwarding ?
            "Port forwardings connection" : "SSH connection";
        const auto previousHost = profile.host;
        const auto previousUser = profile.user;
        const auto previousPort = profile.port;
        const auto previousIdentity = profile.identity;
        if ((mode == ConnectionMode::terminal || profile.host.empty() || profile.user.empty()) &&
            !editProfile(title, "Connect"))
            return;
        const bool sameEndpoint = profile.host == previousHost && profile.user == previousUser &&
            profile.port == previousPort && profile.identity == previousIdentity;
        // An edited endpoint stays a draft until the user saves it as a named profile.
        restoreNamedProfile = sameEndpoint && restoreNamedProfile;
        rememberLastProfile(restoreNamedProfile);
        pendingMode = mode;
        pendingRules = mode == ConnectionMode::forwarding ? profile.tunnels : std::vector<ForwardRule>{};
        logLine("Connecting to " + profile.host + ":" + std::to_string(profile.port));
        pendingProfile = profile;
        pendingProfilePath = restoreNamedProfile ? profilePath : std::filesystem::path{};
        pending = std::async(std::launch::async, connectTo, pendingProfile);
    }

    std::shared_ptr<InteractiveConnection> disconnectedTerminal()
    {
        for (const auto &item : connections) {
            if (auto connection = item.lock(); connection && connection->terminal &&
                deskTop->current == connection->terminal && !connection->shellOpen)
                return connection;
        }
        return {};
    }

    void startReconnect()
    {
        if (pending.valid() || completing)
            return;
        if (auto target = disconnectedTerminal()) {
            pending = std::async(std::launch::async, connectTo, target->profile);
            pendingMode = ConnectionMode::reconnect;
            reconnectTarget = target;
            logLine("Reconnecting to " + target->profile.host + ":" + std::to_string(target->profile.port));
        }
    }

    void finishReconnect(Session session)
    {
        auto previous = reconnectTarget.lock();
        reconnectTarget.reset();
        if (!previous || !previous->terminal)
            return;
        if (!verifyHost(session.get()))
            return;
        if (!authenticateWithoutPrompt(session.get())) {
            if (!previous->password ||
                ssh_userauth_password(session.get(), nullptr, previous->password->value) != SSH_AUTH_SUCCESS)
                throw std::runtime_error("SSH reconnect authentication failed. Open a new SSH session to sign in again.");
        }

        // Old file-manager and editor windows retain their original SSH session.
        auto next = std::make_shared<InteractiveConnection>(
            std::move(session), previous->profile, previous->profilePath);
        connections.emplace_back(next);
        reconnectTerminal(*previous->terminal, next);
        next->password = std::move(previous->password);
        logLine("SSH terminal reconnected");
    }

    void finishConnection()
    {
        if (completing || !pending.valid() ||
            pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;

        completing = true;
        try {
            auto session = pending.get();
            std::unique_ptr<SshPassword> password;
            if (pendingMode == ConnectionMode::reconnect) {
                finishReconnect(std::move(session));
            } else if (verifyHost(session.get()) && authenticate(session.get(),
                       pendingMode == ConnectionMode::terminal ? &password : nullptr)) {
                auto bounds = deskTop->getExtent();
                TWindow *window = nullptr;
                const char *message = nullptr;
                switch (pendingMode) {
                    case ConnectionMode::terminal: {
                        auto connection = std::make_shared<InteractiveConnection>(
                            std::move(session), std::move(pendingProfile), std::move(pendingProfilePath));
                        connection->password = std::move(password);
                        connections.emplace_back(connection);
                        window = createTerminal(bounds, std::move(connection));
                        message = "SSH terminal opened";
                        break;
                    }
                    case ConnectionMode::reconnect: break;
                    case ConnectionMode::forwarding:
                        closeForwardings();
                        window = createForwardingWindow(bounds, std::move(session), std::move(pendingRules));
                        message = "Port forwarding session opened";
                        break;
                }
                if (auto *view = validView(window)) {
                    deskTop->insert(view);
                    logLine(message);
                }
            } else {
                logLine("Connection cancelled");
            }
        } catch (const std::exception &error) {
            showError(error.what());
        }
        reconnectTarget.reset();
        completing = false;
    }

    std::shared_ptr<InteractiveConnection> activeConnection()
    {
        connections.erase(std::remove_if(connections.begin(), connections.end(),
            [](const auto &connection) { return connection.expired(); }), connections.end());
        std::shared_ptr<InteractiveConnection> mostRecent;
        for (auto item = connections.rbegin(); item != connections.rend(); ++item) {
            if (auto connection = item->lock(); connection && connection->shellOpen) {
                if (deskTop->current == connection->terminal ||
                    (deskTop->current && std::find(connection->fileManagers.begin(), connection->fileManagers.end(),
                                                  deskTop->current) != connection->fileManagers.end()))
                    return connection;
                if (!mostRecent)
                    mostRecent = std::move(connection);
            }
        }
        return mostRecent;
    }

    void updateSftpCommand()
    {
        if (!pending.valid() && !completing && disconnectedTerminal())
            enableCommand(cmReconnect);
        else
            disableCommand(cmReconnect);
        if (activeConnection()) {
            enableCommand(cmSftp);
            enableCommand(cmScp);
            enableCommand(cmFish);
        } else {
            disableCommand(cmSftp);
            disableCommand(cmScp);
            disableCommand(cmFish);
        }
    }

    void openFileManager(FileTransferMode mode)
    {
        auto connection = activeConnection();
        if (!connection)
            return;
        if (auto *manager = connection->manager(mode)) {
            manager->select();
            return;
        }
        const auto rememberDirectories = [this](InteractiveConnection &source,
                                               const SftpDirectories &directories) {
            source.profile.sftp = directories;
            const auto currentPath = restoreNamedProfile ? profilePath : std::filesystem::path{};
            if (sameServer(source.profile, profile) && source.profilePath == currentPath)
                profile.sftp = directories;
            if (!source.profilePath.empty()) {
                try {
                    saveSftpDirectories(source.profilePath, source.profile);
                } catch (const std::exception &error) {
                    logLine(std::string("Could not save SFTP directories: ") + error.what());
                }
            }
        };
        if (auto *window = validView(createFileManager(deskTop->getExtent(), connection, mode,
                                                       rememberDirectories))) {
            deskTop->insert(window);
            logLine(std::string(fileManagerTitle(mode)) + " opened on the existing SSH session");
        }
    }

    bool verifyHost(ssh_session session)
    {
        switch (ssh_session_is_known_server(session)) {
            case SSH_KNOWN_HOSTS_OK: return true;
            case SSH_KNOWN_HOSTS_NOT_FOUND:
            case SSH_KNOWN_HOSTS_UNKNOWN:
                if (!confirm("Verify this server key fingerprint before trusting it:\n" +
                             hostFingerprint(session) + "\nTrust and save this key?"))
                    return false;
                if (ssh_session_update_known_hosts(session) != SSH_OK)
                    sshFailure(session, "Could not save the trusted server key");
                logLine("Accepted new server key");
                return true;
            case SSH_KNOWN_HOSTS_CHANGED:
            case SSH_KNOWN_HOSTS_OTHER:
                throw std::runtime_error("The server key differs from known_hosts. Connection refused.");
            default:
                sshFailure(session, "Could not verify the server key");
        }
    }

    bool authenticateWithoutPrompt(ssh_session session)
    {
        const int unauthenticated = ssh_userauth_none(session, nullptr);
        if (unauthenticated == SSH_AUTH_SUCCESS)
            return true;
        if (unauthenticated == SSH_AUTH_ERROR)
            sshFailure(session, "Could not begin SSH authentication");

        const int methods = ssh_userauth_list(session, nullptr);
        if (methods & SSH_AUTH_METHOD_PUBLICKEY) {
            if (ssh_userauth_publickey_auto(session, nullptr, nullptr) == SSH_AUTH_SUCCESS)
                return true;
        }

        return false;
    }

    bool authenticate(ssh_session session, std::unique_ptr<SshPassword> *savedPassword)
    {
        if (authenticateWithoutPrompt(session))
            return true;
        const int remaining = ssh_userauth_list(session, nullptr);
        if (!(remaining & SSH_AUTH_METHOD_PASSWORD))
            throw std::runtime_error("SSH authentication requires an available private key or password.");
        auto dialog = makeDialog(57, 8, "SSH authentication");
        auto *password = static_cast<PasswordLine *>(
            addField(*dialog, 2, "~P~assword", 511, {}, true));
        addButtons(*dialog, "Sign in");
        password->select();
        while (deskTop->execView(dialog.get()) == cmOK) {
            const int result = ssh_userauth_password(session, nullptr, password->data);
            if (result == SSH_AUTH_SUCCESS && savedPassword) {
                *savedPassword = std::make_unique<SshPassword>();
                std::copy_n(password->data, std::char_traits<char>::length(password->data) + 1,
                            (*savedPassword)->value);
            }
            std::fill_n(password->data, password->maxLen + 1, '\0');
            char blank[512]{};
            password->setData(blank);
            if (result == SSH_AUTH_SUCCESS)
                return true;
            if (result == SSH_AUTH_ERROR)
                sshFailure(session, "SSH authentication failed");
            showError("The server rejected the password.");
        }
        return false;
    }

    void showLog()
    {
        auto bounds = deskTop->getExtent();
        bounds.grow(-2, -1);
        auto *window = new BlueWindow(bounds, "Current log");
        const auto size = window->size;
        auto *bar = new TScrollBar(TRect(size.x - 1, 1, size.x, size.y - 1));
        bar->growMode = gfGrowLoX | gfGrowHiX | gfGrowHiY;
        window->insert(bar);
        window->insert(new LogView(TRect(1, 1, size.x - 1, size.y - 1), bar));
        if (auto *view = validView(window))
            deskTop->insert(view);
    }

    void colors()
    {
        auto &groups = *new TColorGroup("Desktop") + *new TColorItem("Background", 1) +
            (*new TColorGroup("Menus and status") +
                *new TColorItem("Normal", 2) + *new TColorItem("Disabled", 3) +
                *new TColorItem("Shortcut", 4) + *new TColorItem("Selected", 5) +
                *new TColorItem("Selected disabled", 6) + *new TColorItem("Selected shortcut", 7)) +
            (*new TColorGroup("Dialogs") +
                *new TColorItem("Frame/background", 33) + *new TColorItem("Text", 37) +
                *new TColorItem("Label", 38) + *new TColorItem("Normal button", 41) +
                *new TColorItem("Default button", 42) + *new TColorItem("Input", 50));
        auto *dialog = new TColorDialog(static_cast<TPalette *>(nullptr), &groups);
        if (validView(dialog)) {
            dialog->setData(&getPalette());
            if (deskTop->execView(dialog) == cmOK) {
                getPalette() = *dialog->pal;
                redraw();
            }
            destroy(dialog);
        }
    }
};

} // namespace

std::string displayText(std::string text)
{
    for (char &ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 32 || byte == 127)
            ch = '?';
    }
    return text;
}

void logLine(const std::string &text)
{
    if (activity.size() >= 500)
        activity.pop_front();
    activity.push_back(displayText(text));
    ++logVersion;
}

void showError(const std::string &text)
{
    logLine(text);
    messageBox(displayText(text).c_str(), mfError | mfOKButton);
}

bool confirm(const std::string &text)
{
    return messageBox(text.c_str(), mfConfirmation | mfYesButton | mfNoButton) == cmYes;
}

int main()
{
#ifdef _WIN32
    if (std::getenv("WT_SESSION") && !std::getenv("COLORTERM"))
        _putenv_s("COLORTERM", "truecolor");
#endif
    if (ssh_init() != SSH_OK)
        return 1;
    {
        ClientApplication app;
        app.run();
    }
    ssh_finalize();
}
