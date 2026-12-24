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

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include "sshtv-license.h"
#endif

namespace {

#ifdef _WIN32
class ConsoleGreen {
public:
    ConsoleGreen()
    {
        output = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        CONSOLE_SCREEN_BUFFER_INFOEX info{};
        info.cbSize = sizeof(info);
        if (output == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfoEx(output, &info))
            return;
        green = info.ColorTable[greenIndex];
        brightGreen = info.ColorTable[brightGreenIndex];
        changed = setColors(info, RGB(0, 255, 0), RGB(0, 255, 0));
    }

    ~ConsoleGreen()
    {
        CONSOLE_SCREEN_BUFFER_INFOEX info{};
        info.cbSize = sizeof(info);
        if (changed && GetConsoleScreenBufferInfoEx(output, &info))
            setColors(info, green, brightGreen);
        if (output != INVALID_HANDLE_VALUE)
            CloseHandle(output);
    }

private:
    static constexpr int greenIndex = FOREGROUND_GREEN;
    static constexpr int brightGreenIndex = FOREGROUND_GREEN | FOREGROUND_INTENSITY;
    HANDLE output = INVALID_HANDLE_VALUE;
    COLORREF green = 0;
    COLORREF brightGreen = 0;
    bool changed = false;

    bool setColors(CONSOLE_SCREEN_BUFFER_INFOEX info, COLORREF normal, COLORREF bright)
    {
        info.ColorTable[greenIndex] = normal;
        info.ColorTable[brightGreenIndex] = bright;
        // GetConsoleScreenBufferInfoEx returns inclusive window coordinates.
        ++info.srWindow.Right;
        ++info.srWindow.Bottom;
        return SetConsoleScreenBufferInfoEx(output, &info) != 0;
    }
};
#endif

std::deque<std::string> activity;
size_t logVersion = 0;
std::ofstream fileLog;

void translateInputClipboardKey(TInputLine &input, TEvent &event)
{
    if (event.what != evKeyDown)
        return;
    const auto key = event.keyDown.keyCode;
    if (key != kbCtrlIns && key != kbShiftIns)
        return;
    if (key == kbCtrlIns && input.selStart == input.selEnd) {
        input.clearEvent(event);
        return;
    }
    event.what = evCommand;
    event.message.command = key == kbCtrlIns ? cmCopy : cmPaste;
    event.message.infoPtr = nullptr;
}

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
    explicit ProfileBrowser(const std::filesystem::path &initial = {}) : TWindowInit(initFrame),
        TFileDialog("*.toml", "Choose TOML profile path", "~F~ile name", fdOKButton, 1)
    {
        if (!initial.empty()) {
            std::error_code error;
            const auto directory = std::filesystem::absolute(initial, error).parent_path();
            auto pattern = (directory / "*.toml").make_preferred().u8string();
            if (!error && std::filesystem::is_directory(directory, error) &&
                pattern.size() < MAXPATH && pattern.size() <= static_cast<size_t>(fileName->maxLen)) {
                fileName->setData(pattern.data());
                valid(cmFileInit);
            }
        }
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
        if (current == fileName)
            translateInputClipboardKey(*fileName, event);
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

std::filesystem::path settingsDirectory()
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
    return directory.empty() ? fs::path{} : directory / "bitwise-sshtv";
}

constexpr size_t profileHistoryLimit = 16;
AppState appState;
std::filesystem::path appStatePath;

std::filesystem::path executableDirectory()
{
#ifdef _WIN32
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size())
        return {};
    path.resize(length);
    return std::filesystem::path(path).parent_path();
#else
    std::error_code error;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::filesystem::path{} : path.parent_path();
#endif
}

void persistAppState()
{
    namespace fs = std::filesystem;
    if (appStatePath.empty())
        return;
    try {
        fs::create_directories(appStatePath.parent_path());
        saveAppState(appStatePath, appState);
    } catch (const fs::filesystem_error &error) {
        const auto directory = settingsDirectory();
        const auto fallback = directory / "sshtv.toml";
        if (directory.empty() || appStatePath == fallback ||
            (error.code() != std::errc::permission_denied &&
             error.code() != std::errc::read_only_file_system))
            throw;
        fs::create_directories(directory);
        saveAppState(fallback, appState);
        appStatePath = fallback;
    }
}

