#define Uses_TText
#include "ui.h"
#include "trash.h"

#include <libssh/sftp.h>
#ifdef _WIN32
#include "shell-menu.h"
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
#include <atomic>
#include <chrono>
#include <charconv>
#include <cerrno>
#include <set>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string_view>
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

#ifdef _WIN32
struct LocalDrive {
    fs::path root;
    std::string description;
};

std::vector<LocalDrive> listLocalDrives(const fs::path &currentDrive)
{
    const DWORD mask = GetLogicalDrives();
    if (!mask)
        throw std::runtime_error("Could not list Windows drives.");

    struct ErrorMode {
        DWORD previous = 0;
        bool changed = SetThreadErrorMode(SEM_FAILCRITICALERRORS, &previous) != 0;
        ~ErrorMode() { if (changed) SetThreadErrorMode(previous, nullptr); }
    } errorMode;

    std::vector<LocalDrive> drives;
    for (unsigned index = 0; index < 26; ++index) {
        if (!(mask & (DWORD{1} << index)))
            continue;
        const wchar_t root[]{static_cast<wchar_t>(L'A' + index), L':', L'\\', L'\0'};
        const auto driveName = fs::path(root).root_name();
        const auto type = GetDriveTypeW(root);
        const char *kind = "Unknown";
        switch (type) {
            case DRIVE_FIXED: kind = "Hard disk"; break;
            case DRIVE_REMOVABLE: kind = "Removable"; break;
            case DRIVE_REMOTE: kind = "Network"; break;
            case DRIVE_CDROM: kind = "Optical"; break;
            case DRIVE_RAMDISK: kind = "RAM disk"; break;
        }

        wchar_t label[MAX_PATH + 1]{};
        wchar_t filesystem[MAX_PATH + 1]{};
        ULARGE_INTEGER total{};
        // A disconnected network drive should still be selectable.
        if (type != DRIVE_REMOTE) {
            GetVolumeInformationW(root, label, MAX_PATH + 1, nullptr, nullptr, nullptr,
                                  filesystem, MAX_PATH + 1);
            GetDiskFreeSpaceExW(root, nullptr, &total, nullptr);
        }
        std::string row = CompareStringOrdinal(driveName.c_str(), -1, currentDrive.c_str(), -1, TRUE)
            == CSTR_EQUAL ? "*" : " ";
        row += driveName.u8string() + "  " + kind;
        row.resize(16, ' ');
        auto fsName = fs::path(filesystem).u8string();
        fsName.resize(8, ' ');
        row += fsName;
        auto volume = displayText(fs::path(label).u8string());
        volume.resize(TText::scroll(volume, 17, False));
        row += volume;
        if (total.QuadPart) {
            row.append(17 - strwidth(volume), ' ');
            constexpr uint64_t gibibyte = uint64_t{1} << 30;
            row += total.QuadPart >= gibibyte ? std::to_string(total.QuadPart / gibibyte) + "G" :
                std::to_string(total.QuadPart / (uint64_t{1} << 20)) + "M";
        }
        drives.push_back({root, std::move(row)});
    }
    return drives;
}

class DriveList : public TListViewer {
public:
    DriveList(TRect bounds, TScrollBar *scroll, const std::vector<LocalDrive> &drives) :
        TListViewer(bounds, 1, nullptr, scroll), drives(drives)
    {
        setRange(static_cast<short>(drives.size()));
    }

    void getText(char *dest, short item, short maxLen) override
    {
        const auto &text = drives.at(item).description;
        size_t length = std::min(text.size(), static_cast<size_t>(maxLen));
        while (length < text.size() && length && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
            --length;
        text.copy(dest, length);
        dest[length] = '\0';
    }

private:
    const std::vector<LocalDrive> &drives;
};

class ChangeDriveDialog : public TDialog {
public:
    ChangeDriveDialog(TRect bounds, const std::vector<LocalDrive> &drives) :
        TWindowInit(initFrame), TDialog(bounds, "Change Drive")
    {
        auto *scroll = new TScrollBar(TRect(size.x - 2, 1, size.x - 1, size.y - 1));
        insert(scroll);
        list = new DriveList(TRect(1, 1, size.x - 2, size.y - 1), scroll, drives);
        insert(list);
        for (size_t i = 0; i < drives.size(); ++i)
            if (drives[i].description.front() == '*')
                list->focusItem(static_cast<short>(i));
        list->select();
    }

    int selection() const { return list->focused; }

    void handleEvent(TEvent &event) override
    {
        if ((event.what == evKeyDown && event.keyDown.keyCode == kbEnter) ||
            (event.what == evBroadcast && event.message.command == cmListItemSelected &&
             event.message.infoPtr == list)) {
            endModal(cmOK);
            clearEvent(event);
            return;
        }
        TDialog::handleEvent(event);
    }

private:
    DriveList *list;
};
#endif

struct SftpDeleter {
    void operator()(sftp_session value) const { sftp_free(value); }
};
using Sftp = std::unique_ptr<sftp_session_struct, SftpDeleter>;

struct RemoteFileDeleter {
    void operator()(sftp_file value) const { sftp_close(value); }
};
using RemoteFile = std::unique_ptr<sftp_file_struct, RemoteFileDeleter>;

struct ExecChannelDeleter {
    void operator()(ssh_channel channel) const { ssh_channel_free(channel); }
};
using ExecChannel = std::unique_ptr<ssh_channel_struct, ExecChannelDeleter>;

std::string shellArgument(std::string_view value)
{
    std::string quoted = "'";
    for (const char ch : value) {
        if (ch == '\0')
            throw std::runtime_error("A remote path contains a null byte.");
        if (ch == '\'')
            quoted += "'\\''";
        else
            quoted += ch;
    }
    quoted += '\'';
    return quoted;
}

ExecChannel startExec(ssh_session session, const std::string &command)
{
    ExecChannel channel(ssh_channel_new(session));
    const auto request = "exec 2>/dev/null; " + command;
    if (!channel || ssh_channel_open_session(channel.get()) != SSH_OK ||
        ssh_channel_request_exec(channel.get(), request.c_str()) != SSH_OK)
        sshFailure(session, "Could not run a remote file command");
    return channel;
}

void finishExec(ssh_channel channel, const char *description)
{
    if (ssh_channel_get_exit_status(channel) != 0)
        throw std::runtime_error(std::string(description) + " failed on the remote server.");
}

std::string remoteCommand(ssh_session session, const std::string &command, const char *description,
                          size_t maximum = 16 * 1024 * 1024)
{
    auto channel = startExec(session, command);
    ssh_channel_send_eof(channel.get());
    std::string result;
    char buffer[8192];
    while (true) {
        const int count = ssh_channel_read_timeout(channel.get(), buffer, sizeof(buffer), 0, 8000);
        if (count < 0 || (count == 0 && !ssh_channel_is_eof(channel.get())))
            sshFailure(session, description);
        if (!count)
            break;
        if (result.size() + count > maximum)
            throw std::runtime_error(std::string(description) + " returned too much data.");
        result.append(buffer, count);
    }
    finishExec(channel.get(), description);
    return result;
}

void writeChannel(ssh_channel channel, const char *data, size_t count)
{
    while (count != 0) {
        const int sent = ssh_channel_write(channel, data, static_cast<uint32_t>(count));
        if (sent <= 0)
            throw std::runtime_error("The remote file command stopped accepting data.");
        count -= sent;
        data += sent;
    }
}

char readChannelByte(ssh_channel channel)
{
    char byte = 0;
    if (ssh_channel_read_timeout(channel, &byte, 1, 0, 8000) != 1)
        throw std::runtime_error("The remote file command stopped responding.");
    return byte;
}

std::string readChannelLine(ssh_channel channel)
{
    std::string line;
    for (size_t i = 0; i < 8192; ++i) {
        const char byte = readChannelByte(channel);
        if (byte == '\n')
            return line;
        line += byte;
    }
    throw std::runtime_error("The remote file command sent a line that is too long.");
}

// Each Shell Link request has its own channel. Shell Link directives are comments
// to the remote shell, whose fallback commands return the numbered FISH replies.
std::string fishCommand(std::string_view verb, const std::string &body)
{
    return "#" + std::string(verb) + "\n" + body +
        "\nstatus=$?; if test \"$status\" -eq 0; then printf '### 200\\n'; "
        "else printf '### 500\\n'; fi; exit \"$status\"";
}

void fishReply(ssh_channel channel, std::string_view expected)
{
    const auto reply = readChannelLine(channel);
    if (reply != expected)
        throw std::runtime_error("Shell Link returned an unexpected reply: " + displayText(reply));
}

void finishFishTransfer(ssh_channel channel, const char *description)
{
    fishReply(channel, "### 200");
    char extra = 0;
    if (ssh_channel_read_timeout(channel, &extra, 1, 0, 8000) != 0 ||
        !ssh_channel_is_eof(channel))
        throw std::runtime_error(std::string(description) + " did not end after its completion reply.");
    finishExec(channel, description);
}

uint64_t fishReceiveHeader(ssh_channel channel)
{
    const auto header = readChannelLine(channel);
    uint64_t size = 0;
    const auto *end = header.data() + header.size();
    const auto parsed = std::from_chars(header.data(), end, size);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error("Shell Link did not return a valid file size.");
    fishReply(channel, "### 100");
    return size;
}

void scpAck(ssh_channel channel)
{
    const auto status = readChannelByte(channel);
    if (status == '\0')
        return;
    if (status == '\1' || status == '\2')
        throw std::runtime_error("Remote SCP: " + displayText(readChannelLine(channel)));
    throw std::runtime_error("The remote SCP command returned an invalid response.");
}

uint64_t scpReceiveHeader(ssh_channel channel, const std::string &remote)
{
    writeChannel(channel, "", 1);
    const char command = readChannelByte(channel);
    if (command == '\1' || command == '\2')
        throw std::runtime_error("Remote SCP: " + displayText(readChannelLine(channel)));
    if (command != 'C')
        throw std::runtime_error("The SCP server did not send a regular file.");
    const auto header = readChannelLine(channel);
    const auto nameStart = header.find(' ', 5);
    if (header.size() < 7 || header[4] != ' ' || nameStart == header.npos ||
        header.substr(nameStart + 1) != remote.substr(remote.find_last_of('/') + 1))
        throw std::runtime_error("The SCP server sent an unexpected filename or header.");
    uint64_t size = 0;
    const auto *end = header.data() + nameStart;
    const auto parsed = std::from_chars(header.data() + 5, end, size);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error("The SCP server sent an invalid file size.");
    writeChannel(channel, "", 1);
    return size;
}

std::string joinRemote(const std::string &dir, const std::string &name)
{
    return dir == "/" ? dir + name : dir + "/" + name;
}

enum class FileSort { name, size, modified };

void sortEntries(std::vector<Entry> &entries, FileSort column, bool descending)
{
    std::sort(entries.begin(), entries.end(), [column, descending](const Entry &a, const Entry &b) {
        if (a.name == ".." || b.name == "..")
            return a.name == ".." && b.name != "..";
        if (a.directory != b.directory)
            return a.directory;
        const auto compare = [descending](const auto &left, const auto &right) {
            if (!left || !right)
                return left.has_value();
            return descending ? *left > *right : *left < *right;
        };
        if (column == FileSort::size && a.bytes != b.bytes)
            return compare(a.bytes, b.bytes);
        if (column == FileSort::modified && a.modified != b.modified)
            return compare(a.modified, b.modified);
        return a.name < b.name;
    });
}

constexpr TColorRGB panelBlue(0x0037DA);
constexpr TColorRGB selectionBlue(0x3A96DD);
constexpr TColorRGB selectionText(0x000000);
constexpr TColorRGB panelWhite(0xF2F2F2);
constexpr TColorRGB panelYellow(0xFFFF00);
constexpr TColorAttr panelTitle(panelWhite, panelBlue);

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

#ifdef _WIN32
    const Entry *focusEntryAt(TPoint where)
    {
        if (!mouseInView(where))
            return nullptr;
        const int row = topItem + makeLocal(where).y;
        if (row >= range || entries[row].name == "..")
            return nullptr;
        select();
        focusItem(row);
        drawView();
        return &entries[row];
    }
#endif

