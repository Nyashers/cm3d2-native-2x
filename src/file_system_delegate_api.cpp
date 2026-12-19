#include "cm3d2/file_system_delegate_api.h"

#include "file_factories.h"
#include "file_interface.h"
#include "file_system_facade.h"
#include "file_system_wide_abi.h"
#include "file_system_map_abi.h"

#include <Windows.h>
#include <cstddef>
#include <memory>
#include <new>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

namespace abi = cm3d2::internal::wide_abi;
namespace maps = cm3d2::internal::map_abi;

// Callback storage is private; the exposed handle is the callable adapter itself.
// Delegate's two raw containers are permanently empty, so no refresh can retire
// nodes while a native consumer is walking them.
struct FileSystemDelegateObject {
    CM3D2_IsExistentFileCallBack is_existent = nullptr;
    CM3D2_GetFileWideCallBack get_file = nullptr;
    int32_t managed_id = 0;
    CM3D2_V2_IsExistentCallBack v2_is_existent = nullptr;
    CM3D2_V2_MallocFileCallBack v2_malloc_file = nullptr;
    CM3D2_V2_CreateFileCallBack v2_create_file = nullptr;
    abi::Adapter adapter;
    bool file_map_constructed = false;
    bool menu_set_constructed = false;
    void* fileMap() const { return static_cast<char*>(adapter.object) + 0x10; }
    void* menuSet() const { return static_cast<char*>(adapter.base) - 0x48; }
    ~FileSystemDelegateObject() {
        if (menu_set_constructed) maps::destroy(menuSet(), maps::Kind::Set);
        if (file_map_constructed) maps::destroy(fileMap(), maps::Kind::Map);
    }
};

std::mutex g_delegates_mutex;
std::unordered_map<const void*, FileSystemDelegateObject*> g_delegates;

FileSystemDelegateObject* objectUnlocked(const void* pointer) {
    const auto found = g_delegates.find(pointer);
    return found == g_delegates.end() ? nullptr : found->second;
}

FileSystemDelegateObject* object(CM3D2_FileSystemDelegateHandle* delegate) {
    std::lock_guard<std::mutex> lock(g_delegates_mutex);
    return delegate == nullptr ? nullptr : objectUnlocked(*delegate);
}

std::string wideToUtf8Delegate(const wchar_t* text) {
    if (text == nullptr || *text == L'\0') return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

cm3d2::internal::IFile* openViaV2Callbacks(
    int32_t managed_id,
    CM3D2_V2_MallocFileCallBack malloc_cb,
    CM3D2_V2_CreateFileCallBack create_cb,
    const char* utf8_path) {
    if (malloc_cb == nullptr || create_cb == nullptr || utf8_path == nullptr) return nullptr;
    const int32_t len = malloc_cb(managed_id, utf8_path);
    if (len < 0) return nullptr;
    std::unique_ptr<std::byte[]> buf(new (std::nothrow) std::byte[len > 0 ? static_cast<std::size_t>(len) : 1]);
    if (!buf) return nullptr;
    create_cb(managed_id, utf8_path, buf.get());
    return cm3d2::internal::makeFileMemoryOwned(buf.release(), static_cast<std::uint64_t>(len));
}

cm3d2::internal::IFile* delegateOpen(void* user, const wchar_t* name) {
    CM3D2_GetFileWideCallBack callback = nullptr;
    int32_t managed_id = 0;
    CM3D2_V2_MallocFileCallBack v2_malloc = nullptr;
    CM3D2_V2_CreateFileCallBack v2_create = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_delegates_mutex);
        auto* self = static_cast<FileSystemDelegateObject*>(user);
        callback = self->get_file;
        managed_id = self->managed_id;
        v2_malloc = self->v2_malloc_file;
        v2_create = self->v2_create_file;
    }
    if (callback != nullptr) {
        return static_cast<cm3d2::internal::IFile*>(callback(name));
    }
    if (v2_malloc != nullptr && v2_create != nullptr && name != nullptr) {
        const std::string utf8 = wideToUtf8Delegate(name);
        return openViaV2Callbacks(managed_id, v2_malloc, v2_create, utf8.c_str());
    }
    return nullptr;
}
std::uint8_t delegateExistsResult(void* user, const wchar_t* name) {
    CM3D2_IsExistentFileCallBack callback = nullptr;
    int32_t managed_id = 0;
    CM3D2_V2_IsExistentCallBack v2_exists = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_delegates_mutex);
        auto* self = static_cast<FileSystemDelegateObject*>(user);
        callback = self->is_existent;
        managed_id = self->managed_id;
        v2_exists = self->v2_is_existent;
    }
    if (callback != nullptr) return callback(name);
    if (v2_exists != nullptr && name != nullptr) {
        const std::string utf8 = wideToUtf8Delegate(name);
        return v2_exists(managed_id, utf8.c_str());
    }
    return 0;
}
bool delegateExists(void* user, const wchar_t* name) { return delegateExistsResult(user, name) != 0; }
void destroyDelegate(void* user) {
    auto* self = static_cast<FileSystemDelegateObject*>(user);
    {
        std::lock_guard<std::mutex> lock(g_delegates_mutex);
        g_delegates.erase(self->adapter.wide);
    }
    delete self;
}
void* delegateFileMap(void* user) { return static_cast<FileSystemDelegateObject*>(user)->fileMap(); }
void* delegateMenuSet(void* user) { return static_cast<FileSystemDelegateObject*>(user)->menuSet(); }

} // namespace

