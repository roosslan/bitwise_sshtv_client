#define Uses_TClipboard
#include "ui.h"

#include <vterm.h>
#include <libssh/callbacks.h>
#include <algorithm>
#include <array>
#include <deque>
#include <vector>
#include <stdexcept>
#include <utility>

namespace {

struct ChannelDeleter {
    void operator()(ssh_channel channel) const { ssh_channel_free(channel); }
};
using Channel = std::unique_ptr<ssh_channel_struct, ChannelDeleter>;
using Emulator = std::unique_ptr<VTerm, decltype(&vterm_free)>;

TColor rgb(VTermScreen *screen, VTermColor color, bool foreground = false)
{
    vterm_screen_convert_color_to_rgb(screen, &color);
    if (foreground && color.rgb.red == 0 && color.rgb.green != 0 && color.rgb.blue == 0)
        return TColorRGB(0, 255, 0);
    if (foreground && ((color.rgb.red == 22 && color.rgb.green == 198 && color.rgb.blue == 12) ||
                       (color.rgb.red == 21 && color.rgb.green == 197 && color.rgb.blue == 13)))
        return TColorRGB(0, 255, 0);
    return TColorRGB(color.rgb.red, color.rgb.green, color.rgb.blue);
}

void appendUtf8(std::string &text, uint32_t ch)
{
    if (ch <= 0x7f) {
        text += static_cast<char>(ch);
        return;
    }
    const int count = ch <= 0x7ff ? 2 : ch <= 0xffff ? 3 : 4;
    text += static_cast<char>((count == 2 ? 0xc0 : count == 3 ? 0xe0 : 0xf0) |
                              (ch >> (6 * (count - 1))));
    for (int i = count - 2; i >= 0; --i)
        text += static_cast<char>(0x80 | ((ch >> (6 * i)) & 0x3f));
}

VTermKey terminalKey(ushort key)
{
    switch (key) {
        case kbEnter: return VTERM_KEY_ENTER;
        case kbTab: case kbShiftTab: return VTERM_KEY_TAB;
        case kbBack: return VTERM_KEY_BACKSPACE;
        case kbEsc: return VTERM_KEY_ESCAPE;
        case kbUp: return VTERM_KEY_UP;
        case kbDown: return VTERM_KEY_DOWN;
        case kbLeft: return VTERM_KEY_LEFT;
        case kbRight: return VTERM_KEY_RIGHT;
        case kbHome: return VTERM_KEY_HOME;
        case kbEnd: return VTERM_KEY_END;
        case kbIns: return VTERM_KEY_INS;
        case kbDel: return VTERM_KEY_DEL;
        case kbPgUp: return VTERM_KEY_PAGEUP;
        case kbPgDn: return VTERM_KEY_PAGEDOWN;
        default: return VTERM_KEY_NONE;
    }
}

std::string editCommand(const std::string &path)
{
    std::string command = "vi '";
    for (char ch : path) {
        if (ch == '\'')
            command += "'\\''";
        else
            command += ch;
    }
    command += '\'';
    return command;
}

class TerminalView : public TView {
public:
    TerminalView(TRect bounds, std::shared_ptr<InteractiveConnection> connection,
                 const std::string &editPath) :
        TView(bounds), connection(std::move(connection)), editor(!editPath.empty()),
        terminal(vterm_new(std::max(1, size.y), std::max(1, size.x)), vterm_free)
    {
        ssh_callbacks_init(&channelCallbacks);
        channelCallbacks.userdata = this;
        channelCallbacks.channel_exit_status_function = recordExitStatus;
        channel = openChannel(*this->connection, editPath);
        if (!terminal)
            throw std::runtime_error("Could not allocate the terminal emulator.");

        options |= ofSelectable | ofFirstClick;
        growMode = gfGrowHiX | gfGrowHiY;
        eventMask |= evBroadcast | evMouseWheel | evMouseMove;
        vterm_set_utf8(terminal.get(), 1);
        screen = vterm_obtain_screen(terminal.get());
        vterm_screen_enable_altscreen(screen, 1);
        VTermColor fg{}, bg{};
        vterm_color_rgb(&fg, 0, 255, 0);
        vterm_color_rgb(&bg, 0, 0, 0);
        vterm_screen_set_default_colors(screen, &fg, &bg);
        // Shell prompts can request ANSI green (SGR 32) explicitly.
        constexpr int ansiGreen = 2;
        constexpr int ansiBrightGreen = 10;
        vterm_state_set_palette_color(vterm_obtain_state(terminal.get()), ansiGreen, &fg);
        vterm_state_set_palette_color(vterm_obtain_state(terminal.get()), ansiBrightGreen, &fg);
        VTermScreenCallbacks const static callbacks{
            nullptr, nullptr, nullptr, setTerminalProperty, nullptr, nullptr,
            pushHistoryLine, popHistoryLine, clearHistory};
        vterm_screen_set_callbacks(screen, &callbacks, this);
        vterm_screen_reset(screen, 1);
        vterm_output_set_callback(terminal.get(), appendOutput, this);
        if (!editor) {
            ssh_set_blocking(session(), 0);
            this->connection->shellOpen = true;
        }
        showCursor();
    }

