#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#include "shell-menu.h"
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace {

void check(HRESULT result)
{
    if (FAILED(result))
        throw std::runtime_error("Windows Shell menu failed (HRESULT " +
                                 std::to_string(static_cast<unsigned long>(result)) + ").");
}

struct Apartment {
    Apartment() { check(OleInitialize(nullptr)); }
    ~Apartment() { OleUninitialize(); }
};

struct Release {
    void operator()(IUnknown *object) const { object->Release(); }
};

struct MenuMessages {
    IContextMenu3 *third = nullptr;
    IContextMenu2 *second = nullptr;
};

LRESULT CALLBACK menuWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_NCCREATE) {
        const auto *create = reinterpret_cast<const CREATESTRUCTW *>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto *handler = reinterpret_cast<MenuMessages *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (handler && (message == WM_INITMENUPOPUP || message == WM_DRAWITEM ||
                    message == WM_MEASUREITEM || message == WM_MENUCHAR)) {
        LRESULT result = 0;
        if (handler->third &&
            handler->third->HandleMenuMsg2(message, wParam, lParam, &result) == S_OK)
            return result;
        if (handler->second && message != WM_MENUCHAR &&
            handler->second->HandleMenuMsg(message, wParam, lParam) == S_OK)
            return message == WM_INITMENUPOPUP ? 0 : TRUE;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

struct MenuOwner {
    HWND previous = GetForegroundWindow();
    HWND window = nullptr;

    MenuOwner(POINT point, MenuMessages &messages)
    {
        constexpr wchar_t className[] = L"BitwiseSshtvShellMenu";
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW cls{};
        cls.lpfnWndProc = menuWindowProc;
        cls.hInstance = instance;
        cls.lpszClassName = className;
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            throw std::runtime_error("Could not register the Windows Shell menu window.");
        window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED, className, L"", WS_POPUP,
                                 point.x, point.y, 1, 1, nullptr, nullptr, instance, &messages);
        if (!window)
            throw std::runtime_error("Could not create the Windows Shell menu window.");
        SetLayeredWindowAttributes(window, 0, 0, LWA_ALPHA);
    }

    ~MenuOwner()
    {
        if (GetForegroundWindow() == window && previous)
            SetForegroundWindow(previous);
        DestroyWindow(window);
    }
};

} // namespace

bool showShellMenu(const std::filesystem::path &path)
{
    const Apartment apartment;
    POINT point{};
    if (!GetCursorPos(&point))
        throw std::runtime_error("Could not locate the mouse pointer.");

    PIDLIST_ABSOLUTE rawItem = nullptr;
    check(SHParseDisplayName(path.c_str(), nullptr, &rawItem, 0, nullptr));
    const std::unique_ptr<void, decltype(&CoTaskMemFree)> item(rawItem, CoTaskMemFree);
    PCUITEMID_CHILD child = nullptr;
    IShellFolder *rawFolder = nullptr;
    check(SHBindToParent(rawItem, IID_PPV_ARGS(&rawFolder), &child));
    const std::unique_ptr<IShellFolder, Release> folder(rawFolder);

    MenuMessages messages;
    std::unique_ptr<IContextMenu3, Release> third;
    std::unique_ptr<IContextMenu2, Release> second;
    const MenuOwner owner(point, messages);
    IContextMenu *rawMenu = nullptr;
    check(folder->GetUIObjectOf(owner.window, 1, &child, IID_IContextMenu, nullptr,
                                reinterpret_cast<void **>(&rawMenu)));
    const std::unique_ptr<IContextMenu, Release> context(rawMenu);
    context->QueryInterface(IID_PPV_ARGS(&messages.third));
    if (!messages.third)
        context->QueryInterface(IID_PPV_ARGS(&messages.second));
    third.reset(messages.third);
    second.reset(messages.second);

    const std::unique_ptr<std::remove_pointer_t<HMENU>, decltype(&DestroyMenu)>
        menu(CreatePopupMenu(), DestroyMenu);
    if (!menu)
        throw std::runtime_error("Could not create the Windows Shell menu.");
    constexpr UINT first = 1;
    check(context->QueryContextMenu(menu.get(), 0, first, 0x7fff, CMF_NORMAL));
    ShowWindow(owner.window, SW_SHOWNOACTIVATE);
    SetForegroundWindow(owner.window);
    const UINT command = TrackPopupMenuEx(menu.get(), TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                          point.x, point.y, owner.window, nullptr);
    PostMessageW(owner.window, WM_NULL, 0, 0);
    if (command < first)
        return false;

    CMINVOKECOMMANDINFOEX invoke{};
    invoke.cbSize = sizeof(invoke);
    invoke.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
    invoke.hwnd = owner.window;
    invoke.lpVerb = MAKEINTRESOURCEA(command - first);
    invoke.lpVerbW = MAKEINTRESOURCEW(command - first);
    invoke.nShow = SW_SHOWNORMAL;
    invoke.ptInvoke = point;
    const auto clipboardSequence = GetClipboardSequenceNumber();
    check(context->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO *>(&invoke)));
    if (GetClipboardSequenceNumber() != clipboardSequence)
        OleFlushClipboard();
    return true;
}