extern "C" {

void CM3D2_CALL DLL_FileSystemDelegate_Create(CM3D2_FileSystemDelegateHandle* out_delegate, int32_t managed_id) {
    if (out_delegate == nullptr) return;
    *out_delegate = nullptr;
    auto* self = new (std::nothrow) FileSystemDelegateObject;
    if (self == nullptr) return;
    self->managed_id = managed_id;
    try {
        abi::Callbacks callbacks;
        callbacks.user = self;
        callbacks.open = delegateOpen;
        callbacks.exists = delegateExists;
        callbacks.get_file_map = delegateFileMap;
        callbacks.get_menu_set = delegateMenuSet;
        callbacks.destroy = destroyDelegate;
        self->adapter = abi::createAdapter(abi::Placement::Delegate, callbacks);
        if (maps::construct(self->fileMap(), maps::Kind::Map) != maps::Status::Ok) throw std::bad_alloc();
        self->file_map_constructed = true;
        if (maps::construct(self->menuSet(), maps::Kind::Set) != maps::Status::Ok) throw std::bad_alloc();
        self->menu_set_constructed = true;
        std::lock_guard<std::mutex> lock(g_delegates_mutex);
        g_delegates.emplace(self->adapter.wide, self);
        *out_delegate = self->adapter.wide;
    } catch (...) {
        if (self->adapter.object != nullptr)
            abi::baseVtbl(self->adapter.base)->deleting_destructor(self->adapter.base, 1);
        else delete self;
    }
}

// Native Delete (0x18006e0a0) dispatches via the +0x120 virtual base to the
// vtordisp thunk 0x18006e9f0 -> 0x18006de00. The latter frees the WHOLE 0x128
// allocation after destroying its containers/callbacks; 0x18006dee0 is NOT this
// delegate's active deleting-destructor slot. Null output-pointer handling is a
// deliberate normalization; a null value in a valid handle slot is native-safe.
void CM3D2_CALL DLL_FileSystemDelegate_Delete(CM3D2_FileSystemDelegateHandle* delegate) {
    if (delegate == nullptr) return;
    if (auto* self = object(delegate))
        abi::baseVtbl(self->adapter.base)->deleting_destructor(self->adapter.base, 1);
    *delegate = nullptr;
}

// Native returns *handle; the delegate object is the wide interface.
void* CM3D2_CALL DLL_FileSystemDelegate_GetInterfaceFileSystemWidePointer(
    CM3D2_FileSystemDelegateHandle* delegate) {
    return delegate == nullptr ? nullptr : *delegate;
}

// Static dispatch: +0x120 vtable 0x1801dcb18 slot1 -> 0x18006e9d8 ->
// DLL_FileSystem_TestFlag (0x18006b850), MOV AL,1; RET. Validity is constant for
// a live delegate, not dependent on callbacks/the hierarchy flag. The native
// export dereferences null handles; returning 0 there remains documented hardening.
uint32_t CM3D2_CALL DLL_FileSystemDelegate_IsValid(CM3D2_FileSystemDelegateHandle* delegate) {
    return object(delegate) == nullptr ? 0 : 1;
}

// Native slot 1 (0x180074450): calls the registered callback when the path is
// non-null; otherwise returns false.
uint32_t CM3D2_CALL DLL_FileSystemDelegate_IsExistentFile(
    CM3D2_FileSystemDelegateHandle* delegate,
    const wchar_t* path) {
    const auto* self = object(delegate);
    if (self == nullptr || path == nullptr) return 0;
    return delegateExistsResult(const_cast<FileSystemDelegateObject*>(self), path);
}

// Native: a null callback clears the stored pointer.
void CM3D2_CALL DLL_FileSystemDelegate_RegisterIsExistentFileCallBack(
    CM3D2_FileSystemDelegateHandle* delegate,
    CM3D2_IsExistentFileCallBack callback) {
    std::lock_guard<std::mutex> lock(g_delegates_mutex);
    if (delegate != nullptr) if (auto* self = objectUnlocked(*delegate)) self->is_existent = callback;
}

void CM3D2_CALL DLL_FileSystemDelegate_RegisterGetFileWideCallBack(
    CM3D2_FileSystemDelegateHandle* delegate,
    CM3D2_GetFileWideCallBack callback) {
    std::lock_guard<std::mutex> lock(g_delegates_mutex);
    if (delegate != nullptr) if (auto* self = objectUnlocked(*delegate)) self->get_file = callback;
}

// Native slot 0 (0x180074410) calls the registered retrieval callback. The export
// (0x18006e0e0) hands over the result only if it is valid (slot 5); otherwise it
// releases it through the deleting destructor (slot 0) and reports failure.
uint32_t CM3D2_CALL DDLL_FileSystemDelegate_GetFile(
    CM3D2_FileSystemDelegateHandle* delegate,
    const wchar_t* path,
    CM3D2_FileHandle* out_file) {
    if (out_file == nullptr) return 0;
    *out_file = nullptr;

    const auto* self = object(delegate);
    if (self == nullptr || path == nullptr) return 0;

    const CM3D2_FileHandle file = delegateOpen(const_cast<FileSystemDelegateObject*>(self), path);
    if (file == nullptr) return 0;

    auto* interface_file = static_cast<cm3d2::internal::IFile*>(file);
    if (!interface_file->valid()) {
        delete interface_file;
        return 0;
    }
    *out_file = file;
    return 1;
}

void CM3D2_CALL DLL_FileSystemDelegate_CreateFile(
    CM3D2_FileSystemDelegateHandle* delegate,
    CM3D2_FileHandle* out_file,
    const char* utf8_path) {
    if (out_file == nullptr) return;
    *out_file = nullptr;
    int32_t managed_id = 0;
    CM3D2_V2_MallocFileCallBack v2_malloc = nullptr;
    CM3D2_V2_CreateFileCallBack v2_create = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_delegates_mutex);
        auto* self = delegate == nullptr ? nullptr : objectUnlocked(*delegate);
        if (self == nullptr) return;
        managed_id = self->managed_id;
        v2_malloc = self->v2_malloc_file;
        v2_create = self->v2_create_file;
    }
    auto* file = openViaV2Callbacks(managed_id, v2_malloc, v2_create, utf8_path);
    if (file != nullptr) {
        cm3d2::internal::noteFileInstanceCreated();
        *out_file = file;
    }
}