    ~TerminalView() override
    {
        const std::lock_guard<std::mutex> lock(connection->io);
        if (!editor) {
            connection->shellOpen = false;
            connection->terminal = nullptr;
            connection->password.reset();
        }
        channel.reset();
    }

    void reconnect(std::shared_ptr<InteractiveConnection> next)
    {
        receivedExitStatus = false;
        auto opened = openChannel(*next, {});
        auto *window = connection->terminal;
        connection->terminal = nullptr;
        connection = std::move(next);
        channel = std::move(opened);
        connection->terminal = window;
        connection->shellOpen = true;
        ssh_set_blocking(session(), 0);
        closed = false;
        mouseTracking = false;
        needsResize = false;
        outbound.clear();
        selectionStart = selectionEnd = -1;
        constexpr std::string_view message = "\r\n[SSH reconnected]\r\n";
        vterm_input_write(terminal.get(), message.data(), message.size());
        showCursor();
        drawView();
    }

    void changeBounds(const TRect &bounds) override
    {
        selectionStart = selectionEnd = -1;
        TView::changeBounds(bounds);
        vterm_set_size(terminal.get(), std::max(1, size.y), std::max(1, size.x));
        scrollOffset = std::min(scrollOffset, static_cast<int>(history.size()));
        needsResize = true;
    }

    void draw() override
    {
        TDrawBuffer row;
        const TColorAttr fallback(TColorRGB(0, 255, 0), TColorRGB(0, 0, 0));
        const auto range = std::minmax(selectionStart, selectionEnd);
        for (int y = 0; y < size.y; ++y) {
            row.moveChar(0, ' ', fallback, size.x);
            for (int x = 0; x < size.x; ++x) {
                VTermScreenCell cell{};
                const int index = (firstVisibleRow() + y) * size.x + x;
                const bool selected = index >= range.first && index <= range.second;
                if (!displayCell(y, x, cell)) {
                    if (selected)
                        row.putAttribute(x, TColorAttr(TColorRGB(0, 0, 0), TColorRGB(192, 192, 192)));
                    continue;
                }
                if (cell.chars[0] == UINT32_MAX)
                    continue;
                if (cell.attrs.reverse)
                    std::swap(cell.fg, cell.bg);
                auto fg = rgb(screen, cell.fg, true);
                auto bg = rgb(screen, cell.bg);
                if (selected) {
                    fg = TColorRGB(0, 0, 0);
                    bg = TColorRGB(192, 192, 192);
                }
                ushort style = 0;
                if (cell.attrs.bold) style |= slBold;
                if (cell.attrs.italic) style |= slItalic;
                if (cell.attrs.underline) style |= slUnderline;
                if (cell.attrs.blink) style |= slBlink;
                if (cell.attrs.strike) style |= slStrike;
                const TColorAttr color(fg, bg, style);
                std::string glyph;
                for (auto ch : cell.chars) {
                    if (ch == 0)
                        break;
                    appendUtf8(glyph, ch);
                }
                if (glyph.empty())
                    row.putAttribute(x, color);
                else
                    row.moveStr(x, glyph, color, size.x - x);
            }
            writeLine(0, y, size.x, 1, row);
        }
        VTermPos cursor{};
        vterm_state_get_cursorpos(vterm_obtain_state(terminal.get()), &cursor);
        setCursor(cursor.col, cursor.row);
        if (closed || scrollOffset || !cursorVisible)
            hideCursor();
        else
            showCursor();
    }

