#include "ui.h"
#include "trash.h"

#include <libssh/sftp.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <set>
#include <cstdio>
#include <ctime>
#include <optional>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct Entry {
    std::string name;
    bool directory = false;
    bool regular = false;
    std::optional<uintmax_t> bytes;
    std::optional<std::time_t> modified;
};

struct SftpDeleter {
    void operator()(sftp_session value) const { sftp_free(value); }
};
using Sftp = std::unique_ptr<sftp_session_struct, SftpDeleter>;

struct RemoteFileDeleter {
    void operator()(sftp_file value) const { sftp_close(value); }
};
using RemoteFile = std::unique_ptr<sftp_file_struct, RemoteFileDeleter>;

std::string joinRemote(const std::string &dir, const std::string &name)
{
    return dir == "/" ? dir + name : dir + "/" + name;
}

void sortEntries(std::vector<Entry> &entries)
{
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        if (a.name == ".." || b.name == "..")
            return a.name == ".." && b.name != "..";
        if (a.directory != b.directory)
            return a.directory;
        return a.name < b.name;
    });
}

constexpr TColorRGB panelBlue(0x0037DA);
constexpr TColorRGB selectionBlue(0x3A96DD);
constexpr TColorRGB panelWhite(0xF2F2F2);
constexpr TColorRGB panelYellow(0xFFFF00);
constexpr TColorRGB statusGray(0xCCCCCC);
constexpr TColorAttr panelTitle(panelWhite, panelBlue);
constexpr TColorAttr panelStatus(TColorRGB(0x000000), statusGray);

struct FileColumns {
    explicit FileColumns(int width) :
        dateWidth(12),
        sizeWidth(width >= 50 ? 15 : width >= 38 ? 12 : 8),
        sizeStart(width - dateWidth - sizeWidth - 1),
        dateStart(width - dateWidth)
    {}

    const int dateWidth;
    int sizeWidth;
    int sizeStart;
    int dateStart;
};

std::string displaySize(const Entry &entry)
{
    if (entry.name == "..")
        return {};
    if (entry.directory)
        return "<DIR>";
    if (!entry.bytes)
        return {};

    constexpr uintmax_t kilobyte = 1024;
    constexpr uintmax_t megabyte = kilobyte * 1024;
    constexpr uintmax_t gigabyte = megabyte * 1024;
    const auto bytes = *entry.bytes;
    if (bytes > gigabyte)
        return std::to_string(bytes / megabyte) + 'M';
    if (bytes > kilobyte)
        return std::to_string(bytes / kilobyte) + 'K';
    return std::to_string(bytes);
}

bool localTime(std::time_t timestamp, std::tm &time)
{
#ifdef _WIN32
    return localtime_s(&time, &timestamp) == 0;
#else
    return localtime_r(&timestamp, &time) != nullptr;
#endif
}

std::string displayDate(const Entry &entry, int currentYear)
{
    if (!entry.modified)
        return {};
    std::tm time{};
    if (!localTime(*entry.modified, time))
        return {};

    static constexpr const char *months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    char result[32]{};
    if (time.tm_year == currentYear)
        std::snprintf(result, sizeof(result), "%s %2d %02d:%02d",
                      months[time.tm_mon], time.tm_mday, time.tm_hour, time.tm_min);
    else
        std::snprintf(result, sizeof(result), "%s %2d %d",
                      months[time.tm_mon], time.tm_mday, time.tm_year + 1900);
    return result;
}
class FilePanel : public TListViewer {
public:
    FilePanel(TRect bounds, TScrollBar *scroll) : TListViewer(bounds, 1, nullptr, scroll)
    {
        options |= ofFirstClick;
        options &= ~ofPreProcess;
    }

    void draw() override
    {
        const bool active = (state & (sfSelected | sfActive)) == (sfSelected | sfActive);
        TDrawBuffer line;
        const FileColumns columns(size.x);
        std::tm now{};
        const int currentYear = localTime(std::time(nullptr), now) ? now.tm_year : -1;
        for (int row = 0; row < size.y; ++row) {
            const int item = topItem + row;
            const bool isMarked = item < range && marked.count(entries[item].name);
            const bool isCurrent = item < range && focused == item && active;
            const TColorAttr color(isMarked ? panelYellow : panelWhite,
                                   isCurrent ? selectionBlue : panelBlue);
            line.moveChar(0, ' ', color, size.x);
            if (item < range) {
                const auto &entry = entries[item];
                const auto name = displayText(entry.directory ? "/" + entry.name : entry.name);
                line.moveStr(0, (isMarked ? "* " : "  ") + name, color,
                             std::max(0, columns.sizeStart - 1));
                if (columns.sizeStart > 0) {
                    const auto bytes = displaySize(entry);
                    const int padding = std::max(0, columns.sizeWidth - static_cast<int>(bytes.size()));
                    line.moveStr(columns.sizeStart + padding, bytes,
                                 color, columns.sizeWidth);
                    line.moveStr(columns.dateStart, displayDate(entry, currentYear),
                                 color, columns.dateWidth);
                }
            }
            drawSeparators(line, 0, columns, color.getBackground());
            writeLine(0, row, size.x, 1, line);
        }
    }

