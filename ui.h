#pragma once

#define Uses_MsgBox
#define Uses_TApplication
#define Uses_TButton
#define Uses_TCheckBoxes
#define Uses_TSItem
#define Uses_TColorDialog
#define Uses_TColorGroup
#define Uses_TColorItem
#define Uses_TDeskTop
#define Uses_TDialog
#define Uses_TDrawBuffer
#define Uses_TEvent
#define Uses_TFileDialog
#define Uses_TFileList
#define Uses_TFileInputLine
#define Uses_TFileCollection
#define Uses_TSearchRec
#define Uses_TStaticText
#define Uses_TFrame
#define Uses_TInputLine
#define Uses_TKeys
#define Uses_TLabel
#define Uses_TListViewer
#define Uses_TMenuBar
#define Uses_TMenu
#define Uses_TMenuBox
#define Uses_TMenuItem
#define Uses_TRect
#define Uses_TScrollBar
#define Uses_TStatusDef
#define Uses_TStatusItem
#define Uses_TStatusLine
#define Uses_TSubMenu
#define Uses_TView
#define Uses_TWindow
#include <tvision/tv.h>

#include "connection.h"
#include <functional>
#include <string>

constexpr ushort cmSsh = 100;
constexpr ushort cmSftp = 101;
constexpr ushort cmScp = 119;
constexpr ushort cmFish = 125;
constexpr ushort cmReconnect = 126;
constexpr ushort cmLicense = 127;
constexpr ushort cmLoadProfile = 102;
constexpr ushort cmSaveProfile = 103;
constexpr ushort cmLog = 104;
constexpr ushort cmColors = 105;
constexpr ushort cmAbout = 106;
constexpr ushort cmCopyFile = 107;
constexpr ushort cmChangeFolder = 108;
constexpr ushort cmSaveProfileAs = 109;
constexpr ushort cmEditForwardings = 110;
constexpr ushort cmRecycle = 112;
constexpr ushort cmViewFile = 113;
constexpr ushort cmEditFile = 114;
constexpr ushort cmMoveFile = 115;
constexpr ushort cmMakeDirectory = 116;
constexpr ushort cmCloseFileManager = 117;
constexpr ushort cmMarkFile = 118;
constexpr ushort cmKeyExchange = 120;
constexpr ushort cmHostKey = 121;
constexpr ushort cmEncryption = 122;
constexpr ushort cmIntegrity = 123;
constexpr ushort cmCompression = 124;
constexpr ushort cmQueryFileTransfer = 151;
constexpr ushort cmCancelFileTransfers = 152;
constexpr ushort cmFileManagerOptions = 153;
constexpr ushort cmSelectAllText = 154;
constexpr ushort cmProxyOptions = 155;
constexpr ushort cmUploadQueue = 159;
constexpr ushort cmSaveLogToFile = 157;
constexpr ushort fileContext = 107;
constexpr ushort fileTransferContext = 161;
constexpr ushort forwardingContext = 109;
constexpr ushort terminalContext = 108;

std::string displayText(std::string text);
void logLine(const std::string &text);
void showError(const std::string &text);
void showTextViewer(const std::string &title, const std::string &text, size_t limit);
void showUploadQueue();
bool confirm(const std::string &text);
TWindow *createTerminal(TRect bounds, std::shared_ptr<InteractiveConnection> connection,
                        const std::string &editPath = {});
void reconnectTerminal(TWindow &window, std::shared_ptr<InteractiveConnection> connection);
void addTerminalEditCommands(TView *view, TCommandSet &commands);
using SftpDirectoryChanged = std::function<void(InteractiveConnection &, const SftpDirectories &)>;
TWindow *createFileManager(TRect bounds, std::shared_ptr<InteractiveConnection> connection,
                           FileTransferMode mode, SftpDirectoryChanged onDirectoriesChanged);

struct DestroyDialog {
    void operator()(TDialog *dialog) const { TObject::destroy(dialog); }
};
using Dialog = std::unique_ptr<TDialog, DestroyDialog>;

TInputLine *addField(TDialog &dialog, int row, const char *label, int limit,
                     const std::string &initial = {}, bool password = false);
void addButtons(TDialog &dialog, const char *primary);
Dialog makeDialog(int width, int height, const char *title);
void editAlgorithms(AlgorithmGroup group, std::vector<std::string> &selection);
bool editForwardings(std::vector<ForwardRule> &rules);
bool editProxy(ProxySettings &proxy);
TWindow *createForwardingWindow(TRect bounds, Session session, std::vector<ForwardRule> rules);
class BlueWindow : public TWindow {
public:
    BlueWindow(TRect bounds, const std::string &title) :
        TWindowInit(initFrame), TWindow(bounds, title.c_str(), wnNoNumber) {}

    TColorAttr mapColor(uchar index) override
    {
        const TColorRGB foreground(0xF2F2F2);
        const TColorRGB background(0x0037DA);
        const TColorRGB highlight(0x264E9B);
        if (index == 3 || index == 7)
            return TColorAttr(TColorRGB(0xF2F2F2), highlight);
        return TColorAttr(foreground, background);
    }

    void handleEvent(TEvent &event) override
    {
        if (event.what == evKeyDown && event.keyDown.keyCode == kbEsc) {
            clearEvent(event);
            close();
            return;
        }
        TWindow::handleEvent(event);
    }};
