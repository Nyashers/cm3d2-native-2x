#include "file_system_windows.h"

#include <Windows.h>

#include "profiler.h"
#include "warc_archive.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>

namespace cm3d2::internal {
namespace {

constexpr std::uint64_t kEmptyHash = 0xcbf29ce44fd0bfc1ULL;

wchar_t lowerAscii(wchar_t ch) {
    return ch >= L'A' && ch <= L'Z' ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
}

std::wstring lowered(std::wstring_view text) {
    std::wstring out(text);
    for (auto& ch : out) {
        ch = lowerAscii(ch);
    }
    return out;
}

// FUN_18006cc60: the text after the last '.', trailing spaces trimmed; empty without a '.'.
std::wstring extensionOf(const std::wstring& name) {
    const auto dot = name.rfind(L'.');
    if (dot == std::wstring::npos) {
        return {};
    }
    std::wstring extension = name.substr(dot + 1);
    while (!extension.empty() && extension.back() == L' ') {
        extension.pop_back();
    }
    return extension;
}

// Safe lock-free folder existence check (replaces original SetCurrentDirectoryW global-state mutation).
bool directoryExists(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

constexpr int kMaxScanDepth = 64;

struct ScopedWinHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit ScopedWinHandle(HANDLE h) noexcept : handle(h) {}
    ~ScopedWinHandle() {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            CloseHandle(handle);
        }
    }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
    bool valid() const noexcept { return handle != INVALID_HANDLE_VALUE && handle != nullptr; }
};

std::wstring normalizeCanonicalDirPath(std::wstring raw) {
    if (raw.size() >= 8 && _wcsnicmp(raw.c_str(), L"\\\\?\\UNC\\", 8) == 0) {
        raw = L"\\\\" + raw.substr(8);
    } else if (raw.size() >= 4 && raw.compare(0, 4, L"\\\\?\\") == 0) {
        raw = raw.substr(4);
    }
    return normalizeFileSystemName(std::move(raw));
}

// Opens a directory (following junctions/symlinks to their real target) and extracts
// both its canonical target path and its real target last-write FILETIME.
bool resolveDirectoryTargetInfo(const std::wstring& path, std::wstring& out_canonical, std::uint64_t& out_ft) {
    out_canonical.clear();
    out_ft = 0;
    ScopedWinHandle h(CreateFileW(
        path.c_str(),
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr));
    if (!h.valid()) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h.handle, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    out_ft = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
             static_cast<std::uint64_t>(info.ftLastWriteTime.dwLowDateTime);

    std::wstring buf(320, L'\0');
    DWORD len = GetFinalPathNameByHandleW(h.handle, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
    if (len >= buf.size() && len < 32768) {
        buf.resize(static_cast<std::size_t>(len) + 2);
        len = GetFinalPathNameByHandleW(h.handle, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
    }
    if (len > 0 && len < buf.size()) {
        buf.resize(len);
        out_canonical = normalizeCanonicalDirPath(std::move(buf));
    } else {
        out_canonical = normalizeFileSystemName(path);
    }
    return !out_canonical.empty();
}

bool getDirWriteTime(const std::wstring& path, std::uint64_t& out_ft) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        std::wstring target_canonical;
        return resolveDirectoryTargetInfo(path, target_canonical, out_ft);
    }
    out_ft = (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
             static_cast<std::uint64_t>(data.ftLastWriteTime.dwLowDateTime);
    return true;
}

constexpr std::uint64_t kFlatCacheMagic = 0x3143465732443343ULL; // "C3D2WFC1"
constexpr std::uint32_t kFlatCacheVersion = 2;
constexpr std::size_t kFlatCacheMinFiles = 256;

std::wstring folderCacheFilePath(const std::wstring& base, const std::wstring& full) {
    if (base.empty()) return {};
    std::wstring bep_dir = base;
    if (!bep_dir.empty() && bep_dir.back() != L'\\' && bep_dir.back() != L'/') {
        bep_dir.push_back(L'\\');
    }
    bep_dir += L"BepInEx";
    if (!directoryExists(bep_dir)) {
        return {};
    }
    std::wstring cache_dir = bep_dir + L"\\cache";
    CreateDirectoryW(cache_dir.c_str(), nullptr);
    const std::uint64_t h = fileSystemNameHash(full);
    wchar_t hex[32];
    std::swprintf(hex, 32, L"%016llx", static_cast<unsigned long long>(h));
    return cache_dir + L"\\cm3d2_folder_" + hex + L".cache";
}

void appendU32(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    buf.insert(buf.end(), p, p + sizeof(v));
}

void appendU64(std::vector<std::uint8_t>& buf, std::uint64_t v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    buf.insert(buf.end(), p, p + sizeof(v));
}

void appendWString(std::vector<std::uint8_t>& buf, const std::wstring& s) {
    const std::uint32_t len = static_cast<std::uint32_t>(s.size());
    appendU32(buf, len);
    if (len > 0) {
        const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
        buf.insert(buf.end(), p, p + static_cast<std::size_t>(len) * sizeof(wchar_t));
    }
}

bool readU32Buf(const std::uint8_t* data, std::size_t size, std::size_t& off, std::uint32_t& out) {
    if (size - off < sizeof(out)) return false;
    std::memcpy(&out, data + off, sizeof(out));
    off += sizeof(out);
    return true;
}

bool readU64Buf(const std::uint8_t* data, std::size_t size, std::size_t& off, std::uint64_t& out) {
    if (size - off < sizeof(out)) return false;
    std::memcpy(&out, data + off, sizeof(out));
    off += sizeof(out);
    return true;
}

bool readWStringBuf(const std::uint8_t* data, std::size_t size, std::size_t& off, std::wstring& out) {
    std::uint32_t len = 0;
    if (!readU32Buf(data, size, off, len) || len > 32768) return false;
    const std::size_t bytes = static_cast<std::size_t>(len) * sizeof(wchar_t);
    if (size - off < bytes) return false;
    out.resize(len);
    if (bytes > 0) std::memcpy(out.data(), data + off, bytes);
    off += bytes;
    return true;
}

} // namespace

// FUN_18007d770: components separated by '\', empty ones dropped.
std::vector<std::wstring> splitFileSystemName(const std::wstring& normalized) {
    std::vector<std::wstring> parts;
    std::size_t at = 0;
    while (at <= normalized.size()) {
        const auto next = normalized.find(L'\\', at);
        const auto end = next == std::wstring::npos ? normalized.size() : next;
        if (end != at) {
            parts.push_back(normalized.substr(at, end - at));
        }
        if (next == std::wstring::npos) {
            break;
        }
        at = next + 1;
    }
    return parts;
}

std::wstring normalizeFileSystemName(std::wstring name) {
    for (auto& ch : name) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (!name.empty() && (name.back() == L'\\' || name.back() == L' ')) {
        name.pop_back();
    }
    for (auto& ch : name) {
        ch = lowerAscii(ch);
    }
    return name;
}

std::uint64_t fileSystemNameHash(std::wstring_view text) {
    return archiveNameKey(text);
}

bool hasDriveSeparator(const std::wstring& normalized) {
    return normalized.size() >= 2 && normalized.find(L':', 1) != std::wstring::npos;
}

bool scanFolderAllowed(std::wstring_view name) {
    if (name.empty() || name[0] != L'.') {
        return true;
    }
    const auto startsWith = [&](std::wstring_view prefix) {
        return name.size() >= prefix.size() && name.substr(0, prefix.size()) == prefix;
    };
    // Names that begin with ".works" or ".ignore" are skipped.
    return !(startsWith(L".works") || startsWith(L".ignore"));
}

WindowsFolderSet::~WindowsFolderSet() {
    joinAutoPathWorkers();
}

void WindowsFolderSet::joinAutoPathWorkers() const {
    std::vector<std::thread> workers;
    {
        std::lock_guard<std::mutex> lock(job_threads_mutex_);
        workers.swap(job_threads_);
    }
    for (auto& t : workers) {
        if (t.joinable()) {
            t.join();
        }
    }
}

const std::wstring& WindowsFolderSet::nameOf(std::uint64_t hash) const {
    static const std::wstring empty;
    const auto* found = names_.find(hash);
    return found == nullptr ? empty : *found;
}

bool WindowsFolderSet::addFolder(std::wstring name, const std::wstring& base) {
    joinAutoPathWorkers();
    std::wstring normalized = normalizeFileSystemName(std::move(name));
    std::wstring full = hasDriveSeparator(normalized) ? normalized : base + normalized;
    if (!directoryExists(full)) {
        return false;
    }
    const std::uint64_t hash = fileSystemNameHash(full);
    for (const auto& folder : folders_) {
        if (folder->hash == hash) {
            return false;
        }
    }
    auto folder = std::make_unique<Folder>();
    folder->hash = hash;
    folder->node.hash = hash;
    names_.tryEmplace(hash, full);
    Folder& added = *folder;
    folders_.push_back(std::move(folder));
    // The root node is the first element of the folder vector (key 0).
    added.slots.push_back(FsSlot{0, &added.node});
    // FUN_180078580 (0x1800788c8..0x1800788cf) clears +0xb8 only for a
    // newly registered folder. Existing lookup roots and bucket geometry remain.
    file_names_.clear();

    std::wstring root_canonical;
    std::uint64_t root_ft = 0;
    const bool resolved_root = resolveDirectoryTargetInfo(full, root_canonical, root_ft);
    if (!resolved_root) {
        root_canonical = normalizeFileSystemName(full);
        getDirWriteTime(full, root_ft);
    }

    if (tree_mode_) {
        // Flag-set branch: the tree scanner starts at the root node with an empty path, the folder as its name, no name registration
        // and recursion on (0x1800789ca..0x1800789cf), then the auto paths are applied (FUN_18007e6e0).
        std::unordered_set<std::wstring> visited_dirs;
        visited_dirs.insert(root_canonical);
        scanTree(added, added.node, std::wstring(), root_canonical, full, false, true, 0, visited_dirs);
        applyAutoPaths();
        return true;
    }
    // Default mode (FUN_18007c9a0): the root is scanned with an empty relative prefix whose
    // directory hash is 0. Try the per-directory validated disk cache first.
    const std::wstring cache_path = folderCacheFilePath(base, full);
    if (!cache_path.empty() && tryLoadFlatCache(cache_path, full, added)) {
        recordProfileCount("AddFolder.CacheHit");
        return true;
    }

    std::unordered_set<std::wstring> visited_dirs;
    visited_dirs.insert(root_canonical);

    if (!cache_path.empty() && (resolved_root || root_ft != 0)) {
        std::vector<CachedDirStamp> dirs;
        std::vector<CachedFlatFile> files;
        dirs.reserve(1024);
        files.reserve(16384);
        dirs.push_back(CachedDirStamp{std::wstring(), root_ft});
        scanCollecting(added, full, root_canonical, 0, std::wstring(), 0, 0, visited_dirs, dirs, files);
        recordProfileCount("AddFolder.CacheMiss");
        if (files.size() >= kFlatCacheMinFiles) {
            saveFlatCache(cache_path, full, dirs, files);
        }
        return true;
    }

    scan(added, full, root_canonical, 0, std::wstring(), 0, visited_dirs);
    return true;
}

// FUN_18007bb80. `path` is the caller's path (empty for a root), `name` the directory name (the full folder for a root).
void WindowsFolderSet::scanTree(
    Folder& root, FsNode& node, std::wstring path, const std::wstring& canonical_dir,
    const std::wstring& name, bool set_name, bool recurse, int depth,
    std::unordered_set<std::wstring>& visited_dirs) {
    if (set_name) {
        node.hash = fileSystemNameHash(name);
        names_.tryEmplace(node.hash, name);
    }
    if (depth >= kMaxScanDepth) {
        return;
    }
    if (path.empty()) {
        path = name;
    } else {
        path += L"\\" + name;
    }
    WIN32_FIND_DATAW found{};
    HANDLE handle = FindFirstFileExW(
        (path + L"\\*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const std::wstring file_name = lowered(found.cFileName);
            const std::uint64_t key = fileSystemNameHash(file_name);
            if (node.files.find(key) != nullptr) {
                continue;  // the first file with a given name wins inside one node
            }
            FileEntry entry;
            entry.key = key;
            entry.id = root.next_id++;
            entry.extension_hash = kEmptyHash;
            entry.directory_hash = kEmptyHash;
            const std::wstring extension = extensionOf(file_name);
            if (!extension.empty()) {
                entry.extension_hash = fileSystemNameHash(extension);
                extension_names_.tryEmplace(entry.extension_hash, extension);
            }
            names_.tryEmplace(key, file_name);
            file_names_.tryEmplace(key, file_name);
            node.files.tryEmplace(key, entry);
        } else if (
            !(found.cFileName[0] == L'.' &&
              (found.cFileName[1] == L'\0' || (found.cFileName[1] == L'.' && found.cFileName[2] == L'\0'))) &&
            scanFolderAllowed(found.cFileName)) {
            const std::wstring directory = lowered(found.cFileName);
            std::wstring sub_canonical;
            if ((found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                std::uint64_t dummy_ft = 0;
                if (!resolveDirectoryTargetInfo(path + L"\\" + found.cFileName, sub_canonical, dummy_ft)) {
                    continue;
                }
            } else {
                sub_canonical = canonical_dir + L"\\" + directory;
            }
            if (!visited_dirs.insert(sub_canonical).second) {
                continue;
            }
            const std::uint64_t key = fileSystemNameHash(directory);
            if (auto* existing = node.children.find(key)) {
                if (recurse) {
                    scanTree(root, **existing, path, sub_canonical, directory, true, recurse, depth + 1, visited_dirs);
                }
                continue;
            }
            auto child = std::make_unique<FsNode>();
            child->path_hashes = node.path_hashes;
            child->path_hashes.push_back(node.hash);
            if (!recurse) {
                child->hash = key;
                names_.tryEmplace(key, directory);
            } else {
                scanTree(root, *child, path, sub_canonical, directory, true, recurse, depth + 1, visited_dirs);
            }
            node.children.tryEmplace(key, std::move(child));
        }
    } while (FindNextFileW(handle, &found));
    FindClose(handle);
}

// FUN_18007e6e0.
void WindowsFolderSet::applyAutoPaths() {
    for (const auto& auto_path : auto_paths_) {
        if (auto_path.components.empty()) {
            continue;  // the original reads the first component without checking; nothing sensible to match
        }
        for (auto it = folders_.rbegin(); it != folders_.rend(); ++it) {
            Folder& root = **it;
            bool present = false;
            for (const auto& slot : root.slots) {
                if (slot.key == auto_path.hash) {
                    present = true;
                    break;
                }
            }
            if (present) {
                continue;
            }
            FsNode* current = &root.node;
            for (const auto& component : auto_path.components) {
                auto* child = current->children.find(component.first);
                if (child == nullptr) {
                    current = nullptr;
                    break;
                }
                current = child->get();
            }
            if (current != nullptr) {
                root.slots.push_back(FsSlot{auto_path.hash, current});
            }
        }
    }
}

void WindowsFolderSet::scan(
    Folder& folder, const std::wstring& root, const std::wstring& canonical_dir,
    std::uint64_t prefix_hash, const std::wstring& prefix, int depth,
    std::unordered_set<std::wstring>& visited_dirs) {
    if (depth >= kMaxScanDepth) {
        return;
    }
    std::wstring directory = root;
    if (!prefix.empty()) {
        directory += L"\\" + prefix;
    }
    WIN32_FIND_DATAW found{};
    HANDLE handle = FindFirstFileExW(
        (directory + L"\\*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const std::wstring name = lowered(found.cFileName);
            const std::uint64_t key = fileSystemNameHash(name);
            if (folder.node.files.find(key) != nullptr) {
                continue;  // the first file with a given name wins
            }
            FileEntry entry;
            entry.key = key;
            entry.id = folder.next_id++;
            const std::wstring extension = extensionOf(name);
            entry.extension_hash = fileSystemNameHash(extension);
            entry.directory_hash = prefix_hash;
            if (extension == L"menu") {
                menu_files_.insert(name);
            }
            if (!extension.empty()) {
                extension_names_.tryEmplace(entry.extension_hash, extension);
            }
            names_.tryEmplace(key, name);
            file_names_.tryEmplace(key, name);
            folder.node.files.tryEmplace(key, entry);
        } else if (
            !(found.cFileName[0] == L'.' &&
              (found.cFileName[1] == L'\0' || (found.cFileName[1] == L'.' && found.cFileName[2] == L'\0'))) &&
            scanFolderAllowed(found.cFileName)) {
            const std::wstring name = lowered(found.cFileName);
            const std::wstring next = prefix.empty() ? name : prefix + L"\\" + name;
            std::wstring sub_canonical;
            if ((found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                std::uint64_t dummy_ft = 0;
                if (!resolveDirectoryTargetInfo(root + L"\\" + next, sub_canonical, dummy_ft)) {
                    continue;
                }
            } else {
                sub_canonical = canonical_dir + L"\\" + name;
            }
            if (!visited_dirs.insert(sub_canonical).second) {
                continue;
            }
            const std::uint64_t next_hash = fileSystemNameHash(next);
            names_.tryEmplace(next_hash, next);
            scan(folder, root, sub_canonical, next_hash, next, depth + 1, visited_dirs);
        }
    } while (FindNextFileW(handle, &found));
    FindClose(handle);
}

void WindowsFolderSet::scanCollecting(
    Folder& folder, const std::wstring& root, const std::wstring& canonical_dir,
    std::uint64_t prefix_hash, const std::wstring& prefix,
    std::uint32_t dir_index, int depth, std::unordered_set<std::wstring>& visited_dirs,
    std::vector<CachedDirStamp>& dirs, std::vector<CachedFlatFile>& files) {
    if (depth >= kMaxScanDepth) {
        return;
    }
    std::wstring directory = root;
    if (!prefix.empty()) {
        directory += L"\\" + prefix;
    }
    WIN32_FIND_DATAW found{};
    HANDLE handle = FindFirstFileExW(
        (directory + L"\\*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const std::wstring name = lowered(found.cFileName);
            const std::uint64_t key = fileSystemNameHash(name);
            if (folder.node.files.find(key) != nullptr) {
                continue;  // the first file with a given name wins
            }
            FileEntry entry;
            entry.key = key;
            entry.id = folder.next_id++;
            const std::wstring extension = extensionOf(name);
            entry.extension_hash = fileSystemNameHash(extension);
            entry.directory_hash = prefix_hash;
            if (extension == L"menu") {
                menu_files_.insert(name);
            }
            if (!extension.empty()) {
                extension_names_.tryEmplace(entry.extension_hash, extension);
            }
            names_.tryEmplace(key, name);
            file_names_.tryEmplace(key, name);
            folder.node.files.tryEmplace(key, entry);
            files.push_back(CachedFlatFile{dir_index, name});
        } else if (
            !(found.cFileName[0] == L'.' &&
              (found.cFileName[1] == L'\0' || (found.cFileName[1] == L'.' && found.cFileName[2] == L'\0'))) &&
            scanFolderAllowed(found.cFileName)) {
            const std::wstring name = lowered(found.cFileName);
            const std::wstring next = prefix.empty() ? name : prefix + L"\\" + name;
            const std::wstring sub_full = root + L"\\" + next;
            std::wstring sub_canonical;
            std::uint64_t sub_ft = 0;
            if ((found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                if (!resolveDirectoryTargetInfo(sub_full, sub_canonical, sub_ft)) {
                    continue;
                }
            } else {
                sub_canonical = canonical_dir + L"\\" + name;
                if (!getDirWriteTime(sub_full, sub_ft)) {
                    sub_ft = (static_cast<std::uint64_t>(found.ftLastWriteTime.dwHighDateTime) << 32) |
                             static_cast<std::uint64_t>(found.ftLastWriteTime.dwLowDateTime);
                }
            }
            if (!visited_dirs.insert(sub_canonical).second) {
                continue;
            }
            const std::uint64_t next_hash = fileSystemNameHash(next);
            names_.tryEmplace(next_hash, next);

            const std::uint32_t sub_idx = static_cast<std::uint32_t>(dirs.size());
            dirs.push_back(CachedDirStamp{next, sub_ft});
            scanCollecting(folder, root, sub_canonical, next_hash, next, sub_idx, depth + 1, visited_dirs, dirs, files);
        }
    } while (FindNextFileW(handle, &found));
    FindClose(handle);
}

bool WindowsFolderSet::tryLoadFlatCache(const std::wstring& cache_path, const std::wstring& full, Folder& folder) {
    HANDLE h = CreateFileW(cache_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 24 || sz.QuadPart > 128LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz.QuadPart));
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr);
    CloseHandle(h);
    if (!ok || got != buf.size()) return false;

    std::size_t off = 0;
    std::uint64_t magic = 0;
    std::uint32_t version = 0;
    std::wstring saved_root;
    if (!readU64Buf(buf.data(), buf.size(), off, magic) || magic != kFlatCacheMagic) return false;
    if (!readU32Buf(buf.data(), buf.size(), off, version) || version != kFlatCacheVersion) return false;
    if (!readWStringBuf(buf.data(), buf.size(), off, saved_root) || saved_root != full) return false;

    std::uint32_t dir_count = 0;
    if (!readU32Buf(buf.data(), buf.size(), off, dir_count) || dir_count == 0 || dir_count > 500000) return false;

    std::vector<std::wstring> dir_rels(dir_count);
    std::vector<std::uint64_t> dir_hashes(dir_count, 0);
    std::wstring check_path;
    check_path.reserve(full.size() + 260);
    for (std::uint32_t i = 0; i < dir_count; ++i) {
        std::uint64_t saved_ft = 0;
        if (!readWStringBuf(buf.data(), buf.size(), off, dir_rels[i]) ||
            !readU64Buf(buf.data(), buf.size(), off, saved_ft)) {
            return false;
        }
        check_path = full;
        if (!dir_rels[i].empty()) {
            check_path.push_back(L'\\');
            check_path += dir_rels[i];
        }
        std::uint64_t cur_ft = 0;
        if (!getDirWriteTime(check_path, cur_ft) || cur_ft != saved_ft) {
            return false;
        }
        dir_hashes[i] = dir_rels[i].empty() ? 0ULL : fileSystemNameHash(dir_rels[i]);
    }

    std::uint32_t file_count = 0;
    if (!readU32Buf(buf.data(), buf.size(), off, file_count) || file_count > 2000000) return false;

    // Validate all file records before mutating maps.
    struct RawFileRef {
        std::uint32_t dir_index;
        std::wstring name;
    };
    std::vector<RawFileRef> raw_files(file_count);
    for (std::uint32_t i = 0; i < file_count; ++i) {
        if (!readU32Buf(buf.data(), buf.size(), off, raw_files[i].dir_index) ||
            raw_files[i].dir_index >= dir_count ||
            !readWStringBuf(buf.data(), buf.size(), off, raw_files[i].name)) {
            return false;
        }
    }

    // All directories matched and payload is intact — populate exact WindowsFolderSet structures.
    for (std::uint32_t i = 1; i < dir_count; ++i) {
        if (!dir_rels[i].empty()) {
            names_.tryEmplace(dir_hashes[i], dir_rels[i]);
        }
    }
    for (std::uint32_t i = 0; i < file_count; ++i) {
        const std::wstring& name = raw_files[i].name;
        const std::uint64_t key = fileSystemNameHash(name);
        if (folder.node.files.find(key) != nullptr) {
            continue;
        }
        FileEntry entry;
        entry.key = key;
        entry.id = folder.next_id++;
        const std::wstring extension = extensionOf(name);
        entry.extension_hash = fileSystemNameHash(extension);
        entry.directory_hash = dir_hashes[raw_files[i].dir_index];
        if (extension == L"menu") {
            menu_files_.insert(name);
        }
        if (!extension.empty()) {
            extension_names_.tryEmplace(entry.extension_hash, extension);
        }
        names_.tryEmplace(key, name);
        file_names_.tryEmplace(key, name);
        folder.node.files.tryEmplace(key, entry);
    }
    return true;
}

void WindowsFolderSet::saveFlatCache(
    const std::wstring& cache_path, const std::wstring& full,
    const std::vector<CachedDirStamp>& dirs, const std::vector<CachedFlatFile>& files) const {
    std::vector<std::uint8_t> buf;
    buf.reserve(dirs.size() * 96 + files.size() * 64 + 1024);
    appendU64(buf, kFlatCacheMagic);
    appendU32(buf, kFlatCacheVersion);
    appendWString(buf, full);
    appendU32(buf, static_cast<std::uint32_t>(dirs.size()));
    for (const auto& d : dirs) {
        appendWString(buf, d.rel_path);
        appendU64(buf, d.last_write_ft);
    }
    appendU32(buf, static_cast<std::uint32_t>(files.size()));
    for (const auto& f : files) {
        appendU32(buf, f.dir_index);
        appendWString(buf, f.name);
    }

    const std::wstring tmp_path = cache_path + L".tmp";
    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr);
    CloseHandle(h);
    if (ok && written == buf.size()) {
        MoveFileExW(tmp_path.c_str(), cache_path.c_str(), MOVEFILE_REPLACE_EXISTING);
    } else {
        DeleteFileW(tmp_path.c_str());
    }
}

bool WindowsFolderSet::addAutoPath(std::wstring name) {
    joinAutoPathWorkers();
    const std::wstring normalized = normalizeFileSystemName(std::move(name));
    const std::uint64_t hash = fileSystemNameHash(normalized);
    for (const auto& existing : auto_paths_) {
        if (existing.hash == hash) {
            return false;
        }
    }
    AutoPath entry;
    entry.hash = hash;
    for (const auto& part : splitFileSystemName(normalized)) {
        entry.components.emplace_back(fileSystemNameHash(part), part);
    }
    auto_paths_.push_back(std::move(entry));
    // Every call applies the auto paths to the registered roots (FUN_180078cb0 ends with FUN_18007e6e0); only a tree has anything to match.
    applyAutoPaths();
    return true;
}

void WindowsFolderSet::addAutoPathForAllFolder(bool asynchronous) {
    if (!treeMode()) return;
    joinAutoPathWorkers();
    // 180079120 lists every directory (wide list slot 2, mode 1), snapshots the
    // existing hashes, and appends new path records without per-path attachment.
    std::vector<std::uint64_t> existing;
    existing.reserve(auto_paths_.size());
    for (const auto& path : auto_paths_) existing.push_back(path.hash);
    std::sort(existing.begin(), existing.end());
    for (const auto& name : list(L"", 1)) {
        const auto normalized = normalizeFileSystemName(name);
        const auto hash = fileSystemNameHash(normalized);
        if (std::binary_search(existing.begin(), existing.end(), hash)) continue;
        AutoPath path;
        path.hash = hash;
        for (const auto& component : splitFileSystemName(normalized))
            path.components.emplace_back(fileSystemNameHash(component), component);
        auto_paths_.push_back(std::move(path));
    }
    if (!asynchronous) {
        applyAutoPaths();
        return; // synchronous work does NOT set completion flags
    }
    if (job_completion_.allFinished()) return; // native one-shot completion guard
    releaseAddAutoPathJob();
    for (const auto& root : folders_)
        job_roots_.try_emplace(root->hash, std::make_unique<AutoPathRootMutex>());
    std::vector<std::thread> spawned;
    launchAutoPathWorkerRanges([this] { return static_cast<std::int32_t>(auto_paths_.size()); },
        [this, &spawned](std::int32_t worker, std::int32_t begin, std::int32_t end) {
            spawned.emplace_back([this, worker, begin, end] {
                attachAutoPathRange(begin, end);
                job_completion_.markFinished(static_cast<std::size_t>(worker));
            });
        });
    {
        std::lock_guard<std::mutex> lock(job_threads_mutex_);
        for (auto& t : spawned) {
            job_threads_.push_back(std::move(t));
        }
    }
}

void WindowsFolderSet::attachAutoPathRange(std::int32_t begin, std::int32_t end) {
    // 18007e300: paths in ascending range order, roots newest-first. Tree reads
    // occur outside the root lock; inspection and append use separate locks.
    for (auto index = begin; index < end; ++index) {
        const auto& path = auto_paths_[static_cast<std::size_t>(index)];
        if (path.components.empty()) continue; // retained empty-component normalization
        for (auto root_it = folders_.rbegin(); root_it != folders_.rend(); ++root_it) {
            auto& root = **root_it;
            auto* mutex = job_roots_.at(root.hash).get();
            mutex->lock();
            bool present = false;
            for (const auto& slot : root.slots) {
                if (slot.key == path.hash) { present = true; break; }
            }
            mutex->unlock();
            if (present) continue;
            FsNode* node = &root.node;
            for (const auto& component : path.components) {
                const auto* child = node->children.find(component.first);
                if (!child) { node = nullptr; break; }
                node = child->get();
            }
            if (node) {
                mutex->lock();
                root.slots.push_back(FsSlot{path.hash, node});
                mutex->unlock();
            }
        }
    }
}

bool WindowsFolderSet::isFinishedAddAutoPathJob(bool wait) const {
    const bool done = job_completion_.isFinished(wait, [this] { return treeMode(); },
                                                 [](int milliseconds) { Sleep(static_cast<DWORD>(milliseconds)); });
    if (done) {
        joinAutoPathWorkers();
    }
    return done;
}

void WindowsFolderSet::releaseAddAutoPathJob() {
    joinAutoPathWorkers();
    job_roots_.clear();
}

namespace {

class CacheWriter {
public:
    explicit CacheWriter(const std::wstring& path) : file_(path, std::ios::binary | std::ios::out | std::ios::trunc) {}
    bool ok() const { return static_cast<bool>(file_); }
    void u64(std::uint64_t value) { file_.write(reinterpret_cast<const char*>(&value), 8); }
    void u32(std::uint32_t value) { file_.write(reinterpret_cast<const char*>(&value), 4); }
    void text(const std::wstring& value) {
        u64(value.size());
        file_.write(reinterpret_cast<const char*>(value.data()), static_cast<std::streamsize>(value.size() * 2));
    }

private:
    std::ofstream file_;
};

class CacheReader {
public:
    explicit CacheReader(const std::wstring& path) : file_(path, std::ios::binary | std::ios::in) {
        if (file_) {
            file_.seekg(0, std::ios::end);
            remaining_ = static_cast<std::uint64_t>(file_.tellg());
            file_.seekg(0, std::ios::beg);
        }
    }
    bool open() const { return static_cast<bool>(file_); }
    bool good() const { return good_; }
    std::uint64_t u64() { std::uint64_t v = 0; raw(&v, 8); return v; }
    std::uint32_t u32() { std::uint32_t v = 0; raw(&v, 4); return v; }
    std::wstring chars(std::uint64_t count) {
        std::wstring value;
        if (count > remaining_ / 2) {
            good_ = false;
            return value;
        }
        value.resize(static_cast<std::size_t>(count));
        raw(value.data(), static_cast<std::size_t>(count) * 2);
        return value;
    }
    // A count that cannot fit in the rest of the file marks the stream bad.
    std::uint64_t count(std::uint64_t minimum_bytes_each) {
        const std::uint64_t value = u64();
        if (good_ && value > remaining_ / std::max<std::uint64_t>(1, minimum_bytes_each)) {
            good_ = false;
            return 0;
        }
        return good_ ? value : 0;
    }

private:
    void raw(void* destination, std::size_t size) {
        if (!good_ || size > remaining_) {
            good_ = false;
            std::memset(destination, 0, size);
            return;
        }
        file_.read(static_cast<char*>(destination), static_cast<std::streamsize>(size));
        remaining_ -= size;
    }