    void drawColumnTitles(TDrawBuffer &line, int offset)
    {
        const FileColumns columns(size.x);
        drawSeparators(line, offset, columns, panelBlue);
        line.moveStr(offset + 2, "Name", panelTitle, std::max(0, columns.sizeStart - 3));
        if (columns.sizeStart > 0) {
            line.moveStr(offset + columns.sizeStart + columns.sizeWidth - 4, "Size", panelTitle);
            line.moveStr(offset + columns.dateStart, "Modified", panelTitle, columns.dateWidth);
        }
    }

    void mark()
    {
        if (const auto *entry = selected(); entry && entry->name != "..") {
            if (!marked.erase(entry->name))
                marked.insert(entry->name);
        }
        if (focused + 1 < range)
            focusItem(focused + 1);
        drawView();
    }

    std::vector<Entry> selection() const
    {
        std::vector<Entry> result;
        for (const auto &entry : entries)
            if (marked.count(entry.name))
                result.push_back(entry);
        if (result.empty())
            if (const auto *entry = selected(); entry && entry->name != "..")
                result.push_back(*entry);
        return result;
    }

    void display(std::vector<Entry> data)
    {
        sortEntries(data);
        if (data.size() > static_cast<size_t>(std::numeric_limits<short>::max()))
            data.resize(std::numeric_limits<short>::max());
        entries = std::move(data);
        marked.clear();
        setRange(static_cast<short>(entries.size()));
        if (range)
            focusItem(0);
        drawView();
    }

    const Entry *selected() const
    {
        return focused >= 0 && static_cast<size_t>(focused) < entries.size() ?
            &entries[focused] : nullptr;
    }

private:
    static void drawSeparators(TDrawBuffer &line, int offset, const FileColumns &columns, TColor background)
    {
        if (columns.sizeStart <= 0)
            return;
        const TColorAttr color(TColorRGB(0x75AFFF), background);
        line.moveStr(offset + columns.sizeStart - 1, "│", color, 1);
        line.moveStr(offset + columns.dateStart - 1, "│", color, 1);
    }

    std::vector<Entry> entries;
    std::set<std::string> marked;
};

class FileContents : public TListViewer {
public:
    FileContents(TRect bounds, TScrollBar *bar, std::vector<std::string> lines) :
        TListViewer(bounds, 1, nullptr, bar), lines(std::move(lines))
    {
        growMode = gfGrowHiX | gfGrowHiY;
        setRange(static_cast<short>(this->lines.size()));
    }

    void getText(char *dest, short item, short maxLen) override
    {
        std::snprintf(dest, static_cast<size_t>(maxLen) + 1, "%s", lines.at(item).c_str());
    }

private:
    std::vector<std::string> lines;
};