void restoreAppState()
{
    namespace fs = std::filesystem;
    const auto directory = settingsDirectory();
    const auto executable = executableDirectory();
    const auto portable = executable / "sshtv.toml";
    const auto fallback = directory / "sshtv.toml";
    try {
        appStatePath = executable.empty() ? (directory.empty() ? fs::path{} : fallback) : portable;
        if (!directory.empty() && (executable.empty() || !fs::exists(portable)) && fs::exists(fallback))
            appStatePath = fallback;
        if (!appStatePath.empty() && fs::exists(appStatePath)) {
            appState = loadAppState(appStatePath);
            return;
        }
    } catch (const std::exception &error) {
        // Preserve the existing settings if they cannot be read.
        appStatePath.clear();
        logLine(std::string("Could not read sshtv.toml: ") + error.what());
        return;
    }

    if (directory.empty())
        return;
    bool migrated = false;
    const auto readLegacy = [&directory, &migrated](const char *name) {
        std::ifstream input(directory / name, std::ios::binary);
        migrated |= input.is_open();
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    appState.lastProfile = readLegacy("last-profile");
    appState.lastLoadedProfile = readLegacy("last-loaded-profile");
    {
        std::ifstream history(directory / "profile-path-history", std::ios::binary);
        migrated |= history.is_open();
        std::string entry;
        while (appState.profileHistory.size() < profileHistoryLimit && std::getline(history, entry, '\0'))
            appState.profileHistory.push_back(std::move(entry));
    }
    {
        std::ifstream size(directory / "console-size");
        migrated |= size.is_open();
        size >> appState.console.columns >> appState.console.rows;
    }
    try {
        const auto connection = directory / "last-connection.toml";
        if (fs::exists(connection)) {
            appState.lastConnection = loadProfile(connection);
            migrated = true;
        }
        if (migrated)
            persistAppState();
    } catch (const std::exception &error) {
        logLine(std::string("Could not migrate application settings: ") + error.what());
    }
}

void configureFileLog(bool enabled)
{
    if (enabled == fileLog.is_open())
        return;
    if (!enabled) {
        fileLog.close();
        return;
    }
    const auto directory = settingsDirectory();
    if (directory.empty())
        throw std::runtime_error("The application settings directory is unavailable.");
    std::filesystem::create_directories(directory);
    fileLog.open(directory / "bitwise-sshtv.log", std::ios::binary | std::ios::app);
    if (!fileLog)
        throw std::runtime_error("Could not open bitwise-sshtv.log for writing.");
}

#ifdef _WIN32
HWND classicConsole()
{
    const HWND window = GetConsoleWindow();
    return window && IsWindowVisible(window) && !IsIconic(window) && !IsZoomed(window) ? window : nullptr;
}

void restoreConsoleGeometry()
{
    const auto window = classicConsole();
    if (!window)
        return;

    const auto &geometry = appState.console;
    const int columns = geometry.columns;
    const int rows = geometry.rows;
    if (columns > 0 && rows > 0) {
        const HANDLE output = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                          OPEN_EXISTING, 0, nullptr);
        CONSOLE_SCREEN_BUFFER_INFO info{};
        const COORD limit = output != INVALID_HANDLE_VALUE ? GetLargestConsoleWindowSize(output) : COORD{};
        if (output != INVALID_HANDLE_VALUE && limit.X > 0 && limit.Y > 0 &&
            GetConsoleScreenBufferInfo(output, &info)) {
            const auto width = static_cast<SHORT>(std::min<int>(columns, limit.X));
            const auto height = static_cast<SHORT>(std::min<int>(rows, limit.Y));
            const COORD buffer{std::max(info.dwSize.X, width), std::max(info.dwSize.Y, height)};
            if ((buffer.X == info.dwSize.X && buffer.Y == info.dwSize.Y) ||
                SetConsoleScreenBufferSize(output, buffer)) {
                const auto left = std::min<int>(info.srWindow.Left, buffer.X - width);
                const auto top = std::min<int>(info.srWindow.Top, buffer.Y - height);
                const SMALL_RECT window{static_cast<SHORT>(left), static_cast<SHORT>(top),
                                        static_cast<SHORT>(left + width - 1),
                                        static_cast<SHORT>(top + height - 1)};
                SetConsoleWindowInfo(output, TRUE, &window);
            }
        }
        if (output != INVALID_HANDLE_VALUE)
            CloseHandle(output);
    }

    RECT rect{};
    if (!geometry.x || !geometry.y || !GetWindowRect(window, &rect))
        return;
    const POINT point{*geometry.x, *geometry.y};
    MONITORINFO monitor{sizeof(MONITORINFO)};
    if (!GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &monitor))
        return;
    const auto &work = monitor.rcWork;
    const auto x = std::clamp(point.x, work.left, std::max(work.left, work.right - (rect.right - rect.left)));
    const auto y = std::clamp(point.y, work.top, std::max(work.top, work.bottom - (rect.bottom - rect.top)));
    SetWindowPos(window, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void rememberConsoleGeometry(TPoint size, bool force = false)
{
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next;
    const auto now = Clock::now();
    if (!force && now < next)
        return;
    next = now + std::chrono::milliseconds(400);

    const auto window = classicConsole();
    RECT rect{};
    if (!window || size.x <= 0 || size.y <= 0 || !GetWindowRect(window, &rect))
        return;
    auto &saved = appState.console;
    if (saved.columns == size.x && saved.rows == size.y && saved.x == rect.left && saved.y == rect.top)
        return;
    saved = {size.x, size.y, static_cast<int>(rect.left), static_cast<int>(rect.top)};
    try {
        persistAppState();
    } catch (const std::exception &error) {
        logLine(std::string("Could not save console geometry: ") + error.what());
    }
}
#endif

constexpr ushort cmProfileHistory = 149;

class ProfileHistoryList : public TListViewer {
public:
    ProfileHistoryList(TRect bounds, TScrollBar *scroll, const std::vector<std::string> &paths) :
        TListViewer(bounds, 1, nullptr, scroll), paths(paths)
    {
        setRange(static_cast<short>(paths.size()));
    }

    void getText(char *dest, short item, short maxLen) override
    {
        const auto &path = paths.at(item);
        const auto limit = static_cast<size_t>(maxLen);
        auto label = displayText(path);
        if (label.size() > limit && limit > 3) {
            auto start = label.size() - (limit - 3);
            while (start < label.size() && (static_cast<unsigned char>(label[start]) & 0xc0) == 0x80)
                ++start;
            label = "..." + label.substr(start);
        }
        std::snprintf(dest, limit + 1, "%s", label.c_str());
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evMouseDown && (event.mouse.buttons & mbLeftButton)) {
            const int item = topItem + makeLocal(event.mouse.where).y;
            if (item >= 0 && item < range) {
                focusItem(static_cast<short>(item));
                selectItem(static_cast<short>(item));
                clearEvent(event);
                return;
            }
        }
        TListViewer::handleEvent(event);
    }

private:
    const std::vector<std::string> &paths;
};

class ProfileHistoryPopup : public TDialog {
public:
    ProfileHistoryPopup(TRect bounds, const std::vector<std::string> &paths) :
        TWindowInit(initFrame), TDialog(bounds, "Recent TOML profiles")
    {
        auto *scroll = new TScrollBar(TRect(size.x - 2, 1, size.x - 1, size.y - 1));
        insert(scroll);
        list = new ProfileHistoryList(TRect(1, 1, size.x - 2, size.y - 1), scroll, paths);
        insert(list);
        list->select();
    }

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

    int selection() const { return list->focused; }

private:
    ProfileHistoryList *list = nullptr;
};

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

class ClipboardLine : public TInputLine {
public:
    using TInputLine::TInputLine;

    TPalette &getPalette() const override
    {
        // Use the dialog's disabled-button color for inactive input fields.
        static TPalette disabled("\x0D\x0D\x0D\x0D", 4);
        return state & sfDisabled ? disabled : TInputLine::getPalette();
    }

    void handleEvent(TEvent &event) override
    {
        translateInputClipboardKey(*this, event);
        TInputLine::handleEvent(event);
    }
};

class ProfilePathLine : public ClipboardLine {
public:
    using ClipboardLine::ClipboardLine;

    void draw() override
    {
        ClipboardLine::draw();
        TDrawBuffer arrow;
        arrow.moveStr(0, "▾", getColor(4), 1);
        writeLine(size.x - 1, 0, 1, 1, arrow);
    }

    void handleEvent(TEvent &event) override
    {
        const bool openWithKey = event.what == evKeyDown &&
            (event.keyDown.keyCode == kbDown || event.keyDown.keyCode == kbAltDown);
        const bool openWithMouse = event.what == evMouseDown &&
            (event.mouse.buttons & mbLeftButton) && makeLocal(event.mouse.where).x == size.x - 1;
        if (openWithKey || openWithMouse) {
            clearEvent(event);
            message(owner, evCommand, cmProfileHistory, nullptr);
            return;
        }
        ClipboardLine::handleEvent(event);
    }
};