    std::ifstream file_;
    std::uint64_t remaining_ = 0;
    bool good_ = true;
};

} // namespace

namespace {

// FUN_180077310 (child) and the inline root part of FUN_18007f450: node hash, children (key + node), files (map key, entry key,
// extension hash, id), ancestor hashes, all in container list order.
void writeNode(CacheWriter& out, const FsNode& node) {
    out.u64(node.hash);
    out.u64(node.children.size());
    node.children.forEach([&](std::uint64_t key, const std::unique_ptr<FsNode>& child) {
        out.u64(key);
        writeNode(out, *child);
    });
    out.u64(node.files.size());
    node.files.forEach([&](std::uint64_t map_key, const FsFileEntry& entry) {
        out.u64(map_key);
        out.u64(entry.key);
        out.u64(entry.extension_hash);
        out.u32(static_cast<std::uint32_t>(entry.id));
    });
    out.u64(node.path_hashes.size());
    for (const std::uint64_t hash : node.path_hashes) {
        out.u64(hash);
    }
}

// FUN_180077480. The original recurses without a bound; a cache nested deeper than this is rejected instead of overflowing the stack.
constexpr int kMaxNodeDepth = 4096;

bool readNode(CacheReader& in, FsNode& node, int depth) {
    if (depth > kMaxNodeDepth) {
        return false;
    }
    node.hash = in.u64();
    const std::uint64_t children = in.count(24);
    for (std::uint64_t i = 0; i < children && in.good(); ++i) {
        const std::uint64_t key = in.u64();
        auto child = std::make_unique<FsNode>();
        if (!readNode(in, *child, depth + 1)) {
            return false;
        }
        node.children.tryEmplace(key, std::move(child));
    }
    const std::uint64_t files = in.count(28);
    for (std::uint64_t f = 0; f < files && in.good(); ++f) {
        FsFileEntry entry;
        const std::uint64_t map_key = in.u64();
        entry.key = in.u64();
        entry.extension_hash = in.u64();
        entry.id = in.u32();
        entry.directory_hash = 0;
        node.files.tryEmplace(map_key, entry);
    }
    const std::uint64_t path_hashes = in.count(8);
    for (std::uint64_t p = 0; p < path_hashes && in.good(); ++p) {
        node.path_hashes.push_back(in.u64());
    }
    return in.good();
}

} // namespace

bool WindowsFolderSet::serialize(const std::wstring& path, const std::wstring& base_directory) const {
    CacheWriter out(path);
    if (!out.ok()) {
        return false;
    }
    out.text(base_directory);
    out.u64(folders_.size());
    for (const auto& folder : folders_) {
        out.u64(folder->hash);   // R[0]
        writeNode(out, folder->node);
        out.u32(folder->next_id);   // id counter (+0xa8)
        out.u64(folder->slots.size());
        for (const auto& slot : folder->slots) {
            out.u64(slot.key);
            // The ancestor hashes of the slot's node, then the 8 bytes AT the node pointer: the node's own hash.
            const FsNode* node = slot.node;
            out.u64(node != nullptr ? node->path_hashes.size() : 0);
            if (node != nullptr) {
                for (const std::uint64_t hash : node->path_hashes) {
                    out.u64(hash);
                }
            }
            out.u64(node != nullptr ? node->hash : 0);
        }
    }
    out.u64(auto_paths_.size());
    for (const auto& entry : auto_paths_) {
        out.u64(entry.hash);
        out.u64(entry.hash);
        out.u64(entry.components.size());
        for (const auto& component : entry.components) {
            out.u64(component.first);
            out.text(component.second);
        }
    }
    const auto write_map = [&](const MsvcOrderedNameMap& map) {
        const auto items = map.entries();  // list order, as the original writes it
        out.u64(items.size());
        for (const auto& item : items) {
            out.u64(item.first);
            out.text(*item.second);
        }
    };
    write_map(names_);
    write_map(extension_names_);
    return true;
}

bool WindowsFolderSet::deserialize(const std::wstring& path, std::wstring& base_directory) {
    joinAutoPathWorkers();
    CacheReader in(path);
    if (!in.open()) {
        return false;
    }
    std::wstring base = in.chars(in.count(2));
    std::vector<std::unique_ptr<Folder>> folders;
    // Folder-vector elements whose node is found after every root is read (the path of ancestor hashes, then the node's own hash).
    struct Pending {
        Folder* root;
        std::size_t slot;
        std::vector<std::uint64_t> path;
        std::uint64_t node_hash;
    };
    std::vector<Pending> pending;
    const std::uint64_t folder_count = in.count(8);
    for (std::uint64_t i = 0; i < folder_count && in.good(); ++i) {
        auto folder = std::make_unique<Folder>();
        folder->hash = in.u64();
        if (!readNode(in, folder->node, 0)) {
            return false;
        }
        folder->next_id = in.u32();
        const std::uint64_t slots = in.count(24);
        for (std::uint64_t p = 0; p < slots && in.good(); ++p) {
            FsSlot slot;
            slot.key = in.u64();
            std::vector<std::uint64_t> hashes;
            const std::uint64_t length = in.count(8);
            for (std::uint64_t e = 0; e < length && in.good(); ++e) {
                hashes.push_back(in.u64());
            }
            const std::uint64_t node_hash = in.u64();
            if (slot.key == 0) {
                slot.node = &folder->node;
            } else {
                pending.push_back(Pending{folder.get(), folder->slots.size(), std::move(hashes), node_hash});
            }
            folder->slots.push_back(slot);
        }
        folders.push_back(std::move(folder));
    }
    // Resolve the pending elements: the root whose node hash is path[0], then the children along path[1..], then the child with the
    // node's own hash. The original leaves the pointer unset when a link is missing and dereferences it later; here the slot stays empty
    // and is skipped.
    for (const auto& item : pending) {
        if (item.path.empty()) {
            continue;
        }
        for (const auto& root : folders) {
            if (root->node.hash != item.path[0]) {
                continue;
            }
            FsNode* current = &root->node;
            for (std::size_t k = 1; k < item.path.size() && current != nullptr; ++k) {
                auto* child = current->children.find(item.path[k]);
                current = child != nullptr ? child->get() : nullptr;
            }
            if (current != nullptr) {
                auto* child = current->children.find(item.node_hash);
                item.root->slots[item.slot].node = child != nullptr ? child->get() : nullptr;
            }
            break;
        }
    }
    std::vector<AutoPath> auto_paths;
    const std::uint64_t auto_count = in.count(24);
    for (std::uint64_t i = 0; i < auto_count && in.good(); ++i) {
        AutoPath entry;
        entry.hash = in.u64();
        in.u64();
        const std::uint64_t components = in.count(16);
        for (std::uint64_t c = 0; c < components && in.good(); ++c) {
            const std::uint64_t hash = in.u64();
            entry.components.emplace_back(hash, in.chars(in.count(2)));
        }
        auto_paths.push_back(std::move(entry));
    }
    const auto read_map = [&](MsvcOrderedNameMap& map) {
        map.clear();
        const std::uint64_t count = in.count(16);
        for (std::uint64_t i = 0; i < count && in.good(); ++i) {
            const std::uint64_t key = in.u64();
            map.tryEmplace(key, in.chars(in.count(2)));
        }
    };
    MsvcOrderedNameMap names;
    MsvcOrderedNameMap extensions;
    read_map(names);
    read_map(extensions);
    if (!in.good()) {
        return false;
    }
    base_directory = std::move(base);
    folders_ = std::move(folders);
    auto_paths_ = std::move(auto_paths);
    names_ = std::move(names);
    extension_names_ = std::move(extensions);
    return true;
}

// FUN_18007db30: every ancestor name followed by a backslash.
std::wstring WindowsFolderSet::ancestorPath(const std::vector<std::uint64_t>& hashes) const {
    std::wstring out;
    for (const std::uint64_t hash : hashes) {
        out += nameOf(hash) + L"\\";
    }
    return out;
}

// The two listing lambdas of FUN_180079fe0: FUN_18007a7c0 (modes below 2: sub folders, recursive for mode 1) and FUN_18007ac90
// (other modes: files, recursive into the children for mode 3).
void WindowsFolderSet::listNode(const FsNode& node, const std::wstring& prefix, int mode, std::vector<std::wstring>& out) const {
    if (mode < 2) {
        node.children.forEach([&](std::uint64_t, const std::unique_ptr<FsNode>& child) {
            std::wstring entry = prefix + nameOf(child->hash) + L"\\";
            out.push_back(entry);
            if (mode == 1) {
                listNode(*child, entry, mode, out);
            }
        });
        return;
    }
    node.files.forEach([&](std::uint64_t key, const FsFileEntry&) { out.push_back(prefix + nameOf(key)); });
    if (mode == 3) {
        node.children.forEach([&](std::uint64_t, const std::unique_ptr<FsNode>& child) {
            listNode(*child, prefix + nameOf(child->hash) + L"\\", mode, out);
        });
    }
}

std::vector<std::wstring> WindowsFolderSet::list(const std::wstring& name, int mode) const {
    std::vector<const FsNode*> targets;
    std::wstring prefix;
    if (name.empty() || name == L"*") {
        // Every root's node, last registered first.
        for (auto it = folders_.rbegin(); it != folders_.rend(); ++it) {
            targets.push_back(&(*it)->node);
        }
    } else {
        prefix = normalizeFileSystemName(name) + L"\\";
        const auto parts = splitFileSystemName(prefix);
        if (parts.empty()) {
            return {};
        }
        // The nodes the name leads to from any element of any root's folder vector (roots and elements newest first).
        for (auto it = folders_.rbegin(); it != folders_.rend(); ++it) {
            for (auto slot = (*it)->slots.rbegin(); slot != (*it)->slots.rend(); ++slot) {
                const FsNode* current = slot->node;
                for (const auto& part : parts) {
                    if (current == nullptr) {
                        break;
                    }
                    const auto* child = current->children.find(fileSystemNameHash(part));
                    current = child != nullptr ? child->get() : nullptr;
                }
                if (current != nullptr) {
                    targets.push_back(current);
                }
            }
        }
    }
    std::vector<std::wstring> out;
    for (const FsNode* target : targets) {
        listNode(*target, prefix, mode, out);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::wstring> WindowsFolderSet::fileNameMap() const {
    std::vector<std::wstring> out;
    for (const auto* name : file_names_.values()) {
        out.push_back(*name);
    }
    return out;
}

std::wstring WindowsFolderSet::resolve(const std::wstring& name) const {
    auto parts = splitFileSystemName(normalizeFileSystemName(name));
    if (parts.empty()) {
        return {};
    }
    const std::uint64_t file_key = fileSystemNameHash(parts.back());
    parts.pop_back();
    // FUN_18007e8c0 walks the root list from its last element to its first (list node +8, the previous link), so the folder
    // registered last wins for a name present in several folders (observed against the original with two folders holding the
    // same file name); inside a root it walks the folder vector from its end.
    for (auto root_it = folders_.rbegin(); root_it != folders_.rend(); ++root_it) {
        // The original keeps one result string per root and does not clear it between folder-vector elements: text appended
        // by an element that failed further down stays in front of the next element's result.
        std::wstring result;
        for (auto slot = (*root_it)->slots.rbegin(); slot != (*root_it)->slots.rend(); ++slot) {
            const FsNode* node = slot->node;
            if (node == nullptr) {
                continue;
            }
            if (parts.empty()) {
                const FsFileEntry* entry = node->files.find(file_key);
                if (entry == nullptr) {
                    continue;
                }
                result = ancestorPath(node->path_hashes) + nameOf(node->hash) + L"\\";
                if (entry->directory_hash != kEmptyHash) {
                    result += nameOf(entry->directory_hash) + L"\\";
                }
                result += nameOf(entry->key);
                return result;
            }
            const auto* first = node->children.find(fileSystemNameHash(parts.front()));
            if (first == nullptr) {
                continue;
            }
            const FsNode* current = first->get();
            if (!node->path_hashes.empty()) {
                result += ancestorPath(node->path_hashes);
            }
            result += nameOf(node->hash) + L"\\" + nameOf(current->hash) + L"\\";
            bool complete = true;
            for (std::size_t i = 1; i < parts.size(); ++i) {
                const auto* next = current->children.find(fileSystemNameHash(parts[i]));
                if (next == nullptr) {
                    complete = false;
                    break;
                }
                current = next->get();
                result += nameOf(current->hash) + L"\\";
            }
            if (!complete) {
                continue;
            }
            const FsFileEntry* entry = current->files.find(file_key);
            if (entry == nullptr) {
                break;  // every directory matched but the file is missing: the original leaves this root's element loop
            }
            result += nameOf(entry->key);
            return result;
        }
    }
    return {};
}

} // namespace cm3d2::internal