void showFileViewer(const std::string &name, const std::string &text, size_t limit)
{
    auto bounds = TProgram::deskTop->getExtent();
    auto window = std::make_unique<CyanWindow>(bounds, "View: " + name, true);
    auto bar = std::make_unique<TScrollBar>(
        TRect(window->size.x - 1, 1, window->size.x, window->size.y - 1));
    bar->growMode = gfGrowLoX | gfGrowHiX | gfGrowHiY;
    std::vector<std::string> lines;
    const auto columns = static_cast<size_t>(std::clamp(window->size.x - 5, 15, 240));
    for (size_t pos = 0; pos < std::min(text.size(), limit) && lines.size() < 32766;) {
        const auto end = std::min(std::min(text.size(), limit), pos + columns);
        const auto newline = text.find('\n', pos);
        auto next = std::min(end, newline);
        if (next != newline && next < text.size()) {
            while (next > pos && (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80)
                --next;
            if (next == pos)
                next = end;
        }
        auto line = text.substr(pos, next - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::replace(line.begin(), line.end(), '\t', ' ');
        lines.push_back(displayText(std::move(line)));
        pos = next + (next == newline);
    }
    if (text.size() > limit || lines.size() == 32766)
        lines.push_back("[Preview truncated]");
    if (lines.empty())
        lines.emplace_back("[Empty file]");
    auto *view = new FileContents(TRect(1, 1, window->size.x - 1, window->size.y - 1),
                                  bar.get(), std::move(lines));
    window->insert(bar.release());
    window->insert(view);
    if (auto *valid = TProgram::application->validView(window.release()))
        TProgram::deskTop->insert(valid);
}

void editLocalFile(const fs::path &path)
{
    struct Suspended {
        Suspended() { TProgram::application->suspend(); }
        ~Suspended() { TProgram::application->resume(); }
    };
    int result = -1;
    {
        const Suspended suspend;
#ifdef _WIN32
        const auto quotedPath = L"\"" + path.wstring() + L"\"";
        const wchar_t *names[] = {L"vi.exe", L"vim.exe"};
        for (const auto *name : names) {
            const wchar_t *args[] = {name, quotedPath.c_str(), nullptr};
            result = static_cast<int>(_wspawnvp(_P_WAIT, name, args));
            if (result != -1 || errno != ENOENT)
                break;
        }
#else
        auto filename = path.string();
        char name[] = "vi";
        char *args[] = {name, filename.data(), nullptr};
        pid_t child = 0;
        if (posix_spawnp(&child, name, nullptr, nullptr, args, environ) == 0) {
            int status = 0;
            pid_t finished;
            do {
                finished = waitpid(child, &status, 0);
            } while (finished < 0 && errno == EINTR);
            if (finished > 0 && WIFEXITED(status))
                result = WEXITSTATUS(status);
        }
#endif
    }
    if (result < 0)
        throw std::runtime_error("Could not run local vi. Install vi or Vim and add it to PATH.");
    if (result != 0)
        throw std::runtime_error("Local vi exited with status " + std::to_string(result) + ".");
}

void moveLocalItem(const fs::path &from, const fs::path &to)
{
#ifdef _WIN32
    if (!MoveFileExW(from.c_str(), to.c_str(), 0)) {
        const std::error_code error(static_cast<int>(GetLastError()), std::system_category());
        throw fs::filesystem_error("Could not move local item", from, to, error);
    }
#else
    if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) < 0) {
        const std::error_code error(errno, std::generic_category());
        throw fs::filesystem_error("Could not move local item", from, to, error);
    }
#endif
}

class FileManager : public TWindow {
public:
    FileManager(TRect bounds, std::shared_ptr<InteractiveConnection> connection) :
        TWindowInit(initFrame), TWindow(bounds, "SFTP file manager", wnNoNumber),
        connection(std::move(connection))
    {
        const auto leftPath = fs::current_path();
        auto left = listLocal(leftPath);
        std::string rightPath;
        std::vector<Entry> right;
        {
            BlockingSsh blocking(*this->connection);
            sftp.reset(sftp_new(session()));
            try {
                if (!sftp || sftp_init(sftp.get()) != SSH_OK)
                    sshFailure(session(), "Could not initialize SFTP");
                rightPath = canonicalRemote(".");
                right = listRemote(rightPath);
            } catch (...) {
                sftp.reset();
                throw;
            }
        }
        palette = wpBlueWindow;
        eventMask |= evBroadcast;
        helpCtx = fileContext;
        addPanels();
        setLocal(leftPath, std::move(left));
        setRemote(std::move(rightPath), std::move(right));
        localPanel->select();
        this->connection->fileManager = this;
    }

    ~FileManager() override
    {
        if (transfer.valid())
            transfer.wait();
        connection->fileManager = nullptr;
        BlockingSsh blocking(*connection);
        sftp.reset();
    }

    void sizeLimits(TPoint &minimum, TPoint &maximum) override
    {
        TWindow::sizeLimits(minimum, maximum);
        minimum.x = 58;
        minimum.y = 10;
    }

    void changeBounds(const TRect &bounds) override
    {
        TWindow::changeBounds(bounds);
        layoutPanels();
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evBroadcast && event.message.command == cmTimerExpired) {
            finishTransfer();
            return;
        }