    void addEditCommands(TCommandSet &commands) const
    {
        if (selectionStart >= 0)
            commands += cmCopy;
        if (!closed)
            commands += cmPaste;
        if (size.x > 0 && size.y > 0)
            commands += cmSelectAllText;
    }

    void handleEvent(TEvent &event) override
    {
        TView::handleEvent(event);
        if (event.what == evCommand) {
            switch (event.message.command) {
            case cmCopy:
                if (selectionStart >= 0)
                    copySelection();
                break;
            case cmPaste:
                if (!closed)
                    TClipboard::requestText();
                break;
            case cmSelectAllText: {
                if (size.x <= 0 || size.y <= 0)
                    return;
                const int historyRows = static_cast<int>(history.size());
                selectionStart = alternateScreen ? historyRows * size.x : 0;
                selectionEnd = (historyRows + size.y) * size.x - 1;
                drawView();
                break;
            }
            default:
                return;
            }
            clearEvent(event);
            return;
        }
        if (event.what == evBroadcast && event.message.command == cmTimerExpired) {
            if (dragAnchor >= 0)
                updateSelectionDrag(true);
            else
                pump();
            return;
        }
        if ((event.what & evMouse) && mouseTracking && !closed && !scrollOffset &&
            !(event.mouse.controlKeyState & kbShift) && mouseInView(event.mouse.where)) {
            forwardMouse(event);
            return;
        }
        if (event.what == evMouseDown && (event.mouse.buttons & mbLeftButton)) {
            selectWithMouse(event);
            return;
        }
        if (event.what == evMouseDown && (event.mouse.buttons & mbRightButton)) {
            if (!closed)
                TClipboard::requestText();
            clearEvent(event);
            return;
        }
        if (event.what == evMouseWheel && mouseInView(event.mouse.where)) {
            if (event.mouse.wheel == mwUp || event.mouse.wheel == mwDown) {
                scrollHistory(event.mouse.wheel == mwUp ? 3 : -3);
                clearEvent(event);
            }
            return;
        }
        if (event.what != evKeyDown)
            return;

        const auto &key = event.keyDown;
        if ((key.controlKeyState & kbShift) && (key.keyCode == kbPgUp || key.keyCode == kbPgDn)) {
            const int page = std::max(1, size.y - 1);
            scrollHistory(key.keyCode == kbPgUp ? page : -page);
            clearEvent(event);
            return;
        }
        if (closed)
            return;
        if (key.controlKeyState & kbPaste) {
            pasteInput(event);
            return;
        }
        const TKey hotkey(key.keyCode, key.controlKeyState);
        if (hotkey == kbShiftIns || hotkey == kbCtrlV) {
            TClipboard::requestText();
            clearEvent(event);
            return;
        }
        const bool ctrlLeft = hotkey == kbCtrlLeft;
        const bool ctrlRight = hotkey == kbCtrlRight;
        auto code = terminalKey(ctrlLeft ? kbLeft : ctrlRight ? kbRight : key.keyCode);
        static constexpr std::array<ushort, 12> functionKeys{
            kbF1, kbF2, kbF3, kbF4, kbF5, kbF6, kbF7, kbF8, kbF9, kbF10, kbF11, kbF12};
        const auto fn = std::find(functionKeys.begin(), functionKeys.end(), key.keyCode);
        if (fn != functionKeys.end())
            code = static_cast<VTermKey>(VTERM_KEY_FUNCTION(1 + (fn - functionKeys.begin())));

        if (code != VTERM_KEY_NONE) {
            const auto modifier = ctrlLeft || ctrlRight ? VTERM_MOD_CTRL :
                key.keyCode == kbShiftTab ? VTERM_MOD_SHIFT : VTERM_MOD_NONE;
            vterm_keyboard_key(terminal.get(), code, modifier);
        } else if (key.textLength)
            outbound.append(key.text, key.textLength);
        else if (key.charScan.charCode > 0 && key.charScan.charCode < 32)
            outbound.push_back(static_cast<char>(key.charScan.charCode));
        else
            return;
        returnToLiveOutput();
        clearEvent(event);
    }

private:
    VTermModifier moveRemoteMouse(const MouseEventType &mouse)
    {
        const auto local = makeLocal(mouse.where);
        const auto keys = mouse.controlKeyState;
        const auto modifiers = static_cast<VTermModifier>(
            (keys & kbShift ? VTERM_MOD_SHIFT : 0) |
            (keys & kbAltShift ? VTERM_MOD_ALT : 0) |
            (keys & kbCtrlShift ? VTERM_MOD_CTRL : 0));
        vterm_mouse_move(terminal.get(), std::clamp<int>(local.y, 0, std::max(0, size.y - 1)),
                         std::clamp<int>(local.x, 0, std::max(0, size.x - 1)), modifiers);
        return modifiers;
    }