#ifdef _WIN32
constexpr ushort cmCapsLockChanged = 158;

struct CapsLockUpdate {
    const TView *field;
    bool enabled;
};

class CapsLockHint : public TStaticText {
public:
    CapsLockHint(TRect bounds, const TView *field) :
        TStaticText(bounds, "Caps Lock is on"), field(field)
    {
        eventMask |= evBroadcast;
        hide();
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what != evBroadcast || event.message.command != cmCapsLockChanged)
            return;
        const auto &update = *static_cast<const CapsLockUpdate *>(event.message.infoPtr);
        if (update.field == field)
            setState(sfVisible, Boolean(update.enabled));
    }

    TColorAttr mapColor(uchar index) override
    {
        const auto color = TStaticText::mapColor(index);
        return TColorAttr(TColorRGB(0xB00000), color.getBackground());
    }

private:
    const TView *field;
};
#endif

class PasswordLine : public ClipboardLine {
public:
    using ClipboardLine::ClipboardLine;

#ifdef _WIN32
    void refreshCapsLock()
    {
        const bool enabled = (state & sfFocused) && (GetKeyState(VK_CAPITAL) & 1);
        if (capsLock != enabled) {
            capsLock = enabled;
            CapsLockUpdate update{this, enabled};
            message(owner, evBroadcast, cmCapsLockChanged, &update);
        }
    }

    void setState(ushort flags, Boolean enabled) override
    {
        ClipboardLine::setState(flags, enabled);
        if (flags & sfFocused)
            refreshCapsLock();
    }
#endif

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
        ClipboardLine::handleEvent(event);
    }

    ~PasswordLine() override { std::fill_n(data, maxLen + 1, '\0'); }

private:
#ifdef _WIN32
    bool capsLock = false;
#endif
};

} // namespace