        if (event.what == evKeyDown && event.keyDown.keyCode == kbEnter) {
            clearEvent(event);
            if (!transfer.valid())
                runAction([this] { openDirectory(); });
            return;
        }
        if (event.what == evKeyDown && event.keyDown.keyCode == kbDel) {
            event.what = evCommand;
            event.message.command = cmRecycle;
            event.message.infoPtr = nullptr;
        }
        if (event.what == evCommand) {
            const auto command = event.message.command;
            if (command == cmCloseFileManager) {
                clearEvent(event);
                close();
                return;
            }
            if (command == cmMarkFile) {
                selectedPanel().mark();
                clearEvent(event);
                return;
            }
            if (command == cmCopyFile || command == cmChangeFolder || command == cmRecycle ||
                command == cmViewFile || command == cmEditFile || command == cmMoveFile ||
                command == cmMakeDirectory) {
                clearEvent(event);
                if (!transfer.valid())
                    runAction([this, command] {
                        switch (command) {
                            case cmCopyFile: copyFiles(); break;
                            case cmChangeFolder: changeFolder(); break;
                            case cmRecycle: deleteEntries(); break;
                            case cmViewFile: viewFile(); break;
                            case cmEditFile: editFile(); break;
                            case cmMoveFile: moveFiles(); break;
                            case cmMakeDirectory: makeDirectory(); break;
                        }
                    });
                return;
            }
        }
        TWindow::handleEvent(event);
    }

    Boolean valid(ushort command) override
    {
        if ((command == cmClose || command == cmQuit) && transfer.valid()) {
            showError("Wait for the file transfer to finish.");
            return False;
        }
        return TWindow::valid(command);
    }