    void forwardMouse(TEvent &event)
    {
        auto modifiers = moveRemoteMouse(event.mouse);
        if (event.what == evMouseWheel) {
            const int button = event.mouse.wheel == mwUp ? 4 : event.mouse.wheel == mwDown ? 5 :
                               event.mouse.wheel == mwLeft ? 6 : event.mouse.wheel == mwRight ? 7 : 0;
            if (button)
                vterm_mouse_button(terminal.get(), button, true, modifiers);
        } else if (event.what == evMouseDown) {
            constexpr uchar buttons[]{mbLeftButton, mbMiddleButton, mbRightButton};
            const auto pressed = event.mouse.buttons;
            for (int i = 0; i < 3; ++i)
                if (pressed & buttons[i])
                    vterm_mouse_button(terminal.get(), i + 1, true, modifiers);
            // Track the release even if the pointer leaves the SSH view.
            while (mouseEvent(event, evMouseMove))
                moveRemoteMouse(event.mouse);
            modifiers = moveRemoteMouse(event.mouse);
            for (int i = 0; i < 3; ++i)
                if (pressed & buttons[i])
                    vterm_mouse_button(terminal.get(), i + 1, false, modifiers);
        }
        clearEvent(event);
    }

    void returnToLiveOutput()
    {
        if (scrollOffset) {
            scrollHistory(-scrollOffset);
        } else if (selectionStart >= 0) {
            selectionStart = selectionEnd = -1;
            drawView();
        }
    }

    void pasteInput(TEvent &event)
    {
        // Turbo Vision delivers clipboard text as consecutive kbPaste events.
        // Keep the entire paste inside one bracketed-paste sequence.
        vterm_keyboard_start_paste(terminal.get());
        TEvent next = event;
        do {
            const auto &key = next.keyDown;
            for (size_t i = 0; i < key.textLength; ++i) {
                const auto ch = static_cast<unsigned char>(key.text[i]);
                if ((ch >= 0x20 && ch != 0x7f) || ch == '\n' || ch == '\t')
                    outbound += static_cast<char>(ch);
            }
            next.getKeyEvent();
        } while (next.what == evKeyDown && (next.keyDown.controlKeyState & kbPaste));
        vterm_keyboard_end_paste(terminal.get());
        if (next.what != evNothing)
            putEvent(next);
        returnToLiveOutput();
        clearEvent(event);
    }

    std::shared_ptr<InteractiveConnection> connection;
    bool editor;
    ssh_channel_callbacks_struct channelCallbacks{};
    bool receivedExitStatus = false;
    Channel channel;
    ssh_session session() const { return connection->session.get(); }
    Emulator terminal;
    VTermScreen *screen = nullptr;
    std::string outbound;
    bool closed = false;
    bool needsResize = false;
    std::deque<std::vector<VTermScreenCell>> history;
    int scrollOffset = 0;
    bool alternateScreen = false;
    bool mouseTracking = false;
    bool cursorVisible = true;
    int selectionStart = -1;
    int selectionEnd = -1;
    int dragAnchor = -1;
    TPoint dragPoint{};

    int selectionIndex(TPoint where)
    {
        const auto local = makeLocal(where);
        const int row = std::clamp<int>(local.y, 0, size.y - 1);
        int column = std::clamp<int>(local.x, 0, size.x - 1);
        VTermScreenCell cell{};
        while (column > 0 && displayCell(row, column, cell) && cell.chars[0] == UINT32_MAX)
            --column;
        return (firstVisibleRow() + row) * size.x + column;
    }

    void selectWithMouse(TEvent &event)
    {
        dragPoint = event.mouse.where;
        dragAnchor = selectionIndex(dragPoint);
        selectionStart = selectionEnd = -1;
        drawView();
        while (event.what != evMouseUp) {
            mouseEvent(event, evMouseMove);
            dragPoint = event.mouse.where;
            updateSelectionDrag(false);
        }
        dragAnchor = -1;
        if (selectionStart >= 0)
            copySelection();
        clearEvent(event);
    }