void CM3D2_CALL DLL_FileSystemDelegate_DeleteFile(CM3D2_FileHandle* file) {
    if (file == nullptr || *file == nullptr) return;
    DLL_File_CloseFile(file);
    *file = nullptr;
}

void CM3D2_CALL DLL_FileSystemDelegate_SetCallBackForIsExistent(
    CM3D2_FileSystemDelegateHandle* delegate,
    CM3D2_V2_IsExistentCallBack callback) {
    std::lock_guard<std::mutex> lock(g_delegates_mutex);
    if (delegate != nullptr) if (auto* self = objectUnlocked(*delegate)) self->v2_is_existent = callback;
}

void CM3D2_CALL DLL_FileSystemDelegate_SetCallBackForMallocFile(
    CM3D2_FileSystemDelegateHandle* delegate,
    CM3D2_V2_MallocFileCallBack callback) {
    std::lock_guard<std::mutex> lock(g_delegates_mutex);
    if (delegate != nullptr) if (auto* self = objectUnlocked(*delegate)) self->v2_malloc_file = callback;
}

void CM3D2_CALL DLL_FileSystemDelegate_SetCallBackForCreateFile(
    CM3D2_FileSystemDelegateHandle* delegate,
    CM3D2_V2_CreateFileCallBack callback) {
    std::lock_guard<std::mutex> lock(g_delegates_mutex);
    if (delegate != nullptr) if (auto* self = objectUnlocked(*delegate)) self->v2_create_file = callback;
}

} // extern "C"

namespace cm3d2::internal {
IFile* fileSystemDelegateOpenWide(const void* wide_interface, const std::wstring& name) {
    CM3D2_GetFileWideCallBack callback = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_delegates_mutex);
        const auto* self = objectUnlocked(wide_interface);
        if (self == nullptr) return nullptr;
        callback = self->get_file;
    }
    // Never invoke host code while holding the registry lock: callbacks may reenter.
    if (callback == nullptr) return nullptr;
    auto* file = static_cast<IFile*>(callback(name.c_str()));
    if (file != nullptr && !file->valid()) {
        delete file;
        return nullptr;
    }
    return file;
}
} // namespace cm3d2::internal
