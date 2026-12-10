#include "ui.h"
#include "trash.h"

#include <libssh/sftp.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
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

const TColorAttr panelNormal = 0x17;
const TColorAttr panelTitle = 0x1f;

class FilePanel : public TListViewer {
public:
    FilePanel(TRect bounds, TScrollBar *scroll) : TListViewer(bounds, 1, nullptr, scroll)
    {
        options |= ofFirstClick;
        options &= ~ofPreProcess;
    }

    void getText(char *dest, short item, short maxLen) override
    {
        const auto &entry = entries.at(item);
        const auto text = displayText(entry.directory ? "[" + entry.name + "]" : entry.name);
        std::snprintf(dest, static_cast<size_t>(maxLen) + 1, "%s", text.c_str());
    }

    void display(std::vector<Entry> data)
    {
        sortEntries(data);
        if (data.size() > static_cast<size_t>(std::numeric_limits<short>::max()))
            data.resize(std::numeric_limits<short>::max());
        entries = std::move(data);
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
    std::vector<Entry> entries;
};

class FileManager : public TWindow {
public:
    FileManager(TRect bounds, Session connection) :
        TWindowInit(initFrame), TWindow(bounds, "SFTP file manager", wnNoNumber),
        session(std::move(connection)), sftp(sftp_new(session.get()))
    {
        if (!sftp || sftp_init(sftp.get()) != SSH_OK)
            sshFailure(session.get(), "Could not initialize SFTP");
        const std::unique_ptr<char, decltype(&ssh_string_free_char)>
            home(sftp_canonicalize_path(sftp.get(), "."), ssh_string_free_char);
        if (!home)
            sshFailure(session.get(), "Could not find the remote home directory");

        const auto leftPath = fs::current_path();
        auto left = listLocal(leftPath);
        auto right = listRemote(home.get());
        eventMask |= evBroadcast;
        helpCtx = fileContext;
        addPanels();
        setLocal(leftPath, std::move(left));
        setRemote(home.get(), std::move(right));
        localPanel->select();
    }

    void sizeLimits(TPoint &minimum, TPoint &maximum) override
    {
        TWindow::sizeLimits(minimum, maximum);
        minimum.x = 40;
        minimum.y = 10;
    }

    void draw() override
    {
        TWindow::draw();
        if (size.x < 6 || size.y < 5)
            return;
        TDrawBuffer line;
        const int half = size.x / 2;
        line.moveChar(0, ' ', panelTitle, size.x - 2);
        line.moveStr(0, "Local: " + displayText(localPath.u8string()), panelTitle, half - 2);
        line.moveStr(half - 1, "Remote: " + displayText(remotePath), panelTitle, size.x - half - 1);
        writeLine(1, 1, size.x - 2, 1, line);
        line.moveChar(0, ' ', panelNormal, size.x - 2);
        const auto hint = transfer.valid() ? "Transferring..." : "Tab Switch   Enter Open folder   F5 Copy";
        line.moveStr(0, hint, panelNormal, size.x - 2);
        writeLine(1, size.y - 2, size.x - 2, 1, line);
    }

    void changeBounds(const TRect &bounds) override
    {
        TWindow::changeBounds(bounds);
        layoutPanels();
        drawView();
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
        if ((event.what == evCommand && event.message.command == cmRecycle) ||
            (event.what == evKeyDown && event.keyDown.keyCode == kbDel)) {
            clearEvent(event);
            if (!transfer.valid()) {
                if (current == localPanel)
                    runAction([this] { recycleLocal(); });
                else
                    showError("Select the local panel to move an item to Trash.");
            }
            return;
        }
        if (event.what == evCommand && (event.message.command == cmCopyFile || event.message.command == cmChangeFolder)) {
            const bool copy = event.message.command == cmCopyFile;
            clearEvent(event);
            if (!transfer.valid()) {
                if (copy)
                    runAction([this] { copyFile(); });
                else
                    runAction([this] { changeFolder(); });
            }
            return;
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
    Session session;
    Sftp sftp;
    fs::path localPath;
    std::string remotePath;
    FilePanel *localPanel = nullptr;
    FilePanel *remotePanel = nullptr;
    TScrollBar *localScroll = nullptr;
    TScrollBar *remoteScroll = nullptr;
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
        layoutPanels();
    }

    void layoutPanels()
    {
        if (!remotePanel)
            return;
        const int half = size.x / 2;
        const int bottom = std::max(3, size.y - 2);
        localPanel->changeBounds(TRect(1, 2, half - 1, bottom));
        localScroll->changeBounds(TRect(half - 1, 2, half, bottom));
        remotePanel->changeBounds(TRect(half, 2, size.x - 2, bottom));
        remoteScroll->changeBounds(TRect(size.x - 2, 2, size.x - 1, bottom));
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
            entries.push_back({entry.path().filename().u8string(),
                               type == fs::file_type::directory, type == fs::file_type::regular});
        }
        return entries;
    }

    std::vector<Entry> listRemote(const std::string &path) const
    {
        const std::unique_ptr<sftp_dir_struct, decltype(&sftp_closedir)>
            dir(sftp_opendir(sftp.get(), path.c_str()), sftp_closedir);
        if (!dir)
            sshFailure(session.get(), "Could not open remote directory");
        std::vector<Entry> entries;
        if (path != "/")
            entries.push_back({"..", true});

        while (auto raw = sftp_readdir(sftp.get(), dir.get())) {
            const std::unique_ptr<sftp_attributes_struct, decltype(&sftp_attributes_free)>
                attr(raw, sftp_attributes_free);
            const std::string name = attr->name ? attr->name : "";
            if (!name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos)
                entries.push_back({name, attr->type == SSH_FILEXFER_TYPE_DIRECTORY,
                                   attr->type == SSH_FILEXFER_TYPE_REGULAR});
        }
        if (!sftp_dir_eof(dir.get()))
            sshFailure(session.get(), "Could not read remote directory");
        return entries;
    }