    void handleEvent(TEvent &event) override
    {
        if (event.what == evKeyDown &&
            (event.keyDown.keyCode == kbHome || event.keyDown.keyCode == kbEnd)) {
            if (range) {
                focusItem(event.keyDown.keyCode == kbHome ? 0 : range - 1);
                drawView();
            }
            clearEvent(event);
            return;
        }
        TListViewer::handleEvent(event);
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
            const auto background = isCurrent ? selectionBlue : panelBlue;
            const TColorAttr color(isCurrent ? selectionText : panelWhite, background);
            line.moveChar(0, ' ', color, size.x);
            if (item < range) {
                const auto &entry = entries[item];
                const auto name = displayText(entry.directory ? "/" + entry.name : entry.name);
                const TColorAttr nameColor(isCurrent ? selectionText : isMarked ? panelYellow : panelWhite,
                                           background);
                line.moveStr(1, name, nameColor, std::max(0, columns.sizeStart - 2));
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
        line.moveStr(offset + 1, "Name", panelTitle, std::max(0, columns.sizeStart - 2));
        if (columns.sizeStart > 0) {
            line.moveStr(offset + columns.sizeStart + columns.sizeWidth - 4, "Size", panelTitle);
            line.moveStr(offset + columns.dateStart, "Modified", panelTitle, columns.dateWidth);
            const char *arrow = descending ? "▼" : "▲";
            if (sortColumn == FileSort::size)
                line.moveStr(offset + columns.sizeStart, arrow, panelTitle, 1);
            else if (sortColumn == FileSort::modified)
                line.moveStr(offset + columns.dateStart + 9, arrow, panelTitle, 1);
        }
    }

    bool sortAt(int column)
    {
        const FileColumns columns(size.x);
        if (columns.sizeStart <= 0 || column < columns.sizeStart || column >= size.x)
            return false;
        const auto requested = column < columns.dateStart ? FileSort::size : FileSort::modified;
        descending = sortColumn == requested && !descending;
        sortColumn = requested;
        const auto name = selected() ? selected()->name : std::string{};
        sortEntries(entries, sortColumn, descending);
        focusByName(name);
        drawView();
        return true;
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

    std::string selectionSummary() const
    {
        if (marked.empty())
            return {};
        size_t files = 0, directories = 0;
        uintmax_t bytes = 0;
        bool unknownSize = false;
        for (const auto &entry : entries) {
            if (!marked.count(entry.name))
                continue;
            if (entry.directory) {
                ++directories;
            } else {
                ++files;
                if (entry.bytes)
                    bytes += *entry.bytes;
                else
                    unknownSize = true;
            }
        }

        std::string summary = "Selected ";
        if (files) {
            constexpr const char *units[]{"B", "KB", "MB", "GB", "TB"};
            size_t unit = 0;
            double amount = static_cast<double>(bytes);
            while (amount >= 1024 && unit + 1 < std::size(units)) {
                amount /= 1024;
                ++unit;
            }
            char size[48]{};
            std::snprintf(size, sizeof(size), unit ? "%.1f %s" : "%.0f %s", amount, units[unit]);
            summary += std::to_string(files) + (files == 1 ? " file (" : " files (");
            summary += unknownSize ? "known size " : "total size ";
            summary += std::string(size) + ")";
        }
        if (directories) {
            if (files)
                summary += " and ";
            summary += std::to_string(directories) + (directories == 1 ? " directory" : " directories");
        }
        return summary;
    }

    void display(std::vector<Entry> data, std::string_view focusName = {}, bool preserveMarks = false)
    {
        sortEntries(data, sortColumn, descending);
        if (data.size() > static_cast<size_t>(std::numeric_limits<short>::max()))
            data.resize(std::numeric_limits<short>::max());
        entries = std::move(data);
        if (preserveMarks) {
            std::set<std::string> remaining;
            for (const auto &entry : entries)
                if (marked.count(entry.name))
                    remaining.insert(entry.name);
            marked.swap(remaining);
        } else {
            marked.clear();
        }
        setRange(static_cast<short>(entries.size()));
        focusByName(focusName);
        drawView();
    }

    const Entry *selected() const
    {
        return focused >= 0 && static_cast<size_t>(focused) < entries.size() ?
            &entries[focused] : nullptr;
    }

private:
    void focusByName(std::string_view name)
    {
        if (!range)
            return;
        const auto item = std::find_if(entries.begin(), entries.end(), [name](const Entry &entry) {
            return entry.name == name;
        });
        focusItem(item == entries.end() ? 0 : static_cast<short>(item - entries.begin()));
    }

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
    FileSort sortColumn = FileSort::name;
    bool descending = false;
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

} // namespace

void showTextViewer(const std::string &title, const std::string &text, size_t limit)
{
    auto bounds = TProgram::deskTop->getExtent();
    auto window = std::make_unique<BlueWindow>(bounds, title);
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

namespace {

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

struct PartialFile {
    fs::path local;
    std::string remote;
    std::string remoteDirectory;
};

struct TransferProgress {
    using Clock = std::chrono::steady_clock;
    std::atomic<int> percent{0};
    std::atomic<int64_t> deadlineMs{0};

    void startFile(std::string name)
    {
        std::lock_guard<std::mutex> lock(fileMutex);
        filename = std::move(name);
        percent = 0;
        deadlineMs = 0;
    }

    std::string currentFile() const
    {
        std::lock_guard<std::mutex> lock(fileMutex);
        return filename;
    }

private:
    mutable std::mutex fileMutex;
    std::string filename;
};

enum class UploadStatus { queued, uploading, completed, failed, cancelled, skipped };

struct UploadRow {
    std::string local;
    std::string remote;
    std::string mode;
    std::optional<uintmax_t> size;
    UploadStatus status = UploadStatus::queued;
    uintmax_t transferred = 0;
    uintmax_t speed = 0;
    int64_t deadlineMs = 0;
    TransferProgress::Clock::time_point started;
    TransferProgress::Clock::time_point finished;
    std::string message;
};

std::mutex uploadQueueLock;
std::vector<std::shared_ptr<UploadRow>> uploadQueue;

std::string queueSize(uintmax_t bytes)
{
    constexpr char units[] = "BKMGT";
    size_t unit = 0;
    while (bytes >= 1024 && unit < sizeof(units) - 2) {
        bytes /= 1024;
        ++unit;
    }
    return std::to_string(bytes) + units[unit];
}

std::string queueTime(int64_t seconds)
{
    return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s";
}

std::string uploadLine(const UploadRow *row, int width)
{
    const auto now = TransferProgress::Clock::now();
    const int pathWidth = std::max(8, (width - 59) / 2);
    std::string result;
    const auto add = [&result](std::string value, int columns) {
        value.resize(TText::scroll(value, columns - 1, False));
        result += value;
        result.append(std::max(0, columns - strwidth(value)), ' ');
    };
    if (!row) {
        add("Status", 11);
        add("Local path", pathWidth);
        add("Remote path", pathWidth);
        add("Mode", 6);
        add("Size", 7);
        add("Sent", 7);
        add("Speed", 8);
        add("Elapsed", 9);
        add("Left", 9);
        return result;
    }
    constexpr const char *statuses[]{"Queued", "Uploading", "Completed", "Failed", "Cancelled", "Skipped"};
    add(statuses[static_cast<size_t>(row->status)], 11);
    add(displayText(row->local), pathWidth);
    add(displayText(row->remote), pathWidth);
    add(row->mode, 6);
    add(row->size ? queueSize(*row->size) : "-", 7);
    add(queueSize(row->transferred), 7);
    add(row->speed && row->status == UploadStatus::uploading ? queueSize(row->speed) + "/s" : "-", 8);
    const auto end = row->finished == TransferProgress::Clock::time_point{} ? now : row->finished;
    add(row->started == TransferProgress::Clock::time_point{} ? "-" :
        queueTime(std::chrono::duration_cast<std::chrono::seconds>(end - row->started).count()), 9);
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    add(row->deadlineMs && row->status == UploadStatus::uploading ?
        queueTime(std::max<int64_t>(1, (row->deadlineMs - nowMs + 999) / 1000)) : "-", 9);
    return result;
}

class UploadQueueList : public TListViewer {
public:
    UploadQueueList(TRect bounds, TScrollBar *scroll) :
        TListViewer(bounds, 1, nullptr, scroll)
    {
        growMode = gfGrowHiX | gfGrowHiY;
    }

    void refresh()
    {
        {
            std::lock_guard<std::mutex> lock(uploadQueueLock);
            rows.clear();
            for (const auto &row : uploadQueue)
                rows.push_back(*row);
        }
        const auto count = static_cast<short>(std::min<size_t>(rows.size(), std::numeric_limits<short>::max()));
        if (range != count)
            setRange(count);
        drawView();
    }

    void getText(char *dest, short item, short maxLen) override
    {
        const auto line = uploadLine(&rows.at(item), size.x);
        const auto bytes = std::min<size_t>(line.size(), maxLen);
        size_t length = bytes;
        while (length < line.size() && length && (static_cast<unsigned char>(line[length]) & 0xC0) == 0x80)
            --length;
        line.copy(dest, length);
        dest[length] = '\0';
    }

    const UploadRow *selected() const
    {
        return focused >= 0 && focused < range ? &rows[focused] : nullptr;
    }

private:
    std::vector<UploadRow> rows;
};

class UploadQueueText : public TView {
public:
    UploadQueueText(TRect bounds, const UploadQueueList &list, bool header) :
        TView(bounds), list(list), header(header)
    {
        growMode = header ? gfGrowHiX : gfGrowHiX | gfGrowLoY | gfGrowHiY;
    }

    void draw() override
    {
        const auto *selected = list.selected();
        if (header) {
            drawLine(0, uploadLine(nullptr, size.x));
        } else {
            drawLine(0, selected ? "Local: " + displayText(selected->local) : "No uploads");
            drawLine(1, selected ? "Remote: " + displayText(selected->remote) : "");
            drawLine(2, selected && !selected->message.empty() ? displayText(selected->message) : "");
        }
    }

private:
    const UploadQueueList &list;
    bool header;

    void drawLine(int y, const std::string &text)
    {
        TDrawBuffer line;
        const auto color = getColor(1);
        line.moveChar(0, ' ', color, size.x);
        if (size.x > 1)
            line.moveStr(1, text, color, size.x - 1);
        writeLine(0, y, size.x, 1, line);
    }
};

constexpr ushort uploadQueueContext = 160;

class UploadQueueWindow : public BlueWindow {
public:
    explicit UploadQueueWindow(TRect bounds) :
        TWindowInit(initFrame), BlueWindow(bounds, "Upload queue")
    {
        helpCtx = uploadQueueContext;
        eventMask |= evBroadcast;
        auto *bar = new TScrollBar(TRect(size.x - 2, 2, size.x - 1, size.y - 4));
        bar->growMode = gfGrowLoX | gfGrowHiX | gfGrowHiY;
        insert(bar);
        list = new UploadQueueList(TRect(1, 2, size.x - 2, size.y - 4), bar);
        insert(list);
        insert(new UploadQueueText(TRect(1, 1, size.x - 2, 2), *list, true));
        details = new UploadQueueText(TRect(1, size.y - 4, size.x - 1, size.y - 1), *list, false);
        insert(details);
        list->select();
        list->refresh();
    }

    void sizeLimits(TPoint &minimum, TPoint &maximum) override
    {
        BlueWindow::sizeLimits(minimum, maximum);
        minimum.y = std::min<int>(7, maximum.y);
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evBroadcast && event.message.command == cmTimerExpired) {
            const auto now = TransferProgress::Clock::now();
            if (now >= nextRefresh) {
                nextRefresh = now + std::chrono::milliseconds(250);
                list->refresh();
                details->drawView();
            }
            return;
        }
        BlueWindow::handleEvent(event);
    }

private:
    UploadQueueList *list;
    UploadQueueText *details;
    TransferProgress::Clock::time_point nextRefresh;
};

class RemoteFiles {
public:
    RemoteFiles(ssh_session ssh, FileTransferMode mode, TransferProgress *progress = nullptr,
                PartialFile *partial = nullptr, const std::atomic<bool> *cancel = nullptr) :
        ssh(ssh), mode(mode), progress(progress), partial(partial), cancel(cancel)
    {
        if (!usesShell()) {
            sftp.reset(sftp_new(ssh));
            if (!sftp || sftp_init(sftp.get()) != SSH_OK)
                sshFailure(ssh, "Could not initialize SFTP");
        }
    }

    ssh_session session() const { return ssh; }
    bool usesShell() const { return mode != FileTransferMode::sftp; }

    std::string shellFileCommand(std::string_view verb, const std::string &body,
                                 const char *description, size_t maximum = 16 * 1024 * 1024) const
    {
        if (mode == FileTransferMode::scp)
            return remoteCommand(session(), body, description, maximum);
        constexpr std::string_view complete = "### 200\n";
        auto result = remoteCommand(session(), fishCommand(verb, body), description,
                                    maximum + complete.size());
        if (result.size() < complete.size() ||
            result.compare(result.size() - complete.size(), complete.size(), complete) != 0)
            throw std::runtime_error("Shell Link did not acknowledge the remote file command.");
        result.resize(result.size() - complete.size());
        return result;
    }

    std::vector<Entry> listShellDirectory(const std::string &path) const
    {
        const auto command = "LC_ALL=C; export LC_ALL; cd -P " + shellArgument(path) +
            " && test -r . && test -x . && { "
            "if ls --zero -1A --quoting-style=literal --color=never -- >/dev/null 2>&1; then "
            "ls --zero -1A --quoting-style=literal --color=never --; "
            "else for item in ./* ./.[!.]* ./..?*; do "
            "if { test -e \"$item\" || test -L \"$item\"; } && ls -d -- \"$item\" >/dev/null; then "
            "printf '%s\\0' \"${item#./}\"; fi; done; fi; "
            "} | xargs -0 -r stat --printf='%f\\0%s\\0%Y\\0%n\\0' --";
        const auto data = shellFileCommand("LIST", command, "SSH directory listing");
        size_t position = 0;
        const auto field = [&] {
            const auto end = data.find('\0', position);
            if (end == data.npos)
                throw std::runtime_error("The server returned a partial directory entry.");
            const std::string_view result(data.data() + position, end - position);
            position = end + 1;
            return result;
        };
        const auto number = [](std::string_view text, auto &value, int base = 10) {
            const auto *end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, value, base);
            return result.ec == std::errc{} && result.ptr == end;
        };
        std::vector<Entry> entries;
        if (path != "/")
            entries.push_back({"..", true});
        while (position < data.size()) {
            unsigned bits = 0;
            uintmax_t bytes = 0;
            std::time_t modified = 0;
            const auto modeField = field();
            const auto sizeField = field();
            const auto dateField = field();
            const auto name = field();
            if (name.empty() || name == "." || name == ".." || name.find('/') != name.npos ||
                !number(modeField, bits, 16))
                throw std::runtime_error("The server returned an invalid directory entry.");
            const auto type = bits & 0170000;
            Entry entry{std::string(name), type == 0040000, type == 0100000};
            if (number(sizeField, bytes))
                entry.bytes = bytes;
            if (number(dateField, modified))
                entry.modified = modified;
            entries.push_back(std::move(entry));
        }
        return entries;
    }

    std::vector<Entry> listRemote(const std::string &path) const
    {
        if (usesShell())
            return listShellDirectory(path);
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

    std::string canonicalRemote(const std::string &candidate) const
    {
        if (usesShell()) {
            auto path = shellFileCommand("CWD", "cd -P " + shellArgument(candidate) + " && pwd -P",
                                      "Resolve remote directory");
            if (path.empty() || path.front() != '/' || path.back() != '\n')
                throw std::runtime_error("The server returned an invalid absolute path.");
            path.pop_back();
            return path;
        }
        const std::unique_ptr<char, decltype(&ssh_string_free_char)>
            path(sftp_canonicalize_path(sftp.get(), candidate.c_str()), ssh_string_free_char);
        if (!path)
            sshFailure(session(), "Could not resolve the remote path");
        return path.get();
    }

    void deleteRemoteTree(const std::string &path)
    {
        if (usesShell()) {
            shellFileCommand("DELE", "rm -rf -- " + shellArgument(path), "Delete remote path");
            return;
        }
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

    void sendTree(const fs::path &local, const std::string &remote, bool move)
    {
        checkCancelled();
        const auto status = fs::symlink_status(local);
        if (fs::is_regular_file(status)) {
            if (progress)
                progress->startFile(local.filename().u8string());
            const auto modified = fs::last_write_time(local);
            const auto bytes = fs::file_size(local);
            sendFile(local, remote, bytes);
            if (move) {
                checkCancelled();
                if (!fs::is_regular_file(fs::symlink_status(local)) ||
                    fs::file_size(local) != bytes || fs::last_write_time(local) != modified)
                    throw std::runtime_error("The source changed during transfer. The original was kept.");
                if (!fs::remove(local))
                    throw std::runtime_error("Could not remove the local source.");
            }
            return;
        }
        if (!fs::is_directory(status))
            throw std::runtime_error("Only regular files and directories can be copied.");
        makeRemoteDirectory(remote);
        std::vector<fs::path> children;
        for (const auto &child : fs::directory_iterator(local))
            children.push_back(child.path());
        for (const auto &child : children)
            sendTree(child, joinRemote(remote, child.filename().u8string()), move);
        checkCancelled();
        if (move && !fs::remove(local))
            throw std::runtime_error("Could not remove the local source directory.");
    }

    void receiveTree(const std::string &remote, const fs::path &local, const Entry &entry, bool move)
    {
        checkCancelled();
        if (entry.regular) {
            if (progress)
                progress->startFile(entry.name);
            receiveFile(remote, local, entry.bytes.value_or(0));
            if (move) {
                checkCancelled();
                const auto slash = remote.find_last_of('/');
                const auto parent = slash ? remote.substr(0, slash) : "/";
                const auto entries = listRemote(parent);
                const auto current = std::find_if(entries.begin(), entries.end(), [&](const Entry &item) {
                    return item.name == entry.name;
                });
                if (current == entries.end() || !current->regular ||
                    current->bytes != entry.bytes || current->modified != entry.modified)
                    throw std::runtime_error("The remote source changed during transfer. The original was kept.");
                removeRemoteSource(remote, false);
            }
            return;
        }
        if (!entry.directory)
            throw std::runtime_error("Only regular files and directories can be copied.");
        if (!fs::create_directory(local))
            throw std::runtime_error("The local destination directory already exists.");
        for (const auto &child : listRemote(remote))
            if (child.name != "..")
                receiveTree(joinRemote(remote, child.name), local / localName(child.name), child, move);
        checkCancelled();
        if (move)
            removeRemoteSource(remote, true);
    }

    void removeRemoteSource(const std::string &path, bool directory)
    {
        if (usesShell()) {
            shellFileCommand("DELE", std::string(directory ? "rmdir -- " : "rm -f -- ") + shellArgument(path),
                             "Remove remote source after transfer");
        } else {
            const int result = directory ? sftp_rmdir(sftp.get(), path.c_str()) :
                                           sftp_unlink(sftp.get(), path.c_str());
            if (result != SSH_OK)
                sftpTransferError("Could not remove the source after transfer", path);
        }
    }

    void makeRemoteDirectory(const std::string &path)
    {
        if (usesShell()) {
            shellFileCommand("MKD", "mkdir -- " + shellArgument(path), "Create remote directory");
        } else if (sftp_mkdir(sftp.get(), path.c_str(), 0755) != SSH_OK) {
            sshFailure(session(), "Could not create remote directory");
        }
    }

    bool isRemoteDirectory(const std::string &path)
    {
        if (usesShell())
            return shellFileCommand("STAT", "if test -d " + shellArgument(path) + "; then printf y; fi",
                                 "Inspect remote path", 1) == "y";

        const std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>
            info(sftp_stat(sftp.get(), path.c_str()), sftp_attributes_free);
        return info && info->type == SSH_FILEXFER_TYPE_DIRECTORY;
    }

    void moveRemoteItem(const std::string &from, const std::string &to)
    {
        if (usesShell()) {
            const auto source = shellArgument(from);
            shellFileCommand("RENAME", "mv -nT -- " + source + " " + shellArgument(to) +
                          " && test ! -e " + source + " && test ! -L " + source, "Move remote item");
        } else if (sftp_rename(sftp.get(), from.c_str(), to.c_str()) != SSH_OK) {
            sshFailure(session(), "Could not move remote item");
        }
    }

    void sendShellFile(const std::string &remote, std::ifstream &input, uintmax_t bytes)
    {
        const auto pattern = remote.substr(0, remote.find_last_of('/') + 1) + ".sshtv-upload.XXXXXXXX";
        auto temp = remoteCommand(session(), "mktemp -d -- " + shellArgument(pattern),
                                  "Create remote staging directory");
        if (temp.empty() || temp.back() != '\n')
            throw std::runtime_error("The server returned an invalid staging directory.");
        temp.pop_back();
        const auto prefix = pattern.substr(0, pattern.size() - 8);
        if (temp.size() != prefix.size() + 8 || temp.compare(0, prefix.size(), prefix) != 0 ||
            temp.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789",
                                   prefix.size()) != temp.npos)
            throw std::runtime_error("The server returned an invalid staging directory.");

        const auto staging = joinRemote(temp, "payload");
        const auto payload = shellArgument(staging);
        const auto cleanup = "rm -f -- " + payload + "; rmdir -- " + shellArgument(temp);
        try {
            {
                const bool fish = mode == FileTransferMode::fish;
                const auto header = "C0644 " + std::to_string(bytes) + " payload\n";
                auto channel = startExec(session(), fish ?
                    fishCommand("STOR", "umask 022; printf '### 001\\n'; cat > " + payload +
                                " && test \"$(stat -c %s -- " + payload + ")\" = " + std::to_string(bytes)) :
                    "scp -t -- " + shellArgument(temp));
                if (fish) {
                    fishReply(channel.get(), "### 001");
                } else {
                    scpAck(channel.get());
                    writeChannel(channel.get(), header.data(), header.size());
                    scpAck(channel.get());
                }
                partial->remote = staging;
                partial->remoteDirectory = temp;
                beginProgress(0, bytes);
                char buffer[32768];
                for (uintmax_t remaining = bytes; remaining;) {
                    const auto size = std::min<uintmax_t>(remaining, sizeof(buffer));
                    if (!input.read(buffer, static_cast<std::streamsize>(size)))
                        throw std::runtime_error("Could not read the entire local source file.");
                    writeChannel(channel.get(), buffer, static_cast<size_t>(size));
                    remaining -= size;
                    report(bytes - remaining, bytes);
                }
                if (!fish) {
                    writeChannel(channel.get(), "", 1);
                    scpAck(channel.get());
                }
                if (ssh_channel_send_eof(channel.get()) != SSH_OK)
                    sshFailure(session(), "Could not finish sending the remote file");
                if (fish)
                    finishFishTransfer(channel.get(), "Shell Link upload");
                else
                    finishExec(channel.get(), "SCP upload");
            }
            checkCancelled();
            remoteCommand(session(), "ln -T -- " + payload + " " + shellArgument(remote),
                          "Publish remote file");
        } catch (...) {
            if (partial->remote.empty()) {
                try { remoteCommand(session(), cleanup, "Remove remote staging directory"); }
                catch (const std::exception &) {}
            }
            throw;
        }
        partial->remote.clear();
        partial->remoteDirectory.clear();
        try { remoteCommand(session(), cleanup, "Remove remote staging directory"); }
        catch (const std::exception &) {}
    }

    void verifyPrefix(std::istream &local, sftp_file remote, uintmax_t bytes,
                      const std::string &path) const
    {
        char localBuffer[16384], remoteBuffer[16384];
        while (bytes) {
            checkCancelled();
            const auto count = std::min<uintmax_t>(bytes, sizeof(localBuffer));
            if (!local.read(localBuffer, static_cast<std::streamsize>(count)))
                throw std::runtime_error("Could not read the local file while checking the partial transfer.");
            size_t offset = 0;
            while (offset < count) {
                const auto read = sftp_read(remote, remoteBuffer + offset, count - offset);
                if (read <= 0)
                    sftpTransferError("Could not verify the partial transfer", path);
                offset += read;
            }
            if (std::memcmp(localBuffer, remoteBuffer, count) != 0)
                throw std::runtime_error("The partial file does not match the source. It was kept unchanged.");
            bytes -= count;
        }
    }

    void sendFile(const fs::path &path, const std::string &remote, uintmax_t bytes)
    {
        beginProgress(0, bytes);
        std::ifstream in(path, std::ios::binary);
        if (!in)
            throw std::runtime_error("Could not open the local source file.");
        if (usesShell()) {
            sendShellFile(remote, in, bytes);
            return;
        }

        const std::string staging = remote + ".bitwise-sshtv-part";
        using Attributes = std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>;
        const Attributes existing(sftp_lstat(sftp.get(), remote.c_str()), sftp_attributes_free);
        if (existing)
            throw std::runtime_error("The remote destination already exists: " + displayText(remote));
        if (sftp_get_error(sftp.get()) != SSH_FX_NO_SUCH_FILE)
            sftpTransferError("Could not check the remote destination", remote);
        const Attributes saved(sftp_lstat(sftp.get(), staging.c_str()), sftp_attributes_free);
        uintmax_t sent = 0;
        RemoteFile out;
        if (saved) {
            if (saved->type != SSH_FILEXFER_TYPE_REGULAR || !(saved->flags & SSH_FILEXFER_ATTR_SIZE) ||
                saved->size > bytes)
                throw std::runtime_error("The remote partial file cannot be resumed: " + displayText(staging));
            sent = saved->size;
            {
                const RemoteFile prefix(sftp_open(sftp.get(), staging.c_str(), O_RDONLY, 0));
                if (!prefix)
                    sftpTransferError("Could not open remote partial file for verification", staging);
                verifyPrefix(in, prefix.get(), sent, staging);
            }
            out.reset(sftp_open(sftp.get(), staging.c_str(), O_WRONLY, 0));
        } else {
            if (sftp_get_error(sftp.get()) != SSH_FX_NO_SUCH_FILE)
                sftpTransferError("Could not check the remote partial file", staging);
            out.reset(sftp_open(sftp.get(), staging.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644));
        }
        if (!out)
            sftpTransferError("Could not open the remote partial file", staging);
        partial->remote = staging;
        if (sftp_seek64(out.get(), sent) != SSH_OK)
            sftpTransferError("Could not seek to the end of the remote partial file", staging);

        beginProgress(sent, bytes);
        char buffer[16384];
        while (sent < bytes) {
            const auto count = std::min<uintmax_t>(bytes - sent, sizeof(buffer));
            if (!in.read(buffer, static_cast<std::streamsize>(count)))
                throw std::runtime_error("The local source became shorter during upload.");
            size_t offset = 0;
            while (offset < count) {
                const auto written = sftp_write(out.get(), buffer + offset, count - offset);
                if (written <= 0)
                    sftpTransferError("Could not write remote file", remote);
                offset += static_cast<size_t>(written);
                sent += written;
                report(sent, bytes);
            }
        }
        if (in.peek() != std::char_traits<char>::eof() || in.bad())
            throw std::runtime_error("The local source changed during upload.");
        if (sftp_close(out.release()) != SSH_OK)
            sftpTransferError("Could not close the remote file", remote);
        checkCancelled();
        if (sftp_rename(sftp.get(), staging.c_str(), remote.c_str()) != SSH_OK)
            sftpTransferError("Could not publish the remote file", remote);
        partial->remote.clear();
    }

    void receiveSftpFile(const std::string &remote, const fs::path &destination)
    {
        const RemoteFile input(sftp_open(sftp.get(), remote.c_str(), O_RDONLY, 0));
        if (!input)
            sftpTransferError("Could not open the remote file", remote);
        const std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>
            info(sftp_fstat(input.get()), sftp_attributes_free);
        if (!info || !(info->flags & SSH_FILEXFER_ATTR_SIZE))
            sftpTransferError("Could not determine the remote file size", remote);

        auto staging = destination;
        staging += ".bitwise-sshtv-part";
        std::error_code statusError;
        const auto state = fs::symlink_status(staging, statusError);
        if (statusError && statusError != std::errc::no_such_file_or_directory)
            throw fs::filesystem_error("Could not check the local partial file", staging, statusError);
        uintmax_t received = 0;
        if (fs::exists(state)) {
            if (!fs::is_regular_file(state) || (received = fs::file_size(staging)) > info->size)
                throw std::runtime_error("The local partial file cannot be resumed.");
            std::ifstream prefix(staging, std::ios::binary);
            if (!prefix)
                throw std::runtime_error("Could not open the local partial file for verification.");
            verifyPrefix(prefix, input.get(), received, remote);
        }
        std::ofstream output(staging, std::ios::binary | std::ios::app);
        if (!output)
            throw std::runtime_error("Could not open the local partial file.");
        partial->local = staging;

        beginProgress(received, info->size);
        char buffer[16384];
        while (true) {
            const auto count = sftp_read(input.get(), buffer, sizeof(buffer));
            if (count < 0)
                sftpTransferError("Could not read the remote file", remote);
            if (!count)
                break;
            if (!output.write(buffer, count))
                throw std::runtime_error("Could not write the local partial file.");
            received += count;
            report(received, info->size);
        }
        output.close();
        if (!output)
            throw std::runtime_error("Could not close the local partial file.");
        if (received != info->size)
            throw std::runtime_error("The remote file size changed during download.");
        checkCancelled();
        publishDownload(staging, destination);
        partial->local.clear();
        fs::remove(staging);
    }

    static void publishDownload(const fs::path &temporary, const fs::path &destination)
    {
        std::error_code linkError;
        fs::create_hard_link(temporary, destination, linkError);
        if (linkError == std::errc::operation_not_supported) {
            if (!fs::copy_file(temporary, destination, fs::copy_options::none))
                throw std::runtime_error("Could not finish the local download.");
        } else if (linkError) {
            throw fs::filesystem_error("Could not finish the local download", destination, linkError);
        }
    }

    void receiveFile(const std::string &remote, const fs::path &destination, uintmax_t expectedBytes)
    {
        if (fs::exists(destination))
            throw std::runtime_error("The local destination already exists.");
        if (!usesShell()) {
            receiveSftpFile(remote, destination);
            return;
        }
        ExecChannel channel;
        uint64_t remaining = 0;
        if (mode == FileTransferMode::fish) {
            const auto path = shellArgument(remote);
            channel = startExec(session(), fishCommand("RETR",
                "test -f " + path + " && stat -L -c %s -- " + path +
                " && printf '### 100\\n' && cat -- " + path));
            if (ssh_channel_send_eof(channel.get()) != SSH_OK)
                sshFailure(session(), "Could not start receiving the remote file");
            remaining = fishReceiveHeader(channel.get());
        } else {
            if (remote.substr(remote.find_last_of('/') + 1).find_first_of("\r\n") != remote.npos)
                throw std::runtime_error("Legacy SCP cannot download a filename containing a line break.");
            channel = startExec(session(), "scp -f -- " + shellArgument(remote));
            remaining = scpReceiveHeader(channel.get(), remote);
        }
        expectedBytes = remaining;
        beginProgress(0, expectedBytes);
        uintmax_t received = 0;
        auto tempDir = destination.parent_path() / ".sshtv-transfer";
        for (unsigned suffix = 1; !fs::create_directory(tempDir); ++suffix)
            tempDir = destination.parent_path() / (".sshtv-transfer-" + std::to_string(suffix));

        const auto temp = tempDir / "download";
        partial->local = temp;
        try {
            std::ofstream out(temp, std::ios::binary);
            if (!out)
                throw std::runtime_error("Could not create the local download.");
            char buffer[32768];
            while (true) {
                if (remaining == 0)
                    break;
                const auto count = ssh_channel_read_timeout(channel.get(), buffer,
                        static_cast<uint32_t>(std::min<uint64_t>(remaining, sizeof(buffer))), 0, 8000);
                if (count <= 0)
                    sshFailure(session(), "Could not read the remote file");
                remaining -= count;
                if (!out.write(buffer, count))
                    throw std::runtime_error("Could not write the local download.");
                received += count;
                report(received, expectedBytes);
            }
            if (mode == FileTransferMode::fish) {
                finishFishTransfer(channel.get(), "Shell Link download");
            } else if (channel) {
                scpAck(channel.get());
                writeChannel(channel.get(), "", 1);
                ssh_channel_send_eof(channel.get());
                finishExec(channel.get(), "SCP download");
            }
            out.close();
            if (!out)
                throw std::runtime_error("Could not close the local download.");
            checkCancelled();
            publishDownload(temp, destination);
        } catch (...) {
            if (!fs::exists(temp)) {
                partial->local.clear();
                std::error_code ignored;
                fs::remove(tempDir, ignored);
            }
            throw;
        }
        partial->local.clear();
        std::error_code ignored;
        fs::remove(temp, ignored);
        fs::remove(tempDir, ignored);
    }

    sftp_session sftpHandle() const { return sftp.get(); }

    void trackUpload(UploadRow *row)
    {
        uploadRow = row;
        lastReportedBytes = 0;
    }

private:
    ssh_session ssh;
    FileTransferMode mode;
    TransferProgress *progress;
    TransferProgress::Clock::time_point progressStart;
    TransferProgress::Clock::time_point nextEstimate;
    uintmax_t initialBytes = 0;
    uintmax_t lastReportedBytes = 0;
    UploadRow *uploadRow = nullptr;
    PartialFile *partial;
    const std::atomic<bool> *cancel;
    Sftp sftp;

    void checkCancelled() const
    {
        if (cancel && cancel->load())
            throw std::runtime_error("File transfer cancelled.");
    }

    void beginProgress(uintmax_t bytes, uintmax_t total)
    {
        progressStart = nextEstimate = TransferProgress::Clock::now();
        initialBytes = bytes;
        lastReportedBytes = bytes;
        if (progress)
            progress->deadlineMs = 0;
        report(bytes, total);
    }

    void report(uintmax_t bytes, uintmax_t total)
    {
        checkCancelled();
        if (!progress)
            return;
        progress->percent = total ? static_cast<int>(100.0 * std::min(bytes, total) / total) : 0;
        const auto now = TransferProgress::Clock::now();
        const bool sampleDue = bytes > initialBytes && now >= nextEstimate;
        if (bytes >= total) {
            progress->deadlineMs = 0;
        } else if (sampleDue) {
            nextEstimate = now + std::chrono::milliseconds(250);
            using Milliseconds = std::chrono::duration<double, std::milli>;
            const auto spent = Milliseconds(now - progressStart).count();
            const auto remaining = spent * (total - bytes) / (bytes - initialBytes);
            const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()).count();
            progress->deadlineMs = nowMs + static_cast<int64_t>(
                std::min(remaining, Milliseconds(std::chrono::hours(24 * 365)).count()));
        }
        if (uploadRow && (bytes >= total || sampleDue)) {
            std::lock_guard<std::mutex> lock(uploadQueueLock);
            uploadRow->transferred += bytes - lastReportedBytes;
            lastReportedBytes = bytes;
            const auto spent = std::chrono::duration<double>(now - progressStart).count();
            if (spent > 0.1)
                uploadRow->speed = static_cast<uintmax_t>((bytes - initialBytes) / spent);
            uploadRow->deadlineMs = progress->deadlineMs.load();
        }
    }

    [[noreturn]] void sftpTransferError(const char *operation, const std::string &path) const
    {
        std::string error = std::string(operation) + ": " + displayText(path);
        if (sftp) {
            const int code = sftp_get_error(sftp.get());
            const char *reason = nullptr;
            switch (code) {
                case SSH_FX_NO_SUCH_FILE: reason = "no such file"; break;
                case SSH_FX_PERMISSION_DENIED: reason = "permission denied"; break;
                case SSH_FX_FAILURE: reason = "server reported a generic failure"; break;
                case SSH_FX_NO_CONNECTION: reason = "not connected"; break;
                case SSH_FX_CONNECTION_LOST: reason = "connection lost"; break;
            }
            error += " (SFTP status " + std::to_string(code);
            if (reason)
                error += ", " + std::string(reason);
            error += ')';
        }
        sshFailure(session(), error.c_str());
    }
};

class FileManager : public TWindow {
public:
    FileManager(TRect bounds, std::shared_ptr<InteractiveConnection> connection,
                FileTransferMode mode, SftpDirectoryChanged onDirectoriesChanged) :
        TWindowInit(initFrame),
        TWindow(bounds, fileManagerTitle(mode), wnNoNumber),
        connection(std::move(connection)), mode(mode), onDirectoriesChanged(std::move(onDirectoriesChanged))
    {
        const auto &saved = this->connection->profile.sftp;
        const auto &start = this->connection->profile.sftpStart;
        const auto &initialLocal = start.local.empty() ? saved.local : start.local;
        const auto &initialRemote = start.remote.empty() ? saved.remote : start.remote;
        auto leftPath = fs::current_path();
        std::vector<Entry> left;
        bool restoredLocal = false;
        if (!initialLocal.empty()) {
            try {
                const auto directory = fs::u8path(initialLocal);
                if (directory.is_absolute()) {
                    left = listLocal(directory);
                    leftPath = directory;
                    restoredLocal = true;
                }
            } catch (const std::exception &) {
                logLine("Saved local SFTP directory is unavailable.");
            }
        }
        if (!restoredLocal)
            left = listLocal(leftPath);
        std::string rightPath;
        std::vector<Entry> right;
        {
            BlockingSsh blocking(*this->connection);
            try {
                remoteFiles = std::make_unique<RemoteFiles>(session(), mode);
                if (!initialRemote.empty() && initialRemote.front() == '/') {
                    try {
                        const auto directory = remoteFiles->canonicalRemote(initialRemote);
                        right = remoteFiles->listRemote(directory);
                        rightPath = directory;
                    } catch (const std::exception &) {
                        logLine("Saved remote SFTP directory is unavailable.");
                    }
                }
                if (rightPath.empty()) {
                    rightPath = remoteFiles->canonicalRemote(".");
                    right = remoteFiles->listRemote(rightPath);
                }
            } catch (...) {
                remoteFiles.reset();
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
        this->connection->manager(mode) = this;
        rememberDirectories();
    }

    ~FileManager() override
    {
        if (transfer.valid()) {
            cancelTransfer = true;
            transfer.wait();
        }
        connection->manager(mode) = nullptr;
        BlockingSsh blocking(*connection);
        remoteFiles.reset();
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
        if (event.what == evBroadcast) {
            switch (event.message.command) {
                case cmQueryFileTransfer:
                    if (transferRunning())
                        clearEvent(event);
                    return;
                case cmCancelFileTransfers:
                    cancelTransfer = true;
                    return;
                case cmTimerExpired:
                    if (!cancelTransfer && !confirmingClose)
                        finishTransfer();
                    if (transfer.valid())
                        progressBar->update();
                    if (summaryPanel != &selectedPanel())
                        updateSelectionBar();
                    return;
            }
        }

#ifdef _WIN32
        if (event.what == evKeyDown &&
            TKey(event.keyDown.keyCode, event.keyDown.controlKeyState) == kbAltF1) {
            clearEvent(event);
            runAction([this] { changeLocalDrive(); });
            return;
        }
        if (event.what == evMouseDown && (event.mouse.buttons & mbRightButton) &&
            localPanel->mouseInView(event.mouse.where)) {
            const auto *entry = localPanel->focusEntryAt(event.mouse.where);
            clearEvent(event);
            if (entry) {
                const auto name = entry->name;
                runAction([this, &name] {
                    if (showShellMenu(localPath / localName(name)))
                        setLocal(localPath, listLocal(localPath), name);
                });
            }
            return;
        }
#endif

        if (event.what == evKeyDown && !(event.keyDown.controlKeyState & kbPaste)) {
            const TKey key(event.keyDown.keyCode, event.keyDown.controlKeyState);
            if (!localSelected() && key == kbCtrlX) {
                clearEvent(event);
                if (!transfer.valid())
                    runAction([this] {
                        auto entries = selectedEntries();
                        cutRemotePath = remotePath;
                        cutEntries = std::move(entries);
                    });
                return;
            }
            if (!cutEntries.empty() && (key == kbCtrlV || key == kbShiftIns)) {
                clearEvent(event);
                if (!transfer.valid())
                    runAction([this] { pasteCutEntries(); });
                return;
            }
        }

        if (event.what == evKeyDown && !localSelected() && isContextMenuKey(event.keyDown)) {
            clearEvent(event);
            runAction([this] { openRemoteContextMenu(); });
            return;
        }
        if (event.what == evKeyDown && event.keyDown.keyCode == kbEnter) {
            clearEvent(event);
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
                updateSelectionBar();
                clearEvent(event);
                return;
            }
            if (command == cmCopyFile || command == cmChangeFolder || command == cmRecycle ||
                command == cmViewFile || command == cmEditFile || command == cmMoveFile ||
                command == cmMakeDirectory) {
                clearEvent(event);
                if (!transfer.valid() || command == cmChangeFolder)
                    runAction([this, command] {
                        switch (command) {
                            case cmCopyFile: startTransfer(false, selectedEntries()); break;
                            case cmChangeFolder: changeFolder(); break;
                            case cmRecycle: deleteEntries(selectedEntries()); break;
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
        if (command == cmClose && transferRunning() && !cancelTransfer) {
            confirmingClose = true;
            const bool stop = confirm("A file transfer is in progress. Stop the transfer and close this window?");
            confirmingClose = false;
            if (!stop)
                return False;
            cancelTransfer = true;
        }
        return TWindow::valid(command);
    }

private:
#ifdef _WIN32
    void changeLocalDrive()
    {
        const auto drives = listLocalDrives(localPath.root_name());
        if (drives.empty())
            return;
        auto *desktop = TProgram::deskTop;
        const int width = std::min(54, static_cast<int>(desktop->size.x));
        const int height = std::min(static_cast<int>(drives.size()) + 2, static_cast<int>(desktop->size.y));
        if (width < 18 || height < 3)
            return;
        const auto center = desktop->makeLocal(localPanel->makeGlobal(
            TPoint{localPanel->size.x / 2, localPanel->size.y / 2}));
        const auto x = std::clamp<int>(center.x - width / 2, 0, desktop->size.x - width);
        const auto y = std::clamp<int>(center.y - height / 2, 0, desktop->size.y - height);
        auto *dialog = new ChangeDriveDialog(TRect(x, y, x + width, y + height), drives);
        const Dialog owner(dialog);
        if (desktop->execView(dialog) != cmOK)
            return;
        const auto &root = drives.at(dialog->selection()).root;
        setLocal(root, listLocal(root));
        localPanel->select();
        rememberDirectories();
    }
#endif

    void pasteCutEntries()
    {
        const bool toLocal = localSelected();
        if (!toLocal && remotePath == cutRemotePath)
            return;

        std::vector<Entry> current;
        {
            BlockingSsh blocking(*connection);
            const auto source = remoteFiles->listRemote(cutRemotePath);
            for (const auto &cut : cutEntries) {
                const auto found = std::find_if(source.begin(), source.end(), [&](const Entry &entry) {
                    return entry.name == cut.name && entry.directory == cut.directory &&
                           entry.regular == cut.regular;
                });
                if (found == source.end())
                    throw std::runtime_error("The cut item is no longer available: " + displayText(cut.name));
                current.push_back(*found);
            }
        }
        if (toLocal) {
            startTransfer(true, current, {}, false, cutRemotePath);
            return;
        }

        const auto label = describe(current);
        if (!confirm("Move " + label + " on the server?\nDestination: " + displayText(remotePath)))
            return;
        BlockingSsh blocking(*connection);
        const auto destination = remoteFiles->listRemote(remotePath);
        for (const auto &entry : current) {
            const auto source = joinRemote(cutRemotePath, entry.name);
            if (entry.directory &&
                (remotePath == source || remotePath.compare(0, source.size() + 1, source + "/") == 0))
                throw std::runtime_error("Cannot move a directory into itself: " + displayText(entry.name));
            if (std::any_of(destination.begin(), destination.end(), [&](const Entry &target) {
                    return target.name == entry.name;
                }))
                throw std::runtime_error("The destination already contains " + displayText(entry.name) + ".");
        }
        size_t completed = 0;
        try {
            for (const auto &entry : current) {
                const auto target = joinRemote(remotePath, entry.name);
                remoteFiles->moveRemoteItem(joinRemote(cutRemotePath, entry.name), target);
                ++completed;
                logLine("Move " + entry.name + " on server completed: " + target);
            }
        } catch (...) {
            consumeCutEntries(completed);
            setRemote(remotePath, remoteFiles->listRemote(remotePath));
            throw;
        }
        consumeCutEntries(completed);
        setRemote(remotePath, remoteFiles->listRemote(remotePath));
    }

    void consumeCutEntries(size_t count)
    {
        cutEntries.erase(cutEntries.begin(), cutEntries.begin() + count);
        if (cutEntries.empty())
            cutRemotePath.clear();
    }

    static bool isContextMenuKey(const KeyDownEvent &key)
    {
#ifdef _WIN32
        // The Windows console backend preserves the extended Application key scan code.
        constexpr uchar menuScanCode = 0x5D;
        if (key.charScan.scanCode == menuScanCode && (key.controlKeyState & kbEnhanced) &&
            !(key.controlKeyState & (kbShift | kbCtrlShift | kbAltShift)))
            return true;
#endif
        return TKey(key.keyCode, key.controlKeyState) == kbShiftF10;
    }

    void openRemoteContextMenu()
    {
        const auto *selected = remotePanel->selected();
        if (!selected || selected->name == ".." || (!selected->regular && !selected->directory))
            return;
        const auto name = selected->name;
        const bool directory = selected->directory;
        constexpr ushort renameCommand = 156;
        auto &items = *new TMenuItem("~V~iew", cmViewFile, kbNoKey)
            + *new TMenuItem(directory ? "~R~ename directory" : "~R~ename file", renameCommand, kbNoKey)
            + *new TMenuItem(directory ? "D~o~wnload directory" : "D~o~wnload file", cmCopyFile, kbNoKey)
            + *new TMenuItem(directory ? "~D~elete directory" : "~D~elete file", cmRecycle, kbNoKey);
        const auto where = remotePanel->makeGlobal(TPoint{1, remotePanel->focused - remotePanel->topItem});
        const auto command = popupMenu(where, items);
        {
            BlockingSsh blocking(*connection);
            setRemote(remotePath, remoteFiles->listRemote(remotePath), name, true);
        }
        if (!command || (transfer.valid() && !(directory && command == cmViewFile)))
            return;
        const auto *refreshed = remotePanel->selected();
        if (!refreshed || refreshed->name != name ||
            !(directory ? refreshed->directory : refreshed->regular))
            return;
        const Entry entry = *refreshed;
        switch (command) {
            case cmViewFile:
                if (directory)
                    openDirectory();
                else
                    viewFile();
                break;
            case renameCommand: {
                const auto requested = askPath(directory ? "Rename directory" : "Rename file",
                                               "~N~ame", "Rename", entry.name);
                if (requested.empty() || requested == entry.name)
                    return;
                if (requested == "." || requested == ".." || requested.find('/') != std::string::npos)
                    throw std::runtime_error("Enter a name without a path.");
                BlockingSsh blocking(*connection);
                remoteFiles->moveRemoteItem(joinRemote(remotePath, entry.name), joinRemote(remotePath, requested));
                setRemote(remotePath, remoteFiles->listRemote(remotePath), requested, true);
                break;
            }
            case cmCopyFile: startTransfer(false, {entry}); break;
            case cmRecycle: deleteEntries({entry}); break;
        }
    }

    class PanelHeading : public TView {
    public:
        explicit PanelHeading(FileManager &manager) :
            TView(TRect(0, 0, 1, 1)), manager(manager) {}

        void handleEvent(TEvent &event) override
        {
            if (event.what != evMouseDown || !(event.mouse.buttons & mbLeftButton))
                return;
            const auto point = makeLocal(event.mouse.where);
            if (point.y != 1)
                return;
            const int rightOffset = manager.localPanel->size.x + 1;
            const bool right = point.x >= rightOffset;
            auto *panel = right ? manager.remotePanel : manager.localPanel;
            if (panel->sortAt(point.x - (right ? rightOffset : 0))) {
                drawView();
                clearEvent(event);
            }
        }

        void draw() override
        {
            if (size.x <= 0)
                return;
            TDrawBuffer line;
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
        }

    private:
        FileManager &manager;
    };

    std::shared_ptr<InteractiveConnection> connection;
    FileTransferMode mode;
    SftpDirectoryChanged onDirectoriesChanged;
    ssh_session session() const { return connection->session.get(); }
    std::unique_ptr<RemoteFiles> remoteFiles;
    fs::path localPath;
    std::string remotePath;
    std::string cutRemotePath;
    std::vector<Entry> cutEntries;
    bool transferringCutEntries = false;
    FilePanel *localPanel = nullptr;
    FilePanel *remotePanel = nullptr;
    TScrollBar *localScroll = nullptr;
    TScrollBar *remoteScroll = nullptr;
    PanelHeading *heading = nullptr;
    std::future<void> transfer;
    std::string transferOperation;
    const char *transferVerb = "Copy ";
    std::vector<std::string> transferLogItems;
    size_t completedTransferItems = 0;
    TransferProgress transferProgress;
    PartialFile partial;
    std::atomic<bool> cancelTransfer{false};
    bool confirmingClose = false;
    std::string selectionSummary;
    const FilePanel *summaryPanel = nullptr;

    bool transferRunning() const
    {
        return transfer.valid() && transfer.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    }

    class ProgressBar : public TView {
    public:
        explicit ProgressBar(FileManager &manager) : TView(TRect(0, 0, 1, 1)), manager(manager) {}

        void update()
        {
            if (displayed != manager.transferProgress.percent.load() || displayedSeconds != remainingSeconds() ||
                displayedFile != manager.transferProgress.currentFile())
                drawView();
        }

        void draw() override
        {
            if (size.x < 2)
                return;
            if (!manager.transfer.valid()) {
                TDrawBuffer line;
                line.moveChar(0, ' ', panelTitle, size.x);
                line.moveStr(1, manager.selectionSummary, panelTitle, size.x - 1);
                writeLine(0, 0, size.x, 1, line);
                return;
            }
            const int percent = manager.transferProgress.percent.load();
            displayed = percent;
            displayedSeconds = remainingSeconds();
            displayedFile = manager.transferProgress.currentFile();
            const int filled = size.x * percent / 100;
            std::string suffix = "  " + std::to_string(percent) + "%  Elapsed time: ";
            if (displayedSeconds < 0)
                suffix += "--";
            else
                suffix += std::to_string(displayedSeconds / 60) + "m " +
                          std::to_string(displayedSeconds % 60) + "s";
            auto operation = displayText(displayedFile.empty() ? manager.transferOperation :
                                         manager.transferVerb + displayedFile);
            operation.resize(TText::scroll(operation, std::max(0, size.x - 1 - strwidth(suffix)), False));
            TDrawBuffer line;
            const TColorAttr unfilled(TColorRGB(255, 255, 255), TColorRGB(0, 0, 100));
            const TColorAttr completed(TColorRGB(0, 0, 0), TColorRGB(97, 214, 214));
            line.moveChar(0, ' ', unfilled, size.x);
            line.moveStr(1, operation + suffix, unfilled, size.x - 1);
            for (int x = 0; x < filled; ++x)
                line.putAttribute(x, completed);
            writeLine(0, 0, size.x, 1, line);
        }

    private:
        FileManager &manager;
        int displayed = -1;
        int64_t displayedSeconds = -1;
        std::string displayedFile;

        int64_t remainingSeconds() const
        {
            if (manager.transferProgress.percent.load() == 100)
                return 0;
            const auto deadline = manager.transferProgress.deadlineMs.load();
            if (!deadline)
                return -1;
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                TransferProgress::Clock::now().time_since_epoch()).count();
            return std::max<int64_t>(1, (deadline - now + 999) / 1000);
        }
    };
    ProgressBar *progressBar = nullptr;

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
        heading = new PanelHeading(*this);
        insert(heading);
        progressBar = new ProgressBar(*this);
        progressBar->hide();
        insert(progressBar);
        layoutPanels();
    }

    void layoutPanels()
    {
        if (!remotePanel)
            return;
        const int half = size.x / 2;
        const int bottom = size.y - (transfer.valid() || !selectionSummary.empty() ? 2 : 1);
        localPanel->changeBounds(TRect(1, 3, half - 1, bottom));
        localScroll->changeBounds(TRect(half - 1, 3, half, bottom));
        remotePanel->changeBounds(TRect(half, 3, size.x - 2, bottom));
        remoteScroll->changeBounds(TRect(size.x - 2, 3, size.x - 1, bottom));
        heading->changeBounds(TRect(1, 1, size.x - 1, 3));
        progressBar->changeBounds(TRect(1, bottom, size.x - 1, bottom + 1));
    }

    void updateSelectionBar()
    {
        summaryPanel = &selectedPanel();
        const auto summary = summaryPanel->selectionSummary();
        if (summary == selectionSummary)
            return;
        const bool changedHeight = summary.empty() != selectionSummary.empty();
        selectionSummary = summary;
        if (transfer.valid())
            return;
        if (changedHeight) {
            if (selectionSummary.empty())
                progressBar->hide();
            layoutPanels();
            if (!selectionSummary.empty())
                progressBar->show();
        }
        progressBar->drawView();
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

    void setLocal(fs::path path, std::vector<Entry> entries, std::string_view focusName = {})
    {
        localPath = std::move(path);
        localPanel->display(std::move(entries), focusName);
        heading->drawView();
        updateSelectionBar();
    }

    void setRemote(std::string path, std::vector<Entry> entries, std::string_view focusName = {},
                   bool preserveMarks = false)
    {
        remotePath = std::move(path);
        remotePanel->display(std::move(entries), focusName, preserveMarks);
        heading->drawView();
        updateSelectionBar();
    }

    FilePanel &selectedPanel() const
    {
        return *(current == remotePanel ? remotePanel : localPanel);
    }

    bool localSelected() const { return current != remotePanel; }

    std::string remoteDestination(const std::string &path) const
    {
        return path.front() == '/' ? path : joinRemote(remotePath, path);
    }

    fs::path localDestination(const std::string &path) const
    {
        return localPath / fs::u8path(path);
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

#ifdef __linux__
    std::string askRemoteMovePath(const std::string &title, const std::string &localDefault,
                                  const std::string &remoteDefault, bool &onServer)
    {
        class DestinationToggle : public TCheckBoxes {
        public:
            DestinationToggle(TInputLine &input, const std::string &localDefault,
                              const std::string &remoteDefault) :
                TCheckBoxes(TRect(16, 4, 45, 5), new TSItem("~M~ove on server", nullptr)),
                input(input), localDefault(localDefault), remoteDefault(remoteDefault) {}

            void press(int item) override
            {
                const auto &previous = mark(0) ? remoteDefault : localDefault;
                TCheckBoxes::press(item);
                if (previous == input.data) {
                    std::string value(input.dataSize(), '\0');
                    const auto &next = mark(0) ? remoteDefault : localDefault;
                    next.copy(value.data(), input.maxLen);
                    input.setData(value.data());
                }
            }

        private:
            TInputLine &input;
            const std::string &localDefault;
            const std::string &remoteDefault;
        };

        auto dialog = makeDialog(65, 10, title.c_str());
        auto *input = addField(*dialog, 2, "~N~ame or path", 1023, localDefault);
        auto *toggle = new DestinationToggle(*input, localDefault, remoteDefault);
        dialog->insert(toggle);
        addButtons(*dialog, "OK");
        input->select();
        if (TProgram::deskTop->execView(dialog.get()) != cmOK)
            return {};
        onServer = toggle->mark(0);
        return input->data;
    }
#endif

    void rememberDirectories()
    {
        const SftpDirectories current{localPath.u8string(), remotePath};
        const auto &saved = connection->profile.sftp;
        if (current.local != saved.local || current.remote != saved.remote)
            onDirectoriesChanged(*connection, current);
    }

    void goToFolder(const std::string &requested)
    {
        if (localSelected()) {
            auto directory = localDestination(requested).lexically_normal();
            if (directory != directory.root_path() && directory.filename().empty())
                directory = directory.parent_path();
            auto previous = localPath.lexically_normal();
            if (previous != previous.root_path() && previous.filename().empty())
                previous = previous.parent_path();
            const auto focusName = previous.parent_path() == directory ?
                                   previous.filename().u8string() : std::string{};
            setLocal(directory, listLocal(directory), focusName);
        } else {
            BlockingSsh blocking(*connection);
            const auto directory = remoteFiles->canonicalRemote(remoteDestination(requested));
            const auto separator = remotePath.find_last_of('/');
            const auto parent = std::string_view(remotePath).substr(0, std::max<size_t>(1, separator));
            const auto focusName = parent == directory ?
                                   std::string_view(remotePath).substr(separator + 1) : std::string_view{};
            setRemote(directory, remoteFiles->listRemote(directory), focusName);
        }
        rememberDirectories();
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
            setRemote(remotePath, remoteFiles->listRemote(remotePath));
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
        };

        const Dialog dialog(new DeleteDialog(text));
        return TProgram::deskTop->execView(dialog.get()) == cmYes;
    }

    void deleteEntries(const std::vector<Entry> &entries)
    {
        const bool local = localSelected();
        const auto target = describe(entries);
        if (!confirmDelete(local ? "Move " + target + " to the system Trash?" :
                           "Permanently delete " + target + "\nfrom the server, including folder contents?"))
            return;

        try {
            if (local) {
                for (const auto &entry : entries) {
                    moveToTrash(localPath / localName(entry.name));
                    logLine("Moved to Trash: " + entry.name);
                }
            } else {
                BlockingSsh blocking(*connection);
                for (const auto &entry : entries) {
                    remoteFiles->deleteRemoteTree(joinRemote(remotePath, entry.name));
                    logLine("Deleted from server: " + entry.name);
                }
            }
        } catch (...) {
            refreshSelectedPanel();
            throw;
        }
        refreshSelectedPanel();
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
            remoteFiles->makeRemoteDirectory(remoteDestination(requested));
        }
        refreshSelectedPanel();
    }

    void moveToRemotePath(const std::vector<Entry> &entries, const std::string &requested)
    {
        std::string directory;
        std::string name;
        {
            BlockingSsh blocking(*connection);
            if (remoteFiles->isRemoteDirectory(requested)) {
                directory = remoteFiles->canonicalRemote(requested);
            } else {
                if (entries.size() != 1 || requested.back() == '/')
                    throw std::runtime_error("Select an existing remote destination directory.");
                const auto slash = requested.find_last_of('/');
                directory = remoteFiles->canonicalRemote(requested.substr(0, std::max<size_t>(1, slash)));
                name = requested.substr(slash + 1);
            }
        }
        if (directory == remotePath && (name.empty() || name == entries.front().name))
            return;
        if (!confirm("Move " + describe(entries) + " on the server?"))
            return;

        BlockingSsh blocking(*connection);
        const auto destination = remoteFiles->listRemote(directory);
        for (const auto &entry : entries) {
            const auto source = joinRemote(remotePath, entry.name);
            const auto &target = name.empty() ? entry.name : name;
            if (entry.directory &&
                (directory == source || directory.compare(0, source.size() + 1, source + "/") == 0))
                throw std::runtime_error("Cannot move a directory into itself: " + displayText(entry.name));
            if (std::any_of(destination.begin(), destination.end(), [&](const Entry &item) {
                    return item.name == target;
                }))
                throw std::runtime_error("The destination already contains " + displayText(target) + ".");
        }
        try {
            for (const auto &entry : entries) {
                const auto target = joinRemote(directory, name.empty() ? entry.name : name);
                remoteFiles->moveRemoteItem(joinRemote(remotePath, entry.name), target);
                logLine("Move " + entry.name + " on server completed: " + target);
            }
        } catch (...) {
            setRemote(remotePath, remoteFiles->listRemote(remotePath));
            throw;
        }
        setRemote(remotePath, remoteFiles->listRemote(remotePath),
                  directory == remotePath ? name : std::string{});
    }

    void moveFiles()
    {
        const auto entries = selectedEntries();
        const bool fromLocal = localSelected();
        const bool includeName = entries.size() == 1 && !entries.front().directory;
        auto target = fromLocal ? remotePath : localPath.u8string();
        if (includeName) {
            const auto &name = entries.front().name;
            target = fromLocal ? joinRemote(remotePath, name) : (localPath / localName(name)).u8string();
        }
        const auto title = "Rename or move " + describe(entries);
#ifdef __linux__
        bool onServer = false;
        const auto requested = fromLocal ? askPath(title, "~N~ame or path", "OK", target) :
            askRemoteMovePath(title, target,
                              includeName ? joinRemote(remotePath, entries.front().name) : remotePath,
                              onServer);
#else
        const auto requested = askPath(title, "~N~ame or path", "OK", target);
#endif
        if (requested.empty())
            return;

        if (!fromLocal && requested.compare(0, 7, "remote:") == 0) {
            const auto path = requested.substr(7);
            if (path.empty() || path.front() != '/')
                throw std::runtime_error("Enter an absolute path after remote:.");
            moveToRemotePath(entries, path);
            return;
        }
#ifdef __linux__
        if (onServer) {
            moveToRemotePath(entries, remoteDestination(requested));
            return;
        }
#endif
#ifdef _WIN32
        if (!fromLocal && requested.front() == '/' && requested.compare(0, 2, "//") != 0) {
            moveToRemotePath(entries, requested);
            return;
        }
#endif

        bool isPath = requested == "." || requested == ".." ||
                      requested.find('/') != std::string::npos;
#ifdef _WIN32
        if (!fromLocal)
            isPath = isPath || requested.find('\\') != std::string::npos ||
                     fs::u8path(requested).has_root_name();
#endif
        if (isPath) {
            startTransfer(true, entries, requested, includeName && requested == target);
            return;
        }
        if (entries.size() != 1)
            throw std::runtime_error("Enter a destination path to move multiple items.");

        const auto &name = entries.front().name;
        if (requested == name)
            return;
        if (fromLocal) {
            moveLocalItem(localPath / localName(name), localPath / localName(requested));
        } else {
            BlockingSsh blocking(*connection);
            remoteFiles->moveRemoteItem(joinRemote(remotePath, name), joinRemote(remotePath, requested));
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
            if (remoteFiles->usesShell()) {
                content = remoteFiles->shellFileCommand("RETR", "head -c " + std::to_string(limit + 1) + " -- " +
                                        shellArgument(path), "Read remote file", limit + 1);
            } else {
                const RemoteFile input(sftp_open(remoteFiles->sftpHandle(), path.c_str(), O_RDONLY, 0));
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
        }
        showTextViewer("View: " + displayText(entry.name), content, limit);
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

    void startTransfer(bool move, const std::vector<Entry> &entries, const std::string &destination = {},
                       bool exactDestination = false, const std::string &cutSource = {})
    {
        const bool upload = cutSource.empty() && localSelected();
        const auto source = describe(entries);
        transferOperation = std::string(move ? "Move " : "Copy ") + source +
                            (upload ? " to server" : " from server");
        auto question = transferOperation + "?";
        if (!destination.empty())
            question += "\nDestination: " + displayText(destination);
        if (mode == FileTransferMode::sftp)
            question += "\nMatching SFTP partial files will be resumed, if present.";
        if (!confirm(question))
            return;

        const auto localRoot = localPath;
        const auto remoteRoot = cutSource.empty() ? remotePath : cutSource;
        const auto localTarget = !upload && !destination.empty() ?
                                 localDestination(destination).lexically_normal() : localRoot;
        const auto remoteTarget = upload && !destination.empty() ?
                                  remoteDestination(destination) : remoteRoot;
        const auto profile = connection->profile;
        const auto password = connection->password;
        const auto transferMode = mode;
        transferProgress.startFile({});
        cancelTransfer = false;
        partial = {};
        transferLogItems.clear();
        completedTransferItems = 0;
        transferringCutEntries = !cutSource.empty();
        const auto verb = move ? "Move " : "Copy ";
        transferVerb = verb;
        const auto direction = upload ? " to server" : " from server";
        for (const auto &entry : entries)
            transferLogItems.push_back(verb + entry.name + direction);
        std::vector<std::shared_ptr<UploadRow>> uploads;
        if (upload) {
            for (const auto &entry : entries) {
                auto row = std::make_shared<UploadRow>();
                row->local = (localRoot / localName(entry.name)).u8string();
                row->remote = !move || entries.size() > 1 ?
                              joinRemote(remoteTarget, entry.name) : remoteTarget;
                row->mode = transferMode == FileTransferMode::sftp ? "SFTP" :
                            transferMode == FileTransferMode::scp ? "SCP" : "FISH";
                row->size = entry.bytes;
                uploads.push_back(std::move(row));
            }
        }
        transfer = std::async(std::launch::async,
            [this, upload, move, entries, localRoot, remoteRoot, localTarget, remoteTarget, profile,
             password, transferMode, exactDestination, uploads] {
                try {
                    auto ssh = connectTo(profile);
                    if (ssh_session_is_known_server(ssh.get()) != SSH_KNOWN_HOSTS_OK)
                        throw std::runtime_error("Could not verify the host key for the transfer connection.");
                    authenticateCachedSsh(ssh.get(), password.get());
                    RemoteFiles files(ssh.get(), transferMode, &transferProgress, &partial, &cancelTransfer);
                    const bool intoDirectory = !move || (!exactDestination &&
                        (upload ? files.isRemoteDirectory(remoteTarget) : fs::is_directory(localTarget)));
                    if (!intoDirectory && entries.size() > 1)
                        throw std::runtime_error("Select an existing destination directory for multiple items.");
                    for (const auto &entry : entries) {
                        const auto name = localName(entry.name);
                        const auto local = upload ? localRoot / name :
                                           (intoDirectory ? localTarget / name : localTarget);
                        const auto remote = !upload ? joinRemote(remoteRoot, entry.name) :
                                            (intoDirectory ? joinRemote(remoteTarget, entry.name) : remoteTarget);
                        try {
                            if (upload) {
                                auto &row = *uploads[completedTransferItems];
                                {
                                    std::lock_guard<std::mutex> lock(uploadQueueLock);
                                    row.remote = remote;
                                    row.status = UploadStatus::uploading;
                                    row.started = TransferProgress::Clock::now();
                                }
                                files.trackUpload(&row);
                                files.sendTree(local, remote, move);
                                std::lock_guard<std::mutex> lock(uploadQueueLock);
                                row.status = UploadStatus::completed;
                                row.finished = TransferProgress::Clock::now();
                            } else {
                                files.receiveTree(remote, local, entry, move);
                            }
                            ++completedTransferItems;
                        } catch (const std::exception &error) {
                            throw std::runtime_error(displayText(entry.name) + ": " + error.what());
                        }
                    }
                } catch (const std::exception &error) {
                    const bool cancelled = cancelTransfer.load();
                    std::lock_guard<std::mutex> lock(uploadQueueLock);
                    for (size_t i = completedTransferItems; i < uploads.size(); ++i) {
                        auto &row = *uploads[i];
                        row.status = cancelled ? UploadStatus::cancelled :
                                     i == completedTransferItems ? UploadStatus::failed : UploadStatus::skipped;
                        row.finished = TransferProgress::Clock::now();
                        row.message = i == completedTransferItems ? error.what() : "Batch stopped.";
                    }
                    throw;
                }
            });
        if (!uploads.empty()) {
            std::lock_guard<std::mutex> lock(uploadQueueLock);
            for (auto item = uploadQueue.begin(); uploadQueue.size() >= 200 && item != uploadQueue.end();) {
                if ((*item)->status == UploadStatus::queued || (*item)->status == UploadStatus::uploading)
                    ++item;
                else
                    item = uploadQueue.erase(item);
            }
            uploadQueue.insert(uploadQueue.end(), uploads.begin(), uploads.end());
        }
        for (const auto &item : transferLogItems)
            logLine("Queued: " + item);
        layoutPanels();
        progressBar->show();
        helpCtx = fileTransferContext;
        if (TProgram::statusLine)
            TProgram::statusLine->update();
        drawView();
    }

    void finishTransfer()
    {
        if (!transfer.valid() || transfer.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;

        progressBar->hide();
        helpCtx = fileContext;
        if (TProgram::statusLine)
            TProgram::statusLine->update();
        // The worker has finished; count only top-level items that succeeded.
        for (size_t i = 0; i < completedTransferItems; ++i)
            logLine(transferLogItems[i] + " completed");
        if (transferringCutEntries) {
            consumeCutEntries(completedTransferItems);
            transferringCutEntries = false;
        }
        transferLogItems.clear();
        try {
            transfer.get();
        } catch (const std::exception &error) {
            const auto description = transferOperation + " failed: " + error.what();
            if (partial.local.empty() && partial.remote.empty()) {
                showError(description);
            } else {
                logLine(description);
                const auto path = partial.remote.empty() ? partial.local.u8string() : partial.remote;
                const auto question = mode == FileTransferMode::sftp ?
                    "\nKeep the partial file for resuming?" : "\nKeep the partial file?";
                if (!confirm(description + "\n" + displayText(path) + question)) {
                    runAction([this] {
                        if (!partial.remote.empty()) {
                            BlockingSsh blocking(*connection);
                            remoteFiles->removeRemoteSource(partial.remote, false);
                            if (!partial.remoteDirectory.empty())
                                remoteFiles->removeRemoteSource(partial.remoteDirectory, true);
                        } else {
                            fs::remove(partial.local);
                            if (mode != FileTransferMode::sftp)
                                fs::remove(partial.local.parent_path());
                        }
                    });
                }
            }
        }
        partial = {};
        layoutPanels();
        runAction([this] {
            setLocal(localPath, listLocal(localPath));
            BlockingSsh blocking(*connection);
            setRemote(remotePath, remoteFiles->listRemote(remotePath));
        });
        if (!selectionSummary.empty())
            progressBar->show();
        drawView();
    }

};

} // namespace

void showUploadQueue()
{
    auto *desktop = TProgram::deskTop;
    if (auto *existing = desktop->firstThat([](TView *candidate, void *) -> Boolean {
            return Boolean(candidate->helpCtx == uploadQueueContext);
        }, nullptr)) {
        existing->select();
        return;
    }
    if (desktop->size.x < 32 || desktop->size.y < 7)
        return;
    if (auto *window = TProgram::application->validView(new UploadQueueWindow(desktop->getExtent())))
        desktop->insert(window);
}

TWindow *createFileManager(TRect bounds, std::shared_ptr<InteractiveConnection> connection,
                           FileTransferMode mode, SftpDirectoryChanged onDirectoriesChanged)
{
    return new FileManager(bounds, std::move(connection), mode, std::move(onDirectoriesChanged));
}