    void updateSelectionDrag(bool autoScroll)
    {
        const int previousOffset = scrollOffset;
        if (autoScroll && selectionStart >= 0 && !alternateScreen) {
            const int row = makeLocal(dragPoint).y;
            if (row <= 0)
                scrollOffset = std::min(scrollOffset + 1, static_cast<int>(history.size()));
            else if (row >= size.y - 1)
                scrollOffset = std::max(0, scrollOffset - 1);
        }
        const int end = selectionIndex(dragPoint);
        if (end != dragAnchor || selectionStart >= 0) {
            const bool changed = selectionStart != dragAnchor || selectionEnd != end;
            selectionStart = dragAnchor;
            selectionEnd = end;
            if (changed || scrollOffset != previousOffset)
                drawView();
        }
    }

    void copySelection()
    {
        const auto range = std::minmax(selectionStart, selectionEnd);
        std::string text;
        size_t rowStart = 0;
        for (int index = range.first; index <= range.second; ++index) {
            const int column = index % size.x;
            VTermScreenCell cell{};
            if (!bufferCell(index / size.x, column, cell) || cell.chars[0] == 0) {
                text += ' ';
            } else if (cell.chars[0] != UINT32_MAX) {
                for (auto ch : cell.chars) {
                    if (ch == 0)
                        break;
                    appendUtf8(text, ch);
                }
            }
            if (column == size.x - 1 || index == range.second) {
                while (text.size() > rowStart && text.back() == ' ')
                    text.pop_back();
                if (index != range.second)
                    text += '\n';
                rowStart = text.size();
            }
        }
        if (!text.empty())
            TClipboard::setText(text);
    }

    void scrollHistory(int lines)
    {
        if (alternateScreen)
            return;
        const auto offset = std::clamp(scrollOffset + lines, 0, static_cast<int>(history.size()));
        if (offset != scrollOffset) {
            scrollOffset = offset;
            selectionStart = selectionEnd = -1;
            drawView();
        }
    }

    int firstVisibleRow() const
    {
        return static_cast<int>(history.size()) - scrollOffset;
    }

    bool displayCell(int row, int column, VTermScreenCell &cell)
    {
        return bufferCell(firstVisibleRow() + row, column, cell);
    }

    bool bufferCell(int row, int column, VTermScreenCell &cell)
    {
        const int historyRows = static_cast<int>(history.size());
        if (row >= historyRows)
            return vterm_screen_get_cell(screen, {row - historyRows, column}, &cell);
        const auto &line = history[row];
        if (static_cast<size_t>(column) >= line.size())
            return false;
        cell = line[column];
        return true;
    }

    static int setTerminalProperty(VTermProp property, VTermValue *value, void *user)
    {
        auto &view = *static_cast<TerminalView *>(user);
        if (property == VTERM_PROP_ALTSCREEN) {
            view.alternateScreen = value->boolean;
            view.scrollOffset = 0;
        } else if (property == VTERM_PROP_CURSORVISIBLE) {
            view.cursorVisible = value->boolean;
        } else if (property == VTERM_PROP_MOUSE) {
            view.mouseTracking = value->number != VTERM_PROP_MOUSE_NONE;
        }
        return 1;
    }

    static int pushHistoryLine(int columns, const VTermScreenCell *cells, void *user)
    {
        constexpr size_t historyLimit = 5000;
        auto &view = *static_cast<TerminalView *>(user);
        view.history.emplace_back(cells, cells + columns);
        if (view.history.size() > historyLimit)
            view.history.pop_front();
        if (view.scrollOffset)
            view.scrollOffset = std::min(view.scrollOffset + 1, static_cast<int>(view.history.size()));
        return 1;
    }

    static int popHistoryLine(int columns, VTermScreenCell *cells, void *user)
    {
        auto &view = *static_cast<TerminalView *>(user);
        if (view.history.empty())
            return 0;
        const auto &line = view.history.back();
        const auto copied = std::min(static_cast<size_t>(columns), line.size());
        std::copy_n(line.begin(), copied, cells);
        VTermScreenCell blank{};
        blank.width = 1;
        vterm_state_get_default_colors(vterm_obtain_state(view.terminal.get()), &blank.fg, &blank.bg);
        std::fill(cells + copied, cells + columns, blank);
        view.history.pop_back();
        return 1;
    }

    static int clearHistory(void *user)
    {
        auto &view = *static_cast<TerminalView *>(user);
        view.history.clear();
        view.scrollOffset = 0;
        return 1;
    }

