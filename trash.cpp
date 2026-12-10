#include "trash.h"

#include <memory>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#include <shellapi.h>

namespace {

void check(HRESULT result)
{
    if (FAILED(result))
        throw std::runtime_error("Windows could not move the item to the Recycle Bin (HRESULT " +
                                 std::to_string(static_cast<unsigned long>(result)) + ").");
}

struct Apartment {
    Apartment() { check(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
    ~Apartment() { CoUninitialize(); }
};

struct Release {
    void operator()(IUnknown *object) const { object->Release(); }
};

} // namespace

void moveToTrash(const std::filesystem::path &path)
{
    const Apartment apartment;
    const auto absolute = std::filesystem::absolute(path);
    SHQUERYRBINFO info{};
    info.cbSize = sizeof(info);
    check(SHQueryRecycleBinW(absolute.root_path().c_str(), &info));

    IFileOperation *operation = nullptr;
    check(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(&operation)));
    const std::unique_ptr<IFileOperation, Release> request(operation);
    check(request->SetOperationFlags(FOFX_RECYCLEONDELETE | FOFX_ADDUNDORECORD |
        FOFX_EARLYFAILURE | FOF_NO_CONNECTED_ELEMENTS | FOF_NOERRORUI | FOF_SILENT));

    IShellItem *item = nullptr;
    check(SHCreateItemFromParsingName(absolute.c_str(), nullptr, IID_PPV_ARGS(&item)));
    const std::unique_ptr<IShellItem, Release> source(item);
    check(request->DeleteItem(source.get(), nullptr));
    const auto status = request->PerformOperations();
    BOOL aborted = FALSE;
    check(request->GetAnyOperationsAborted(&aborted));
    check(status);
    if (aborted || std::filesystem::symlink_status(absolute).type() != std::filesystem::file_type::not_found)
        throw std::runtime_error("Windows did not move the item to the Recycle Bin.");
}

#else

#include <gio/gio.h>

void moveToTrash(const std::filesystem::path &path)
{
    const std::unique_ptr<GFile, decltype(&g_object_unref)>
        file(g_file_new_for_path(path.c_str()), g_object_unref);
    GError *detail = nullptr;
    if (!g_file_trash(file.get(), nullptr, &detail)) {
        const std::unique_ptr<GError, decltype(&g_error_free)> error(detail, g_error_free);
        throw std::runtime_error(error ? error->message : "The system Trash is unavailable.");
    }
}

#endif