TInputLine *addField(TDialog &dialog, int row, const char *label, int limit,
                     const std::string &initial, bool password)
{
    const TRect bounds(label ? 16 : 3, row, dialog.size.x - 3, row + 1);
    auto *input = password ? new PasswordLine(bounds, limit + 1) : new ClipboardLine(bounds, limit + 1);
    std::string padded(static_cast<size_t>(limit) + 1, '\0');
    initial.copy(padded.data(), limit);
    input->setData(padded.data());
#ifdef _WIN32
    if (password)
        dialog.insert(new CapsLockHint(TRect(bounds.a.x, row + 1, bounds.b.x, row + 2), input));
#endif
    dialog.insert(input);
    if (label)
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

TMenuItem &editMenuItems()
{
    return *new TMenuItem("~C~opy", cmCopy, kbCtrlIns, hcNoContext, "Ctrl+Ins")
        + *new TMenuItem("Cu~t~", cmCut, kbShiftDel, hcNoContext, "Shift+Del")
        + *new TMenuItem("~P~aste", cmPaste, kbShiftIns, hcNoContext, "Shift+Ins")
        + *new TMenuItem("Select ~A~ll", cmSelectAllText, kbCtrlA, hcNoContext, "Ctrl+A");
}

class ProfileMenuBar : public TMenuBar {
public:
    ProfileMenuBar(const TRect &bounds, TSubMenu &menu, TMenuItem &edit, TMenuItem &saveLog, TMenuItem &last) :
        TMenuBar(bounds, menu), edit(&edit), saveLog(&saveLog), last(&last) {}

    static constexpr const char *saveLogLabel(bool enabled)
    {
        return enabled ? "[x] ~S~ave log to file" : "[ ] ~S~ave log to file";
    }

    void setSaveLogChecked(bool checked)
    {
        delete[] saveLog->name;
        saveLog->name = newStr(saveLogLabel(checked));
    }

    bool opensEditMenu(const TEvent &event)
    {
        if (event.what == evMouseDown && (event.mouse.buttons & mbLeftButton))
            return getItemRect(edit).contains(makeLocal(event.mouse.where));
        return event.what == evKeyDown &&
            TKey(event.keyDown.keyCode, event.keyDown.controlKeyState) == kbAltE;
    }

    ushort editShortcut(const TEvent &event) const
    {
        if (event.what != evKeyDown || (event.keyDown.controlKeyState & kbPaste))
            return 0;
        const TKey key(event.keyDown.keyCode, event.keyDown.controlKeyState);
        for (auto *item = edit->subMenu->items; item; item = item->next)
            if (key == item->keyCode && commandEnabled(item->command))
                return item->command;
        return 0;
    }

    ushort executeDialogEditMenu()
    {
        const auto bounds = getItemRect(edit);
        TMenu menu(editMenuItems());
        TMenuBox popup(TRect(bounds.a.x + origin.x - 1, bounds.b.y + origin.y,
                             owner->size.x, owner->size.y), &menu, nullptr);
        // Keep the modal dialog and its input selection focused while the menu is open.
        owner->insert(&popup);
        const ushort command = popup.execute();
        owner->remove(&popup);
        return command;
    }

    void setProfile(const std::filesystem::path &path, const std::string &address)
    {
        profileName = displayText(path.filename().u8string());
        if (!address.empty()) {
            if (!profileName.empty())
                profileName += "  ";
            profileName += displayText(address);
        }
        drawView();
    }

    void draw() override
    {
        TMenuBar::draw();
        const int x = getItemRect(last).b.x + 2;
        if (profileName.empty() || x >= size.x)
            return;
        TDrawBuffer line;
        line.moveChar(0, ' ', getColor(1), size.x - x);
        line.moveStr(0, profileName, getColor(1), size.x - x);
        writeLine(x, 0, size.x - x, 1, line);
    }

private:
    TMenuItem *edit;
    TMenuItem *saveLog;
    TMenuItem *last;
    std::string profileName;
};

enum class ConnectionMode { terminal, forwarding, reconnect, additional };

void showLicense()
{
#ifdef _WIN32
    const HMODULE module = GetModuleHandleW(nullptr);
    const HRSRC resource = FindResourceW(module, L"SSHTV_MIT_LICENSE", MAKEINTRESOURCEW(10));
    if (!resource)
        throw std::runtime_error("The embedded MIT License resource is missing.");
    const HGLOBAL data = LoadResource(module, resource);
    const auto *bytes = data ? static_cast<const char *>(LockResource(data)) : nullptr;
    const auto length = SizeofResource(module, resource);
    if (!bytes || length == 0)
        throw std::runtime_error("Could not read the embedded MIT License.");
    const std::string text(bytes, length);
#else
    const std::string text(sshtvLicenseText);
#endif
    showTextViewer("MIT License", text, text.size());
}

class ClientApplication : public TApplication {
public:
    ClientApplication() : TProgInit(initStatus, initMenu, initDeskTop), defaultPalette(getPalette())
    {
        setTimer(30, 30);
        disableCommand(cmSftp);
        disableCommand(cmScp);
        disableCommand(cmFish);
        disableCommand(cmReconnect);
        logLine("Bitwise SSHTV Client started");
        restoreLastProfile();
        if (!restoreNamedProfile)
            applyStartupColorDefaults();
        restoreProfilePaths();
        applyProfileColors();
        updateProfileName();
        TEvent startup{};
        startup.what = evCommand;
        startup.message.command = cmSsh;
        putEvent(startup);
    }

    void getEvent(TEvent &event) override
    {
        TApplication::getEvent(event);
#ifdef _WIN32
        rememberConsoleGeometry(size);
#endif
        if (dialogEditOpen || (menuBar->state & sfModal))
            return;

        TView *focused = deskTop->current;
        while (auto *group = dynamic_cast<TGroup *>(focused))
            focused = group->current;
#ifdef _WIN32
        if (auto *password = dynamic_cast<PasswordLine *>(focused))
            password->refreshCapsLock();
#endif
        auto *input = dynamic_cast<TInputLine *>(focused);
        updateEditCommands(focused, input);

        auto &menu = static_cast<ProfileMenuBar &>(*menuBar);
        ushort editCommand = menu.editShortcut(event);
        if (input && (deskTop->current->state & sfModal) && menu.opensEditMenu(event)) {
            dialogEditOpen = true;
            editCommand = menu.executeDialogEditMenu();
            dialogEditOpen = false;
            clearEvent(event);
        }
        if (editCommand) {
            event.what = evCommand;
            event.message.command = editCommand;
            event.message.infoPtr = nullptr;
        }
        if (input && event.what == evCommand && event.message.command == cmSelectAllText) {
            input->selectAll(True);
            clearEvent(event);
        }
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evCommand && event.message.command == cmQuit &&
            message(deskTop, evBroadcast, cmQueryFileTransfer, nullptr)) {
            if (!confirm("A file transfer is in progress. Stop the transfer and exit?")) {
                clearEvent(event);
                return;
            }
            message(deskTop, evBroadcast, cmCancelFileTransfers, nullptr);
        }
        TApplication::handleEvent(event);
        if (event.what == evBroadcast && event.message.command == cmTimerExpired) {
            finishConnection();
            for (const auto &item : connections) {
                if (auto connection = item.lock(); connection && connection->shellExited &&
                    connection->terminal)
                    connection->terminal->close();
            }
            updateSftpCommand();
            return;
        }
        if (event.what != evCommand)
            return;

        try {
            switch (event.message.command) {
                case cmReconnect: startReconnect(); break;
                case cmSsh: openSshTerminal(); break;
                case cmSftp: openFileManager(FileTransferMode::sftp); break;
                case cmScp: openFileManager(FileTransferMode::scp); break;
                case cmFish: openFileManager(FileTransferMode::fish); break;
                case cmLoadProfile: profileFile(false, false); break;
                case cmSaveProfile: profileFile(true, false); break;
                case cmSaveProfileAs: profileFile(true, true); break;
                case cmEditForwardings: applyForwardings(); break;
                case cmKeyExchange: case cmHostKey: case cmEncryption: case cmIntegrity: case cmCompression: {
                    const auto group = event.message.command - cmKeyExchange;
                    const auto previous = profile.algorithms[group];
                    editAlgorithms(static_cast<AlgorithmGroup>(group), profile.algorithms[group]);
                    if (profile.algorithms[group] != previous)
                        persistOptions();
                    break;
                }
                case cmLog: showLog(); break;
                case cmUploadQueue: showUploadQueue(); break;
                case cmSaveLogToFile: {
                    const bool enabled = !profile.saveLogToFile;
                    configureFileLog(enabled);
                    profile.saveLogToFile = enabled;
                    static_cast<ProfileMenuBar *>(menuBar)->setSaveLogChecked(enabled);
                    persistOptions();
                    break;
                }
                case cmColors: colors(); break;
                case cmFileManagerOptions: editFileManagerOptions(); break;
                case cmProxyOptions:
                    if (editProxy(profile.proxy))
                        persistOptions();
                    break;
                case cmLicense: showLicense(); break;
                case cmAbout: {
                    auto dialog = makeDialog(55, 9, "About");
                    dialog->insert(new TStaticText(TRect(3, 2, 52, 5),
                        "Bitwise SSHTV Client " BITWISE_SSHTV_VERSION
                        "\nmagiblot's Turbo Vision port, libssh, libvterm"
                        "\n(c) Rasa, www.sborka.dev, 2023 - 2026"));
                    auto *ok = new TButton(TRect(22, 6, 33, 8), "OK", cmOK, bfDefault);
                    dialog->insert(ok);
                    ok->select();
                    deskTop->execView(dialog.get());
                    break;
                }
                default: return;
            }
        } catch (const std::exception &error) {
            showError(error.what());
        }
        clearEvent(event);
    }

private:
    bool dialogEditOpen = false;

    void updateEditCommands(TView *focused, const TInputLine *input)
    {
        TCommandSet commands;
        getCommands(commands);
        const auto before = commands;
        commands -= cmCopy;
        commands -= cmCut;
        commands -= cmPaste;
        commands -= cmSelectAllText;
        if (input) {
            commands += cmPaste;
            commands += cmSelectAllText;
            if (input->selStart < input->selEnd && !dynamic_cast<const PasswordLine *>(input)) {
                commands += cmCopy;
                commands += cmCut;
            }
        } else {
            addTerminalEditCommands(focused, commands);
        }
        if (commands != before) {
            setCommands(commands);
            message(menuBar, evBroadcast, cmCommandSetChanged, nullptr);
        }
    }

    TPalette defaultPalette;
    Profile profile;
    Profile pendingProfile;
    std::string connectedAddress;
    std::filesystem::path pendingProfilePath;
    std::vector<std::weak_ptr<InteractiveConnection>> connections;
    std::future<Session> pending;
    std::weak_ptr<InteractiveConnection> reconnectTarget;
    std::shared_ptr<const SshPassword> pendingPassword;
    ConnectionMode pendingMode = ConnectionMode::terminal;
    std::vector<ForwardRule> pendingRules;
    std::filesystem::path profilePath;
    std::filesystem::path lastLoadedProfilePath;
    std::vector<std::string> profilePaths;
    bool restoreNamedProfile = false;
    bool completing = false;

    static TMenuBar *initMenu(TRect rect)
    {
        rect.b.y = rect.a.y + 1;
        auto &session = *new TSubMenu("~S~ession", kbAltS)
            + *new TMenuItem("~S~SH terminal", cmSsh, kbNoKey, hcNoContext, "F2")
            + *new TMenuItem("~R~econnect SSH", cmReconnect, kbNoKey, hcNoContext, "F1")
            + *new TMenuItem("SF~T~P file manager", cmSftp, kbNoKey)
            + *new TMenuItem("S~C~P file manager", cmScp, kbNoKey)
            + *new TMenuItem("S~h~ell link file manager", cmFish, kbNoKey)
            + newLine()
            + *new TMenuItem("~L~oad profile", cmLoadProfile, kbNoKey, hcNoContext, "F4")
            + *new TMenuItem("Sa~v~e profile", cmSaveProfile, kbNoKey, hcNoContext, "F6")
            + *new TMenuItem("Save profile ~a~s...", cmSaveProfileAs, kbShiftF6, hcNoContext, "Shift-F6")
            + newLine()
            + *new TMenuItem("Edit port ~f~orwardings", cmEditForwardings, kbNoKey)
            + *new TMenuItem("Show lo~g~", cmLog, kbNoKey, hcNoContext, "F12")
            + *new TMenuItem("~U~pload queue", cmUploadQueue, kbF11, hcNoContext, "F11")
            + newLine()
            + *new TMenuItem("E~x~it", cmQuit, kbAltX, hcNoContext, "Alt-X");
        auto &edit = *new TSubMenu("~E~dit", kbAltE) + editMenuItems();
        auto &saveLog = *new TMenuItem(ProfileMenuBar::saveLogLabel(false), cmSaveLogToFile, kbNoKey);
        auto &options = *new TSubMenu("~O~ptions", kbAltO)
            + *new TMenuItem("~C~olors", cmColors, kbNoKey)
            + *new TMenuItem("~F~ile manager...", cmFileManagerOptions, kbNoKey)
            + *new TMenuItem("~P~roxy...", cmProxyOptions, kbNoKey)
            + saveLog
            + newLine()
            + *new TMenuItem("~K~ey exchange", cmKeyExchange, kbNoKey)
            + *new TMenuItem("~H~ost key", cmHostKey, kbNoKey)
            + *new TMenuItem("~E~ncryption", cmEncryption, kbNoKey)
            + *new TMenuItem("~D~ata integrity", cmIntegrity, kbNoKey)
            + *new TMenuItem("Co~m~pression", cmCompression, kbNoKey);
        auto &help = *new TSubMenu("~H~elp", kbAltH)
            + *new TMenuItem("~L~icense...", cmLicense, kbNoKey)
            + *new TMenuItem("~A~bout...", cmAbout, kbNoKey);
        return new ProfileMenuBar(rect, session + edit + options + help, edit, saveLog, help);
    }

    static TStatusLine *initStatus(TRect rect)
    {
        rect.a.y = rect.b.y - 1;
        auto &defaultKeys = *new TStatusDef(0, 0xffff)
            + *new TStatusItem("~F2~ SSH", kbF2, cmSsh)
            + *new TStatusItem("~F3~ SFTP", kbF3, cmSftp)
            + *new TStatusItem("~F4~ Load", kbF4, cmLoadProfile)
            + *new TStatusItem("~F6~ Save", kbF6, cmSaveProfile)
            + *new TStatusItem("~F12~ Log", kbF12, cmLog)
            + *new TStatusItem(nullptr, kbF11, cmUploadQueue)
            + *new TStatusItem("~F10~ Menu", kbF10, cmMenu)
            + *new TStatusItem("~Alt-X~ Exit", kbAltX, cmQuit)
            + *new TStatusItem(nullptr, kbAltF3, cmClose);
        const auto fileKeys = [](ushort context, const char *queueLabel) -> TStatusDef & {
            return *new TStatusDef(context, context)
            + *new TStatusItem("~F2~ SSH", kbF2, cmSsh)
            + *new TStatusItem(queueLabel, kbF11, cmUploadQueue)
            + *new TStatusItem("~Ins~ Mark", kbIns, cmMarkFile)
            + *new TStatusItem("~F3~ View", kbF3, cmViewFile)
            + *new TStatusItem("~F4~ Edit", kbF4, cmEditFile)
            + *new TStatusItem("~F5~ Copy", kbF5, cmCopyFile)
            + *new TStatusItem("~F6~ Move", kbF6, cmMoveFile)
            + *new TStatusItem("~F7~ Mkdir", kbF7, cmMakeDirectory)
            + *new TStatusItem("~F8~ Del", kbF8, cmRecycle)
            + *new TStatusItem("~F12~ Log", kbF12, cmLog)
            + *new TStatusItem("~F10~ Close", kbF10, cmCloseFileManager)
            + *new TStatusItem(nullptr, kbAltF3, cmClose)
            + *new TStatusItem(nullptr, kbAltF10, cmMenu)
            + *new TStatusItem(nullptr, kbAltX, cmQuit)
            + *new TStatusItem(nullptr, kbCtrlF7, cmChangeFolder);
        };
        auto &idleFileKeys = fileKeys(fileContext, nullptr);
        auto &activeFileKeys = fileKeys(fileTransferContext, "~F11~ Upload queue");
        auto &terminalKeys = *new TStatusDef(terminalContext, terminalContext)
            + *new TStatusItem("~F2~ SFTP", kbF2, cmSftp)
            + *new TStatusItem("~F1~ Reconnect", kbF1, cmReconnect)
            + *new TStatusItem("~F12~ Log", kbF12, cmLog)
            + *new TStatusItem(nullptr, kbF11, cmUploadQueue)
            + *new TStatusItem("~Alt-F10~ Menu", kbAltF10, cmMenu)
            + *new TStatusItem("~Alt-F3~ Close", kbAltF3, cmClose)
            + *new TStatusItem("~Alt-X~ Exit", kbAltX, cmQuit);
        return new TStatusLine(rect, idleFileKeys + activeFileKeys + terminalKeys + defaultKeys);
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
                if (event.what == evCommand &&
                    (event.message.command == browseCommand() || event.message.command == cmProfileHistory)) {
                    const auto command = event.message.command;
                    clearEvent(event);
                    endModal(command);
                    return;
                }
                TDialog::handleEvent(event);
            }
        };

        auto *pathDialog = new ProfilePathDialog(save ? "Save TOML profile as" : "Load TOML profile");
        const Dialog dialog(pathDialog);
        auto *file = new ProfilePathLine(TRect(16, 2, dialog->size.x - 3, 3), 1024);
        char initial[1024]{};
        (save ? profilePath : lastLoadedProfilePath).u8string().copy(initial, sizeof(initial) - 1);
        file->setData(initial);
        dialog->insert(file);
        dialog->insert(new TLabel(TRect(2, 2, 15, 3), "~F~ile path", file));
        dialog->insert(new TButton(TRect(3, 5, 17, 7), "~B~rowse...",
                                   pathDialog->browseCommand(), bfNormal));
        addButtons(*dialog, save ? "Save" : "Load");
        file->select();
        while (true) {
            const auto command = deskTop->execView(dialog.get());
            if (command == cmProfileHistory) {
                if (!profilePaths.empty())
                    chooseProfilePath(*file);
                file->select();
                continue;
            }
            if (command == pathDialog->browseCommand()) {
                auto *picker = new ProfileBrowser(save ? std::filesystem::path{} :
                                                   std::filesystem::u8path(file->data));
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
                    connectedAddress.clear();
                    profilePath = path;
                    lastLoadedProfilePath = path;
                    restoreNamedProfile = true;
                    restoreFileLogging();
                    applyProfileColors();
                    updateProfileName();
                    addProfilePath(path);
                    rememberLastProfile();
                    logLine("Loaded profile for " + profile.host + " (" + path.filename().u8string() + ")");
                    startConnection(ConnectionMode::terminal);
                }
                return;
            } catch (const std::exception &error) {
                showError(error.what());
            }
        }
    }

    void restoreLastProfile()
    {
        lastLoadedProfilePath = std::filesystem::u8path(appState.lastLoadedProfile);
        if (!appState.lastProfile.empty()) {
            try {
                const auto path = std::filesystem::u8path(appState.lastProfile);
                profile = loadProfile(path);
                profilePath = path;
                if (lastLoadedProfilePath.empty())
                    lastLoadedProfilePath = path;
                restoreNamedProfile = true;
                restoreFileLogging();
                logLine("Restored last profile for " + profile.host + " (" + path.filename().u8string() + ")");
                return;
            } catch (const std::exception &error) {
                logLine(std::string("Could not restore the last profile: ") + error.what());
            }
        }
        profile = appState.lastConnection;
        if (!profile.host.empty())
            logLine("Restored last connection fields for " + profile.host);
    }

    void rememberLastProfile(bool useNamedProfile = true)
    {
        appState.lastConnection.host = profile.host;
        appState.lastConnection.user = profile.user;
        appState.lastConnection.port = profile.port;
        appState.lastConnection.identity = profile.identity;
        appState.lastProfile = useNamedProfile ? profilePath.u8string() : std::string{};
        appState.lastLoadedProfile = lastLoadedProfilePath.u8string();
        appState.profileHistory = profilePaths;
        try {
            persistAppState();
        } catch (const std::exception &error) {
            logLine(std::string("Could not save sshtv.toml: ") + error.what());
        }
    }

    void restoreProfilePaths()
    {
        for (const auto &path : appState.profileHistory) {
            if (profilePaths.size() >= profileHistoryLimit)
                break;
            if (!path.empty() && path.size() <= 1023 &&
                std::find(profilePaths.begin(), profilePaths.end(), path) == profilePaths.end())
                profilePaths.push_back(path);
        }
        if (profilePaths.empty()) {
            if (!lastLoadedProfilePath.empty())
                profilePaths.push_back(lastLoadedProfilePath.u8string());
            if (!profilePath.empty() && profilePath != lastLoadedProfilePath)
                profilePaths.push_back(profilePath.u8string());
        }
    }

    void addProfilePath(const std::filesystem::path &path)
    {
        const auto value = path.u8string();
        if (value.size() > 1023)
            return;
        profilePaths.erase(std::remove(profilePaths.begin(), profilePaths.end(), value), profilePaths.end());
        profilePaths.insert(profilePaths.begin(), value);
        if (profilePaths.size() > profileHistoryLimit)
            profilePaths.pop_back();
    }

    void chooseProfilePath(TInputLine &file)
    {
        const auto origin = deskTop->makeLocal(file.makeGlobal(TPoint{0, 1}));
        const int width = std::min<int>(72, deskTop->size.x);
        const int height = std::min<int>(std::min<int>(profilePaths.size(), 8) + 2, deskTop->size.y);
        if (width < 12 || height < 3)
            return;
        const int x = std::clamp<int>(origin.x, 0, deskTop->size.x - width);
        const int y = std::clamp<int>(origin.y, 0, deskTop->size.y - height);
        auto *popup = new ProfileHistoryPopup(TRect(x, y, x + width, y + height), profilePaths);
        const Dialog owner(popup);
        if (deskTop->execView(popup) == cmOK) {
            const auto &selected = profilePaths.at(popup->selection());
            char value[1024]{};
            selected.copy(value, static_cast<size_t>(file.maxLen));
            file.setData(value);
        }
    }

    void writeProfile(const std::filesystem::path &path)
    {
        std::error_code error;
        if (path == appStatePath || std::filesystem::equivalent(path, appStatePath, error))
            throw std::runtime_error("Choose a different name. sshtv.toml stores application settings.");
        saveProfile(path, profile);
        for (const auto &item : connections) {
            if (auto connection = item.lock(); connection && sameServer(connection->profile, profile) &&
                (connection->profilePath.empty() || connection->profilePath == profilePath))
                connection->profilePath = path;
        }
        profilePath = path;
        restoreNamedProfile = true;
        updateProfileName();
        addProfilePath(path);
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

    void openSshTerminal()
    {
        auto current = activeConnection();
        const auto *window = deskTop->current;
        if (!window || !current ||
            std::find(current->fileManagers.begin(), current->fileManagers.end(), window) ==
                current->fileManagers.end()) {
            startConnection(ConnectionMode::terminal);
            return;
        }
        if (pending.valid() || completing)
            return;
        pendingProfile = current->profile;
        pendingProfilePath = current->profilePath;
        pendingPassword = current->password;
        pendingMode = ConnectionMode::additional;
        pending = std::async(std::launch::async, connectTo, pendingProfile);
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
        if (!sameEndpoint)
            connectedAddress.clear();
        updateProfileName();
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
        auto password = previous->password;
        if (!authenticateSshKeyOrNone(session.get()) &&
            !authenticateWithPrompts(session.get(), &password, previous->password))
            return;

        // Old file-manager and editor windows retain their original SSH session.
        auto next = std::make_shared<InteractiveConnection>(
            std::move(session), previous->profile, previous->profilePath);
        connections.emplace_back(next);
        reconnectTerminal(*previous->terminal, next);
        next->password = std::move(password);
        previous->password.reset();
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
            std::shared_ptr<const SshPassword> password;
            if (pendingMode == ConnectionMode::reconnect) {
                finishReconnect(std::move(session));
            } else if (verifyHost(session.get()) && signIn(session.get(), password)) {
                const auto address = pendingMode == ConnectionMode::terminal ?
                    sshConnectionAddress(session.get(), pendingProfile) : std::string{};
                auto bounds = deskTop->getExtent();
                TWindow *window = nullptr;
                const char *message = nullptr;
                switch (pendingMode) {
                    case ConnectionMode::additional:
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
                    if (!address.empty()) {
                        connectedAddress = address;
                        updateProfileName();
                    }
                    logLine(message);
                }
            } else {
                logLine("Connection cancelled");
            }
        } catch (const std::exception &error) {
            showError(error.what());
        }
        reconnectTarget.reset();
        pendingPassword.reset();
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
        const auto currentPath = restoreNamedProfile ? profilePath : std::filesystem::path{};
        if (connection->profilePath == currentPath && sameServer(connection->profile, profile))
            connection->profile.sftpStart = profile.sftpStart;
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

    bool signIn(ssh_session session, std::shared_ptr<const SshPassword> &password)
    {
        if (pendingMode == ConnectionMode::additional) {
            password = pendingPassword;
            return authenticateSshKeyOrNone(session) ||
                   authenticateWithPrompts(session, &password, pendingPassword);
        }
        return authenticate(session, pendingMode == ConnectionMode::terminal ? &password : nullptr);
    }

    bool authenticate(ssh_session session, std::shared_ptr<const SshPassword> *savedPassword)
    {
        if (authenticateSshKeyOrNone(session))
            return true;
        if (!(ssh_userauth_list(session, nullptr) & (SSH_AUTH_METHOD_PASSWORD | SSH_AUTH_METHOD_INTERACTIVE)))
            throw std::runtime_error("SSH authentication requires an available private key or password. "
                                     "This server does not offer password sign-in.");

        const auto &identity = pendingProfile.identity;
        if (!identity.empty() && identity.compare(0, 7, "pkcs11:") != 0) {
            auto path = std::filesystem::u8path(identity);
            if (identity.front() == '~' || identity.find('%') != identity.npos) {
                char *expanded = nullptr;
                if (ssh_options_get(session, SSH_OPTIONS_IDENTITY, &expanded) == SSH_OK && expanded) {
                    const std::unique_ptr<char, decltype(&ssh_string_free_char)> resolved(
                        expanded, ssh_string_free_char);
                    path = std::filesystem::u8path(resolved.get());
                }
            }
            std::error_code error;
            if (!std::filesystem::is_regular_file(path, error))
                showError("Private key file could not be found or accessed. Continue with SSH sign-in.");
        }
        return authenticateWithPrompts(session, savedPassword);
    }

    static std::shared_ptr<const SshPassword> copyPassword(const char *answer)
    {
        auto saved = std::make_shared<SshPassword>();
        std::copy_n(answer, std::char_traits<char>::length(answer) + 1, saved->value);
        return saved;
    }

    bool authenticateWithPrompts(ssh_session session, std::shared_ptr<const SshPassword> *savedPassword,
                                 const std::shared_ptr<const SshPassword> &cached = {})
    {
        const int methods = ssh_userauth_list(session, nullptr);
        if (methods & SSH_AUTH_METHOD_PASSWORD) {
            if (cached) {
                const int result = ssh_userauth_password(session, nullptr, cached->value);
                if (result == SSH_AUTH_SUCCESS)
                    return true;
                if (result == SSH_AUTH_ERROR)
                    sshFailure(session, "SSH authentication failed");
                if (result == SSH_AUTH_PARTIAL)
                    return authenticateInteractive(session, savedPassword);
                showError("The server rejected the previous password.");
            }

            auto dialog = makeDialog(57, 8, "SSH authentication");
            auto *password = addField(*dialog, 2, "~P~assword", 511, {}, true);
            addButtons(*dialog, "Sign in");
            password->select();
            while (deskTop->execView(dialog.get()) == cmOK) {
                const int result = ssh_userauth_password(session, nullptr, password->data);
                if (result == SSH_AUTH_SUCCESS) {
                    if (savedPassword)
                        *savedPassword = copyPassword(password->data);
                    return true;
                }
                if (result == SSH_AUTH_ERROR)
                    sshFailure(session, "SSH authentication failed");
                if (result == SSH_AUTH_PARTIAL)
                    return authenticateInteractive(session, savedPassword);
                std::fill_n(password->data, password->maxLen + 1, '\0');
                password->selectAll(True);
                showError("The server rejected the password.");
            }
            return false;
        }
        return authenticateInteractive(session, savedPassword, cached);
    }

    bool authenticateInteractive(ssh_session session, std::shared_ptr<const SshPassword> *savedPassword,
                                 std::shared_ptr<const SshPassword> cached = {})
    {
        if (!(ssh_userauth_list(session, nullptr) & SSH_AUTH_METHOD_INTERACTIVE))
            throw std::runtime_error("This server does not offer keyboard-interactive sign-in.");

        while (true) {
            std::shared_ptr<const SshPassword> password;
            int answered = 0;
            int rounds = 0;
            int result = ssh_userauth_kbdint(session, nullptr, nullptr);
            while (result == SSH_AUTH_INFO) {
                if (++rounds > 32)
                    throw std::runtime_error("The server sent too many keyboard-interactive prompts.");
                const int count = ssh_userauth_kbdint_getnprompts(session);
                if (count < 0)
                    sshFailure(session, "Could not read keyboard-interactive prompts");
                const auto *instruction = ssh_userauth_kbdint_getinstruction(session);
                for (int index = 0; index < count; ++index) {
                    char echo = 0;
                    const auto *prompt = ssh_userauth_kbdint_getprompt(session, index, &echo);
                    if (!prompt)
                        sshFailure(session, "Could not read a keyboard-interactive prompt");
                    const bool passwordPrompt = count == 1 && answered == 0 && !echo &&
                                                isSshPasswordPrompt(prompt);
                    std::shared_ptr<const SshPassword> answer;
                    if (passwordPrompt && cached) {
                        answer = std::exchange(cached, {});
                    } else {
                        auto dialog = makeDialog(68, 12, "SSH authentication");
                        auto challenge = displayText(prompt);
                        if (index == 0 && instruction && *instruction)
                            challenge += "\n\n" + displayText(instruction);
                        dialog->insert(new TStaticText(TRect(3, 2, 65, 7), challenge.c_str()));
                        auto *input = addField(*dialog, 7, "~A~nswer", 511, {}, !echo);
                        addButtons(*dialog, "Continue");
                        input->select();
                        if (deskTop->execView(dialog.get()) != cmOK)
                            return false;
                        answer = copyPassword(input->data);
                    }
                    if (passwordPrompt)
                        password = answer;
                    if (ssh_userauth_kbdint_setanswer(session, index, answer->value) != SSH_OK)
                        sshFailure(session, "Could not submit the keyboard-interactive response");
                    ++answered;
                }
                result = ssh_userauth_kbdint(session, nullptr, nullptr);
            }
            if (result == SSH_AUTH_SUCCESS) {
                if (savedPassword && answered == 1 && password)
                    *savedPassword = std::move(password);
                return true;
            }
            if (result == SSH_AUTH_ERROR)
                sshFailure(session, "SSH keyboard-interactive authentication failed");
            if (result != SSH_AUTH_DENIED || answered == 0)
                throw std::runtime_error("SSH keyboard-interactive authentication could not be completed.");
            showError(answered == 1 && password ? "The server rejected the password." :
                                                   "The server rejected the keyboard-interactive responses.");
        }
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

    void updateProfileName()
    {
        static_cast<ProfileMenuBar *>(menuBar)->setProfile(
            restoreNamedProfile ? profilePath : std::filesystem::path{}, connectedAddress);
    }

    void applyStartupColorDefaults()
    {
        static constexpr std::pair<std::string_view, unsigned char> defaults[] = {
            {"dialog_button", 48},
            {"dialog_button_shortcut", 62},
            {"dialog_default_button", 59},
            {"dialog_focused_button", 63},
            {"dialog_input_selection", 95},
            {"dialog_list_focus", 31},
            {"menu_selected", 48},
            {"menu_selected_disabled", 56},
            {"menu_selected_shortcut", 52},
        };
        for (size_t i = 0; i < paletteFields.size(); ++i)
            for (const auto &[name, value] : defaults)
                if (name == paletteFields[i].name && !profile.colors[i])
                    profile.colors[i] = value;
    }

    void applyProfileColors()
    {
        auto &palette = getPalette();
        palette = defaultPalette;
        for (size_t i = 0; i < paletteFields.size(); ++i)
            if (profile.colors[i])
                palette[paletteFields[i].index] = *profile.colors[i];
        redraw();
    }

    void restoreFileLogging()
    {
        static_cast<ProfileMenuBar *>(menuBar)->setSaveLogChecked(profile.saveLogToFile);
        try {
            configureFileLog(profile.saveLogToFile);
        } catch (const std::exception &error) {
            logLine(error.what());
        }
    }

    void persistOptions()
    {
        if (restoreNamedProfile && !profilePath.empty())
            saveProfileOptions(profilePath, profile);
    }

    void editFileManagerOptions()
    {
        auto dialog = makeDialog(65, 12, "File manager options");
        auto *local = addField(*dialog, 3, nullptr, 1023, profile.sftpStart.local);
        auto *remote = addField(*dialog, 6, nullptr, 1023, profile.sftpStart.remote);
        dialog->insert(new TLabel(TRect(3, 2, 62, 3), "Local initial directory", local));
        dialog->insert(new TLabel(TRect(3, 5, 62, 6), "Remote initial directory", remote));
        dialog->insert(new TStaticText(TRect(3, 8, 62, 9), "Leave empty to use the last directory."));
        addButtons(*dialog, "OK");
        local->select();
        while (deskTop->execView(dialog.get()) == cmOK) {
            SftpDirectories value{local->data, remote->data};
            if (!value.local.empty() && !std::filesystem::u8path(value.local).is_absolute()) {
                showError("Enter an absolute local directory path.");
                local->select();
                continue;
            }
            if (!value.remote.empty() && value.remote.front() != '/') {
                showError("Enter an absolute remote directory path.");
                remote->select();
                continue;
            }

            auto previous = std::exchange(profile.sftpStart, std::move(value));
            try {
                persistOptions();
            } catch (...) {
                profile.sftpStart = std::move(previous);
                throw;
            }
            return;
        }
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
                *new TColorItem("Default button", 42) + *new TColorItem("Focused button", 43) +
                *new TColorItem("Disabled button", 44) + *new TColorItem("Button shortcut", 45) +
                *new TColorItem("Input", 50) + *new TColorItem("Input selection", 51) +
                *new TColorItem("List focus", 58) +
                *new TColorItem("List selection", 59));
        auto *dialog = new TColorDialog(static_cast<TPalette *>(nullptr), &groups);
        if (validView(dialog)) {
            dialog->setData(&getPalette());
            const bool accepted = deskTop->execView(dialog) == cmOK;
            if (accepted) {
                const auto &palette = *dialog->pal;
                for (size_t i = 0; i < paletteFields.size(); ++i) {
                    const int index = paletteFields[i].index;
                    if (palette[index] == defaultPalette[index])
                        profile.colors[i].reset();
                    else
                        profile.colors[i] = palette[index].toBIOS();
                }
                applyProfileColors();
            }
            destroy(dialog);
            if (accepted)
                persistOptions();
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
    if (fileLog.is_open()) {
        fileLog << activity.back() << '\n' << std::flush;
        if (!fileLog) {
            fileLog.close();
            logLine("Could not write to bitwise-sshtv.log.");
        }
    }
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
    restoreAppState();
#ifdef _WIN32
    if (std::getenv("WT_SESSION") && !std::getenv("COLORTERM"))
        _putenv_s("COLORTERM", "truecolor");
    const ConsoleGreen consoleGreen;
    restoreConsoleGeometry();
#endif
    if (ssh_init() != SSH_OK)
        return 1;
    {
        ClientApplication app;
        app.run();
#ifdef _WIN32
        rememberConsoleGeometry(app.size, true);
#endif
    }
    ssh_finalize();
}