    Channel openChannel(InteractiveConnection &target, const std::string &editPath)
    {
        BlockingSsh blocking(target);
        auto ssh = target.session.get();
        Channel opened(ssh_channel_new(ssh));
        if (!opened || ssh_set_channel_callbacks(opened.get(), &channelCallbacks) != SSH_OK ||
            ssh_channel_open_session(opened.get()) != SSH_OK ||
            ssh_channel_request_pty_size(opened.get(), "xterm-256color", size.x, size.y) != SSH_OK ||
            (editor ? ssh_channel_request_exec(opened.get(), editCommand(editPath).c_str()) :
                      ssh_channel_request_shell(opened.get())) != SSH_OK)
            sshFailure(ssh, editor ? "Could not start remote vi" : "Could not open the SSH shell");
        return opened;
    }

    static void recordExitStatus(ssh_session, ssh_channel, int, void *user)
    {
        static_cast<TerminalView *>(user)->receivedExitStatus = true;
    }

    static void appendOutput(const char *text, size_t length, void *self)
    {
        static_cast<TerminalView *>(self)->outbound.append(text, length);
    }

    void finish(const char *reason)
    {
        closed = true;
        channel.reset();
        outbound.clear();
        if (!editor)
            connection->shellOpen = false;
        if (!editor && receivedExitStatus) {
            connection->shellExited = true;
            logLine("SSH shell exited");
            return;
        }
        hideCursor();
        vterm_input_write(terminal.get(), reason, std::char_traits<char>::length(reason));
        logLine(reason + 2);
    }

    void pump()
    {
        if (closed)
            return;
        const std::unique_lock<std::mutex> lock(connection->io, std::try_to_lock);
        if (!lock)
            return;
        if (needsResize && size.x > 0 && size.y > 0)
            needsResize = ssh_channel_change_pty_size(channel.get(), size.x, size.y) == SSH_AGAIN;

        if (!outbound.empty()) {
            const int sent = ssh_channel_write(channel.get(), outbound.data(),
                                               std::min<size_t>(outbound.size(), 4096));
            if (sent > 0)
                outbound.erase(0, sent);
            else if (sent == SSH_ERROR)
                finish("\r\n[SSH write failed]");
        }

        bool changed = closed;
        char data[4096];
        for (int i = 0; i < 16 && !closed; ++i) {
            int read = ssh_channel_read_nonblocking(channel.get(), data, sizeof(data), 0);
            if (read == 0 || read == SSH_AGAIN)
                read = ssh_channel_read_nonblocking(channel.get(), data, sizeof(data), 1);
            if (read > 0) {
                selectionStart = selectionEnd = -1;
                vterm_input_write(terminal.get(), data, read);
                changed = true;
            } else {
                if (read == SSH_ERROR || ssh_channel_is_eof(channel.get()) ||
                    !ssh_is_connected(session())) {
                    finish("\r\n[SSH session closed]");
                    changed = true;
                }
                break;
            }
        }
        if (changed)
            drawView();
    }
};

class TerminalWindow : public TWindow {
public:
    TerminalWindow(TRect bounds, const char *title, TerminalView *terminal) :
        TWindowInit(initFrame), TWindow(bounds, title, wnNoNumber), terminal(terminal)
    {
        helpCtx = terminalContext;
        insert(terminal);
    }

    TerminalView *const terminal;
};

} // namespace

void addTerminalEditCommands(TView *view, TCommandSet &commands)
{
    if (const auto *terminal = dynamic_cast<TerminalView *>(view))
        terminal->addEditCommands(commands);
}

TWindow *createTerminal(TRect bounds, std::shared_ptr<InteractiveConnection> connection,
                        const std::string &editPath)
{
    auto view = std::make_unique<TerminalView>(
        TRect(1, 1, bounds.b.x - bounds.a.x - 1, bounds.b.y - bounds.a.y - 1),
        connection, editPath);
    auto window = std::make_unique<TerminalWindow>(
        bounds, editPath.empty() ? "SSH terminal" : "Remote vi", view.get());
    view.release();
    if (editPath.empty())
        connection->terminal = window.get();
    return window.release();
}

void reconnectTerminal(TWindow &window, std::shared_ptr<InteractiveConnection> connection)
{
    static_cast<TerminalWindow &>(window).terminal->reconnect(std::move(connection));
}