    void setLocal(fs::path path, std::vector<Entry> entries)
    {
        localPath = std::move(path);
        localPanel->display(std::move(entries));
        drawView();
    }

    void setRemote(std::string path, std::vector<Entry> entries)
    {
        remotePath = std::move(path);
        remotePanel->display(std::move(entries));
        drawView();
    }

    void openDirectory()
    {
        const bool local = current == localPanel;
        const Entry *entry = (local ? localPanel : remotePanel)->selected();
        if (!entry || !entry->directory)
            return;
        if (local) {
            const auto path = entry->name == ".." ? localPath.parent_path() :
                localPath / fs::u8path(entry->name);
            setLocal(path, listLocal(path));
        } else {
            const auto candidate = joinRemote(remotePath, entry->name);
            const std::unique_ptr<char, decltype(&ssh_string_free_char)>
                path(sftp_canonicalize_path(sftp.get(), candidate.c_str()), ssh_string_free_char);
            if (!path)
                sshFailure(session.get(), "Could not resolve the remote directory");
            setRemote(path.get(), listRemote(path.get()));
        }
    }

    void changeFolder()
    {
        const bool local = current == localPanel;
        auto *dialog = new TDialog(TRect(0, 0, 62, 8),
                                   local ? "Local directory" : "Remote directory");
        dialog->options |= ofCentered;
        auto *input = new TInputLine(TRect(3, 2, 59, 3), 1024);
        std::string path = local ? localPath.u8string() : remotePath;
        path.resize(1024, '\0');
        input->setData(path.data());
        dialog->insert(input);
        dialog->insert(new TButton(TRect(33, 5, 45, 7), "Open", cmOK, bfDefault));
        dialog->insert(new TButton(TRect(47, 5, 59, 7), "Cancel", cmCancel, bfNormal));
        input->select();
        const auto result = TProgram::deskTop->execView(dialog);
        const std::string requested = input->data;
        destroy(dialog);
        if (result != cmOK || requested.empty())
            return;

        if (local) {
            const auto directory = localPath / fs::u8path(requested);
            setLocal(directory, listLocal(directory));
        } else {
            const auto candidate = requested.front() == '/' ? requested :
                joinRemote(remotePath, requested);
            const std::unique_ptr<char, decltype(&ssh_string_free_char)>
                directory(sftp_canonicalize_path(sftp.get(), candidate.c_str()), ssh_string_free_char);
            if (!directory)
                sshFailure(session.get(), "Could not resolve the remote directory");
            setRemote(directory.get(), listRemote(directory.get()));
        }
    }

    void recycleLocal()
    {
        const auto *entry = localPanel->selected();
        if (!entry || entry->name == "..")
            return;
        const auto name = displayText(entry->name);
        const auto path = localPath / fs::u8path(entry->name);
        if (!confirm("Move " + name + " to the system Trash?"))
            return;
        moveToTrash(path);
        setLocal(localPath, listLocal(localPath));
        logLine("Moved to Trash: " + name);
    }

    void copyFile()
    {
        const bool upload = current == localPanel;
        const auto *entry = (upload ? localPanel : remotePanel)->selected();
        if (!entry || !entry->regular)
            throw std::runtime_error("Select a regular file to copy.");

        // Remote filenames must resolve to one literal local filename.
        const auto name = fs::u8path(entry->name);
        if (name.has_root_path() || name.has_parent_path() || name.filename() != name
#ifdef _WIN32
            || entry->name.find_first_of("\\:*?\"<>|") != std::string::npos ||
            entry->name.back() == '.' || entry->name.back() == ' '
#endif
        )
            throw std::runtime_error("This filename cannot be copied to the local filesystem.");
        const auto local = localPath / name;
        const auto remote = joinRemote(remotePath, entry->name);
        const std::string operation = std::string(upload ? "Upload " : "Download ") + displayText(entry->name);
        if (!confirm(operation + "?"))
            return;

        logLine(operation);
        transfer = std::async(std::launch::async, [this, upload, local, remote, operation] {
            if (upload)
                sendFile(local, remote);
            else
                receiveFile(remote, local);
            return operation + " completed";
        });
        drawView();
    }

    void finishTransfer()
    {
        if (!transfer.valid() || transfer.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        runAction([this] {
            logLine(transfer.get());
            setLocal(localPath, listLocal(localPath));
            setRemote(remotePath, listRemote(remotePath));
        });
        drawView();
    }

    void sendFile(const fs::path &path, const std::string &remote)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            throw std::runtime_error("Could not open the local source file.");
        RemoteFile out(sftp_open(sftp.get(), remote.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644));
        if (!out)
            sshFailure(session.get(), "Could not create remote destination");
        try {
            char buffer[32768];
            while (in.read(buffer, sizeof(buffer)) || in.gcount()) {
                size_t offset = 0;
                const auto count = static_cast<size_t>(in.gcount());
                while (offset < count) {
                    const auto written = sftp_write(out.get(), buffer + offset, count - offset);
                    if (written <= 0)
                        sshFailure(session.get(), "Could not write remote file");
                    offset += static_cast<size_t>(written);
                }
            }
            if (in.bad() || !in.eof())
                throw std::runtime_error("Could not read the local source file.");
            if (sftp_close(out.release()) != SSH_OK)
                sshFailure(session.get(), "Could not close the remote file");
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
            sshFailure(session.get(), "Could not open the remote file");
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
                    sshFailure(session.get(), "Could not read the remote file");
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

TWindow *createFileManager(TRect bounds, Session session)
{
    return new FileManager(bounds, std::move(session));
}