private:
    class PanelChrome : public TView {
    public:
        PanelChrome(FileManager &manager, bool header) :
            TView(TRect(0, 0, 1, 1)), manager(manager), header(header) {}

        void draw() override
        {
            if (size.x <= 0)
                return;
            TDrawBuffer line;
            if (header) {
                const auto &left = *manager.localPanel;
                const auto &right = *manager.remotePanel;
                const int rightOffset = left.size.x + 1;
                line.moveChar(0, ' ', panelTitle, size.x);
                line.moveStr(0, "Local: " + displayText(manager.localPath.u8string()),
                             panelTitle, left.size.x);
                line.moveStr(rightOffset, "Remote: " + displayText(manager.remotePath),
                             panelTitle, right.size.x);
                writeLine(0, 0, size.x, 1, line);
                line.moveChar(0, ' ', panelTitle, size.x);
                manager.localPanel->drawColumnTitles(line, 0);
                manager.remotePanel->drawColumnTitles(line, rightOffset);
                writeLine(0, 1, size.x, 1, line);
            } else {
                const auto text = manager.transfer.valid() ? "Transferring..." :
                    "Tab Switch   Enter Open folder   Ctrl-F7 Go to folder";
                line.moveChar(0, ' ', panelStatus, size.x);
                line.moveStr(0, text, panelStatus, size.x);
                writeLine(0, 0, size.x, 1, line);
            }
        }

    private:
        FileManager &manager;
        bool header;
    };

    std::shared_ptr<InteractiveConnection> connection;
    ssh_session session() const { return connection->session.get(); }
    Sftp sftp;
    fs::path localPath;
    std::string remotePath;
    FilePanel *localPanel = nullptr;
    FilePanel *remotePanel = nullptr;
    TScrollBar *localScroll = nullptr;
    TScrollBar *remoteScroll = nullptr;
    PanelChrome *heading = nullptr;
    PanelChrome *status = nullptr;
    std::future<std::string> transfer;

    void addPanels()
    {
        localScroll = new TScrollBar(TRect(0, 0, 1, 1));
        remoteScroll = new TScrollBar(TRect(0, 0, 1, 1));
        insert(localScroll);
        insert(remoteScroll);
        localPanel = new FilePanel(TRect(1, 2, 2, 3), localScroll);
        remotePanel = new FilePanel(TRect(2, 2, 3, 3), remoteScroll);
        insert(localPanel);
        insert(remotePanel);
        heading = new PanelChrome(*this, true);
        status = new PanelChrome(*this, false);
        insert(heading);
        insert(status);
        layoutPanels();
    }

    void layoutPanels()
    {
        if (!remotePanel)
            return;
        const int half = size.x / 2;
        const int bottom = std::max(4, size.y - 2);
        localPanel->changeBounds(TRect(1, 3, half - 1, bottom));
        localScroll->changeBounds(TRect(half - 1, 3, half, bottom));
        remotePanel->changeBounds(TRect(half, 3, size.x - 2, bottom));
        remoteScroll->changeBounds(TRect(size.x - 2, 3, size.x - 1, bottom));
        heading->changeBounds(TRect(1, 1, size.x - 1, 3));
        status->changeBounds(TRect(1, size.y - 2, size.x - 1, size.y - 1));
    }

    template<class Action>
    void runAction(Action action)
    {
        try {
            action();
        } catch (const std::exception &error) {
            showError(error.what());
        }
    }

    static std::vector<Entry> listLocal(const fs::path &path)
    {
        std::vector<Entry> entries;
        if (path.has_parent_path() && path.parent_path() != path)
            entries.push_back({"..", true});
        for (const auto &entry : fs::directory_iterator(path)) {
            std::error_code error;
            const auto type = entry.status(error).type();
            Entry item{entry.path().filename().u8string(),
                       type == fs::file_type::directory, type == fs::file_type::regular};
            if (item.regular) {
                const auto bytes = entry.file_size(error);
                if (!error)
                    item.bytes = bytes;
            }
            const auto time = entry.last_write_time(error);
            if (!error) {
                const auto wall = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                    time - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                item.modified = std::chrono::system_clock::to_time_t(wall);
            }
            entries.push_back(std::move(item));
        }
        return entries;
    }

    std::vector<Entry> listRemote(const std::string &path) const
    {
        const std::unique_ptr<sftp_dir_struct, decltype(&sftp_closedir)>
            dir(sftp_opendir(sftp.get(), path.c_str()), sftp_closedir);
        if (!dir)
            sshFailure(session(), "Could not open remote directory");
        std::vector<Entry> entries;
        if (path != "/")
            entries.push_back({"..", true});

        while (auto raw = sftp_readdir(sftp.get(), dir.get())) {
            const std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>
                attr(raw, sftp_attributes_free);
            const std::string name = attr->name ? attr->name : "";
            if (!name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos) {
                Entry item{name, attr->type == SSH_FILEXFER_TYPE_DIRECTORY,
                           attr->type == SSH_FILEXFER_TYPE_REGULAR};
                if (attr->flags & SSH_FILEXFER_ATTR_SIZE)
                    item.bytes = attr->size;
                if (attr->flags & SSH_FILEXFER_ATTR_ACMODTIME)
                    item.modified = static_cast<std::time_t>(attr->mtime);
                else if (attr->flags & SSH_FILEXFER_ATTR_MODIFYTIME)
                    item.modified = static_cast<std::time_t>(attr->mtime64);
                entries.push_back(std::move(item));
            }
        }
        if (!sftp_dir_eof(dir.get()))
            sshFailure(session(), "Could not read remote directory");
        return entries;
    }

    void setLocal(fs::path path, std::vector<Entry> entries)
    {
        localPath = std::move(path);
        localPanel->display(std::move(entries));
        heading->drawView();
    }

    void setRemote(std::string path, std::vector<Entry> entries)
    {
        remotePath = std::move(path);
        remotePanel->display(std::move(entries));
        heading->drawView();
    }

    FilePanel &selectedPanel() const
    {
        return *(current == remotePanel ? remotePanel : localPanel);
    }

    bool localSelected() const { return current != remotePanel; }

    std::string canonicalRemote(const std::string &candidate) const
    {
        const std::unique_ptr<char, decltype(&ssh_string_free_char)>
            path(sftp_canonicalize_path(sftp.get(), candidate.c_str()), ssh_string_free_char);
        if (!path)
            sshFailure(session(), "Could not resolve the remote path");
        return path.get();
    }

    std::string remoteDestination(const std::string &path) const
    {
        return path.front() == '/' ? path : joinRemote(remotePath, path);
    }

    fs::path localDestination(const std::string &path) const
    {
        return localPath / fs::u8path(path);
    }

    static fs::path localName(const std::string &name)
    {
        const auto path = fs::u8path(name);
        if (name.empty() || name == "." || name == ".." ||
            path.has_root_path() || path.has_parent_path() || path.filename() != path
#ifdef _WIN32
            || name.find_first_of("\\:*?\"<>|") != std::string::npos ||
            name.back() == '.' || name.back() == ' '
#endif
        )
            throw std::runtime_error("The filename is invalid on the local filesystem.");
        return path;
    }

    void openDirectory()
    {
        const auto *entry = selectedPanel().selected();
        if (!entry || !entry->directory)
            return;
        goToFolder(entry->name);
    }

    std::string askPath(const std::string &title, const char *label, const char *action,
                        const std::string &initial = {})
    {
        auto dialog = makeDialog(65, 8, title.c_str());
        auto *input = addField(*dialog, 2, label, 1023, initial);
        addButtons(*dialog, action);
        input->select();
        return TProgram::deskTop->execView(dialog.get()) == cmOK ? input->data : "";
    }

    void goToFolder(const std::string &requested)
    {
        if (localSelected()) {
            const auto directory = localDestination(requested).lexically_normal();
            setLocal(directory, listLocal(directory));
        } else {
            BlockingSsh blocking(*connection);
            const auto directory = canonicalRemote(remoteDestination(requested));
            setRemote(directory, listRemote(directory));
        }
    }

    void changeFolder()
    {
        const bool local = localSelected();
        const auto requested = askPath(local ? "Local directory" : "Remote directory",
                                       "~F~older", "Open", local ? localPath.u8string() : remotePath);
        if (!requested.empty())
            goToFolder(requested);
    }

    std::vector<Entry> selectedEntries() const
    {
        auto entries = selectedPanel().selection();
        if (entries.empty())
            throw std::runtime_error("Select a file or directory.");
        return entries;
    }

    Entry focusedFile() const
    {
        const auto *entry = selectedPanel().selected();
        if (!entry || !entry->regular)
            throw std::runtime_error("Focus a regular file.");
        return *entry;
    }

    std::string describe(const std::vector<Entry> &entries) const
    {
        return entries.size() == 1 ? displayText(entries.front().name) :
            std::to_string(entries.size()) + " selected items";
    }

    void refreshSelectedPanel()
    {
        if (localSelected()) {
            setLocal(localPath, listLocal(localPath));
        } else {
            BlockingSsh blocking(*connection);
            setRemote(remotePath, listRemote(remotePath));
        }
    }

    static bool confirmDelete(const std::string &text)
    {
        class DeleteDialog : public TDialog {
        public:
            explicit DeleteDialog(const std::string &text) :
                TWindowInit(initFrame), TDialog(TRect(0, 0, 57, 10), "Delete")
            {
                options |= ofCentered;
                insert(new TStaticText(TRect(3, 2, 54, 7), text.c_str()));
                insert(new TButton(TRect(15, 7, 27, 9), "~Y~es", cmYes, bfNormal));
                auto *cancel = new TButton(TRect(30, 7, 42, 9), "~N~o", cmNo, bfDefault);
                insert(cancel);
                cancel->select();
            }

            TColorAttr mapColor(uchar index) override
            {
                if (index == 11)
                    return TColorAttr(TColorRGB(0x9C0000), TColorRGB(0xFFFFFF));
                return TColorAttr(TColorRGB(0xFFFFFF), TColorRGB(0x9C0000));
            }
        };

        const Dialog dialog(new DeleteDialog(text));
        return TProgram::deskTop->execView(dialog.get()) == cmYes;
    }

    void deleteEntries()
    {
        const auto entries = selectedEntries();
        const bool local = localSelected();
        const auto target = describe(entries);
        if (!confirmDelete(local ? "Move " + target + " to the system Trash?" :
                           "Permanently delete " + target + "\nfrom the server, including folder contents?"))
            return;

        try {
            if (local) {
                for (const auto &entry : entries)
                    moveToTrash(localPath / localName(entry.name));
            } else {
                BlockingSsh blocking(*connection);
                for (const auto &entry : entries)
                    deleteRemoteTree(joinRemote(remotePath, entry.name));
            }
        } catch (...) {
            refreshSelectedPanel();
            throw;
        }
        refreshSelectedPanel();
        logLine((local ? "Moved to Trash: " : "Deleted from server: ") + target);
    }

    void deleteRemoteTree(const std::string &path)
    {
        const std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>
            info(sftp_lstat(sftp.get(), path.c_str()), sftp_attributes_free);
        if (!info)
            sshFailure(session(), "Could not inspect remote item");
        if (info->type == SSH_FILEXFER_TYPE_DIRECTORY) {
            for (const auto &entry : listRemote(path))
                if (entry.name != "..")
                    deleteRemoteTree(joinRemote(path, entry.name));
            if (sftp_rmdir(sftp.get(), path.c_str()) != SSH_OK)
                sshFailure(session(), "Could not delete remote directory");
        } else if (sftp_unlink(sftp.get(), path.c_str()) != SSH_OK) {
            sshFailure(session(), "Could not delete remote file");
        }
    }

    void makeDirectory()
    {
        const auto requested = askPath("New directory", "~N~ame", "Create");
        if (requested.empty())
            return;
        if (localSelected()) {
            if (!fs::create_directory(localDestination(requested)))
                throw std::runtime_error("The local directory already exists.");
        } else {
            BlockingSsh blocking(*connection);
            if (sftp_mkdir(sftp.get(), remoteDestination(requested).c_str(), 0755) != SSH_OK)
                sshFailure(session(), "Could not create remote directory");
        }
        refreshSelectedPanel();
    }

    void moveFiles()
    {
        const auto entries = selectedEntries();
        const auto initial = localSelected() ?
            (entries.size() == 1 ? (localPath / localName(entries.front().name)).u8string() : localPath.u8string()) :
            (entries.size() == 1 ? joinRemote(remotePath, entries.front().name) : remotePath);
        const auto requested = askPath("Rename or move " + describe(entries), "~T~o", "Move", initial);
        if (requested.empty() || (entries.size() == 1 && requested == initial))
            return;

        try {
            if (localSelected()) {
                const auto destination = localDestination(requested);
                const bool intoDirectory = fs::is_directory(destination);
                if (entries.size() > 1 && !intoDirectory)
                    throw std::runtime_error("Select an existing directory for multiple items.");
                for (const auto &entry : entries) {
                    const auto name = localName(entry.name);
                    const auto from = localPath / name;
                    const auto to = intoDirectory ? destination / name : destination;
                    moveLocalItem(from, to);
                }
            } else {
                BlockingSsh blocking(*connection);
                const auto destination = remoteDestination(requested);
                const std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>
                    info(sftp_stat(sftp.get(), destination.c_str()), sftp_attributes_free);
                const bool intoDirectory = info && info->type == SSH_FILEXFER_TYPE_DIRECTORY;
                if (entries.size() > 1 && !intoDirectory)
                    throw std::runtime_error("Select an existing directory for multiple items.");
                for (const auto &entry : entries) {
                    const auto from = joinRemote(remotePath, entry.name);
                    const auto to = intoDirectory ? joinRemote(destination, entry.name) : destination;
                    if (sftp_rename(sftp.get(), from.c_str(), to.c_str()) != SSH_OK)
                        sshFailure(session(), "Could not move remote item");
                }
            }
        } catch (...) {
            refreshSelectedPanel();
            throw;
        }
        refreshSelectedPanel();
    }

    void viewFile()
    {
        if (const auto *selected = selectedPanel().selected(); selected && selected->name == "..") {
            openDirectory();
            return;
        }
        const auto entry = focusedFile();
        constexpr size_t limit = 1024 * 1024;
        std::string content;
        if (localSelected()) {
            std::ifstream input(localPath / localName(entry.name), std::ios::binary);
            if (!input)
                throw std::runtime_error("Could not open the local file.");
            content.resize(limit + 1);
            input.read(content.data(), content.size());
            if (input.bad())
                throw std::runtime_error("Could not read the local file.");
            content.resize(input.gcount());
        } else {
            BlockingSsh blocking(*connection);
            const auto path = joinRemote(remotePath, entry.name);
            const RemoteFile input(sftp_open(sftp.get(), path.c_str(), O_RDONLY, 0));
            if (!input)
                sshFailure(session(), "Could not open the remote file");
            char buffer[8192];
            while (content.size() <= limit) {
                const auto count = sftp_read(input.get(), buffer,
                    std::min(sizeof(buffer), limit + 1 - content.size()));
                if (count < 0)
                    sshFailure(session(), "Could not read the remote file");
                if (!count)
                    break;
                content.append(buffer, count);
            }
        }
        showFileViewer(displayText(entry.name), content, limit);
    }

    void editFile()
    {
        const auto entry = focusedFile();
        if (localSelected()) {
            editLocalFile(localPath / localName(entry.name));
        } else {
            auto *window = createTerminal(TProgram::deskTop->getExtent(), connection,
                                          joinRemote(remotePath, entry.name));
            if (auto *view = TProgram::application->validView(window))
                TProgram::deskTop->insert(view);
        }
    }

    void copyFiles()
    {
        const bool upload = localSelected();
        const auto entries = selectedEntries();
        const std::string operation = std::string(upload ? "Upload " : "Download ") + describe(entries);
        if (!confirm(operation + "?"))
            return;

        logLine(operation);
        transfer = std::async(std::launch::async, [this, upload, entries, operation] {
            BlockingSsh blocking(*connection);
            for (const auto &entry : entries) {
                const auto local = localPath / localName(entry.name);
                const auto remote = joinRemote(remotePath, entry.name);
                if (upload)
                    sendTree(local, remote);
                else
                    receiveTree(remote, local, entry);
            }
            return operation + " completed";
        });
        status->drawView();
    }

    void finishTransfer()
    {
        if (!transfer.valid() || transfer.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;

        runAction([this] { logLine(transfer.get()); });
        runAction([this] {
            setLocal(localPath, listLocal(localPath));
            BlockingSsh blocking(*connection);
            setRemote(remotePath, listRemote(remotePath));
        });
        status->drawView();
    }

    void sendTree(const fs::path &local, const std::string &remote)
    {
        const auto status = fs::symlink_status(local);
        if (fs::is_regular_file(status)) {
            sendFile(local, remote);
            return;
        }
        if (!fs::is_directory(status))
            throw std::runtime_error("Only regular files and directories can be copied.");
        if (sftp_mkdir(sftp.get(), remote.c_str(), 0755) != SSH_OK)
            sshFailure(session(), "Could not create remote destination directory");
        for (const auto &child : fs::directory_iterator(local))
            sendTree(child.path(), joinRemote(remote, child.path().filename().u8string()));
    }

    void receiveTree(const std::string &remote, const fs::path &local, const Entry &entry)
    {
        if (entry.regular) {
            receiveFile(remote, local);
            return;
        }
        if (!entry.directory)
            throw std::runtime_error("Only regular files and directories can be copied.");
        if (!fs::create_directory(local))
            throw std::runtime_error("The local destination directory already exists.");
        for (const auto &child : listRemote(remote))
            if (child.name != "..")
                receiveTree(joinRemote(remote, child.name), local / localName(child.name), child);
    }

    void sendFile(const fs::path &path, const std::string &remote)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            throw std::runtime_error("Could not open the local source file.");
        RemoteFile out(sftp_open(sftp.get(), remote.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644));
        if (!out)
            sshFailure(session(), "Could not create remote destination");
        try {
            char buffer[32768];
            while (in.read(buffer, sizeof(buffer)) || in.gcount()) {
                size_t offset = 0;
                const auto count = static_cast<size_t>(in.gcount());
                while (offset < count) {
                    const auto written = sftp_write(out.get(), buffer + offset, count - offset);
                    if (written <= 0)
                        sshFailure(session(), "Could not write remote file");
                    offset += static_cast<size_t>(written);
                }
            }
            if (in.bad() || !in.eof())
                throw std::runtime_error("Could not read the local source file.");
            if (sftp_close(out.release()) != SSH_OK)
                sshFailure(session(), "Could not close the remote file");
        } catch (...) {
            out.reset();
            sftp_unlink(sftp.get(), remote.c_str());
            throw;
        }
    }

    void receiveFile(const std::string &remote, const fs::path &destination)
    {
        if (fs::exists(destination))
            throw std::runtime_error("The local destination already exists.");
        const RemoteFile in(sftp_open(sftp.get(), remote.c_str(), O_RDONLY, 0));
        if (!in)
            sshFailure(session(), "Could not open the remote file");
        auto tempDir = destination.parent_path() / ".sshtv-transfer";
        for (unsigned suffix = 1; !fs::create_directory(tempDir); ++suffix)
            tempDir = destination.parent_path() / (".sshtv-transfer-" + std::to_string(suffix));

        const auto temp = tempDir / "download";
        try {
            std::ofstream out(temp, std::ios::binary);
            if (!out)
                throw std::runtime_error("Could not create the local download.");
            char buffer[32768];
            while (true) {
                const auto count = sftp_read(in.get(), buffer, sizeof(buffer));
                if (count < 0)
                    sshFailure(session(), "Could not read the remote file");
                if (!count)
                    break;
                if (!out.write(buffer, count))
                    throw std::runtime_error("Could not write the local download.");
            }
            out.close();
            if (!out)
                throw std::runtime_error("Could not close the local download.");
            std::error_code linkError;
            fs::create_hard_link(temp, destination, linkError);
            if (linkError == std::errc::operation_not_supported) {
                if (!fs::copy_file(temp, destination, fs::copy_options::none))
                    throw std::runtime_error("Could not finish the local download.");
            } else if (linkError) {
                throw fs::filesystem_error("Could not finish the local download",
                                           destination, linkError);
            }
        } catch (...) {
            std::error_code ignored;
            fs::remove(temp, ignored);
            fs::remove(tempDir, ignored);
            throw;
        }
        std::error_code ignored;
        fs::remove(temp, ignored);
        fs::remove(tempDir, ignored);
    }
};

} // namespace

TWindow *createFileManager(TRect bounds, std::shared_ptr<InteractiveConnection> connection)
{
    return new FileManager(bounds, std::move(connection));
}
