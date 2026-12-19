#include "warc_archive.h"
#include "aes_cbc_helper.h"
#include "msvc_utf8_facet.h"
#include "profiler.h"

#include "cm3d2/file_api.h"

#include <Windows.h>
#include <bcrypt.h>

#include <array>
#include <climits>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <unordered_map>

extern "C" {
// stb_image's fixed-output zlib decoder, compiled as C in stb_image_impl.c.
int stbi_zlib_decode_buffer(char* obuffer, int olen, const char* ibuffer, int ilen);
}

namespace cm3d2::internal {

struct WarcArchive::MountedStream {
    HANDLE handle = INVALID_HANDLE_VALUE;
    HANDLE mapping = nullptr;
    const unsigned char* view = nullptr;
    std::uint64_t view_size = 0;

    bool readBytes(std::uint64_t offset, void* destination, std::size_t count) const {
        if (view != nullptr) {
            if (offset > view_size || count > view_size - offset) return false;
            if (count != 0) std::memcpy(destination, view + offset, count);
            return true;
        }
        if (count > MAXDWORD) return false;
        LARGE_INTEGER target{};
        target.QuadPart = static_cast<LONGLONG>(offset);
        DWORD completed = 0;
        return SetFilePointerEx(handle, target, nullptr, FILE_BEGIN) != 0 &&
            ReadFile(handle, destination, static_cast<DWORD>(count), &completed, nullptr) != 0 && completed == count;
    }

    ~MountedStream() {
        if (view != nullptr) {
            UnmapViewOfFile(view);
            view = nullptr;
        }
        if (mapping != nullptr) {
            CloseHandle(mapping);
            mapping = nullptr;
        }
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
};

struct WarcArchive::NameCache {
    std::once_flag names_once;
    std::vector<WarcName> names;
    std::once_flag map_once;
    MsvcOrderedNameMap name_map;
};

namespace {

constexpr unsigned char kMagic[8] = {0x77, 0x61, 0x72, 0x63, 0xff, 0xaa, 0x45, 0xf1};
constexpr std::uint32_t kMinVersion = 1000;  // native: version > 999
constexpr std::uint32_t kTagRecords = 0;
constexpr std::uint32_t kTagParallel = 1;
constexpr std::uint32_t kTagData = 2;
constexpr std::uint32_t kTagNames = 3;
constexpr std::size_t kTableHeaderMin = 0x18;
constexpr std::size_t kRecordSize = 16;
constexpr int kMaxDirectoryDepth = 64;

// Fallback mutex used only when memory-mapping is unavailable.
std::mutex g_mounted_archive_reads;

struct SharedArchiveEntry {
    std::uint64_t file_size = 0;
    std::uint64_t mtime = 0;
    std::weak_ptr<const WarcArchive> archive;
};

std::mutex g_shared_archives_mutex;
std::unordered_map<std::wstring, SharedArchiveEntry> g_shared_archives;

struct RestoreFilePosition {
    HANDLE file;
    LARGE_INTEGER saved{};
    bool valid;
    explicit RestoreFilePosition(HANDLE input)
        : file(input), valid(SetFilePointerEx(input, LARGE_INTEGER{}, &saved, FILE_CURRENT) != 0) {}
    ~RestoreFilePosition() {
        if (valid) SetFilePointerEx(file, saved, nullptr, FILE_BEGIN);
    }
};

std::uint32_t readU32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
        (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t readU64(const unsigned char* p) {
    return static_cast<std::uint64_t>(readU32(p)) | (static_cast<std::uint64_t>(readU32(p + 4)) << 32);
}

bool readAt(HANDLE file, std::uint64_t offset, void* destination, std::size_t count) {
    if (count > MAXDWORD) return false;
    LARGE_INTEGER target{};
    target.QuadPart = static_cast<LONGLONG>(offset);
    DWORD completed = 0;
    return SetFilePointerEx(file, target, nullptr, FILE_BEGIN) != 0 &&
        ReadFile(file, destination, static_cast<DWORD>(count), &completed, nullptr) != 0 && completed == count;
}

// Native lowercasing touches only ASCII A-Z (full-width capitals are left alone).
wchar_t lowerAscii(wchar_t ch) {
    return ch >= L'A' && ch <= L'Z' ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
}

// FUN_18008ee40: lowercase, split on '\' (preferred) or '/', skip empty interior parts.
std::vector<std::wstring> splitComponents(std::wstring_view name) {
    std::wstring text(name);
    for (auto& ch : text) {
        ch = lowerAscii(ch);
    }
    std::vector<std::wstring> parts;
    std::size_t at = 0;
    for (;;) {
        std::size_t separator = text.find(L'\\', at);
        if (separator == std::wstring::npos) {
            separator = text.find(L'/', at);
        }
        if (separator == std::wstring::npos) {
            parts.push_back(text.substr(at));
            break;
        }
        if (separator != at) {
            parts.push_back(text.substr(at, separator - at));
        }
        at = separator + 1;
    }
    return parts;
}

// The 16-byte key stream the native derives from a seed (FUN_180075190).
std::array<unsigned char, 16> xshift16(std::uint32_t seed) {
    std::uint32_t state[4] = {0x075bcd15U, 0x159a55e5U, 0x1f123bb5U, seed};
    std::array<unsigned char, 16> out{};
    for (std::size_t i = 0; i < 4; ++i) {
        const std::uint32_t t = (state[0] << 11) ^ state[0];
        const std::uint32_t previous = state[3];
        const std::uint32_t next = (((previous >> 11) ^ t) >> 8) ^ previous ^ t;
        state[0] = state[1];
        state[1] = state[2];
        state[2] = previous;
        state[3] = next;
        std::memcpy(out.data() + i * 4, &next, 4);
    }
    return out;
}

// Crypt mode 2 (FUN_18010a140): AES-128-CBC. Key = xshift16(decoded size); IV =
// xshift16(trailer seed). The last 5 bytes are { pad ^ pad2, seed ^ 0xbfbfbfbf }.
bool carrierSize(const unsigned char* in, std::size_t length, std::size_t& decoded) {
    if (length < 5 || ((length + 0xfb) & 0xf) != 0) {
        return false;
    }
    const std::size_t cipher = length - 5;
    const std::size_t pad = in[cipher] ^ in[cipher + 1];
    if (pad >= 16 || pad > cipher) {
        return false;
    }
    decoded = cipher - pad;
    return true;
}

bool decryptCarrierRaw(const unsigned char* in, std::size_t length, std::uint32_t key_seed,
    unsigned char* out, std::size_t capacity, std::size_t& produced) {
    if (!carrierSize(in, length, produced) || produced > capacity) return false;
    const auto cipher = length - 5;
    const auto pad = cipher - produced;
    if (cipher == 0) return true;
    const auto key = xshift16(key_seed);
    const auto iv = xshift16(readU32(in + length - 4) ^ 0xbfbfbfbfU);
    return decryptAes128CbcTrimmed(key.data(), iv.data(), in, cipher, pad, out);
}

} // namespace

std::uint64_t archiveNameKey(std::wstring_view component) {
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (wchar_t ch : component) {
        const auto c = static_cast<std::uint32_t>(ch);
        h = (h ^ (c & 0xff)) * 0x100000001b3ULL;
        h = (h ^ ((c >> 8) & 0xff)) * 0x100000001b3ULL;
    }
    return h ^ (h >> 32);
}

// Tag 1 keys use the same FNV-1a fold over the UTF-8 bytes of the name.
std::uint64_t archiveNameKeyUtf8(std::wstring_view component) {
    const std::string bytes = msvc_utf8::toUtf8(std::wstring(component.substr(0, component.find(L'\0'))));
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char c : bytes) {
        h = (h ^ c) * 0x100000001b3ULL;
    }
    return h ^ (h >> 32);
}

std::shared_ptr<const WarcArchive> WarcArchive::tryGetShared(
    const std::wstring& normalized_path, std::uint64_t file_size, std::uint64_t mtime) {
    std::lock_guard<std::mutex> lock(g_shared_archives_mutex);
    const auto it = g_shared_archives.find(normalized_path);
    if (it == g_shared_archives.end()) {
        return nullptr;
    }
    auto locked = it->second.archive.lock();
    if (!locked) {
        g_shared_archives.erase(it);
        return nullptr;
    }
    if (it->second.file_size != file_size || it->second.mtime != mtime) {
        return nullptr;
    }
    return locked;
}

bool WarcArchive::openShared(
    const std::wstring& normalized_path, std::uint64_t file_size, std::uint64_t mtime,
    std::shared_ptr<const WarcArchive>& out, bool& cache_hit) {
    return openSharedCheckWarp(normalized_path, file_size, mtime, out, cache_hit) == OpenResult::Opened;
}

WarcArchive::OpenResult WarcArchive::openInternal(const std::wstring& path, WarcArchive& out, bool check_warp) {
    constexpr unsigned char kWarpMagic4[4] = {'w', 'a', 'r', 'p'};
    // 18008ab30 constructs Win32File, NOT FileNormalWindows; 180074520
    // opens GENERIC_READ / FILE_SHARE_READ / OPEN_EXISTING / READONLY.
    auto stream = std::make_shared<MountedStream>();
    stream->handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_READONLY, nullptr);
    if (stream->handle == INVALID_HANDLE_VALUE) return OpenResult::Failed;
    HANDLE file = stream->handle;
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length) || length.QuadPart < 4) return OpenResult::Failed;
    const std::uint64_t size = static_cast<std::uint64_t>(length.QuadPart);

    // Map the read-only archive into x64 virtual address space for lock-free zero-copy reads.
    // If mapping ever fails, fall back transparently to ReadFile.
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping != nullptr) {
        const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
        if (view != nullptr) {
            stream->mapping = mapping;
            stream->view = static_cast<const unsigned char*>(view);
            stream->view_size = size;
        } else {
            CloseHandle(mapping);
        }
    }

    unsigned char header[16] = {};
    const std::size_t head_len = size < sizeof(header) ? static_cast<std::size_t>(size) : sizeof(header);
    if (!stream->readBytes(0, header, head_len)) {
        return OpenResult::Failed;
    }
    if (check_warp && std::memcmp(header, kWarpMagic4, sizeof(kWarpMagic4)) == 0) {
        // Release mapping and handle immediately so the warp converter can overwrite on disk.
        stream.reset();
        return OpenResult::IsWarp;
    }
    if (size < 16 || std::memcmp(header, kMagic, sizeof(kMagic)) != 0 || readU32(header + 8) < kMinVersion) {
        return OpenResult::Failed;
    }

    if (!parseFromStream(path, std::move(stream), size, header, out)) {
        return OpenResult::Failed;
    }
    return OpenResult::Opened;
}

WarcArchive::OpenResult WarcArchive::openSharedCheckWarp(
    const std::wstring& normalized_path, std::uint64_t file_size, std::uint64_t mtime,
    std::shared_ptr<const WarcArchive>& out, bool& cache_hit) {
    cache_hit = false;
    if (auto existing = tryGetShared(normalized_path, file_size, mtime)) {
        out = std::move(existing);
        cache_hit = true;
        return OpenResult::Opened;
    }
    WarcArchive opened;
    const OpenResult res = openInternal(normalized_path, opened, true);
    if (res != OpenResult::Opened) {
        return res;
    }
    auto shared = std::make_shared<const WarcArchive>(std::move(opened));
    if (file_size != 0 || mtime != 0) {
        std::lock_guard<std::mutex> lock(g_shared_archives_mutex);
        for (auto it = g_shared_archives.begin(); it != g_shared_archives.end(); ) {
            if (it->second.archive.expired()) {
                it = g_shared_archives.erase(it);
            } else {
                ++it;
            }
        }
        g_shared_archives[normalized_path] = SharedArchiveEntry{file_size, mtime, shared};
    }
    out = std::move(shared);
    return OpenResult::Opened;
}

bool WarcArchive::open(const std::wstring& path, WarcArchive& out) {
    return openInternal(path, out, false) == OpenResult::Opened;
}

bool WarcArchive::parseFromStream(
    const std::wstring& path, std::shared_ptr<MountedStream> stream, std::uint64_t size,
    const unsigned char header[16], WarcArchive& out) {
    // Walk the section chain; a repeated tag replaces the earlier one, as the native map does.
    std::map<std::uint32_t, Section> sections;
    const std::uint32_t count = readU32(header + 12);
    std::uint64_t at = 16;
    for (std::uint32_t i = 0; i < count; ++i) {
        unsigned char entry[12];
        if (at + sizeof(entry) > size || !stream->readBytes(at, entry, sizeof(entry))) {
            return false;
        }
        Section section;
        section.payload = at + sizeof(entry);
        section.size = readU64(entry + 4);
        if (section.size > size - section.payload) {
            return false;
        }
        sections[readU32(entry)] = section;
        at = section.payload + section.size;
    }

    WarcArchive result;
    result.path_ = path;
    result.stream_ = std::move(stream);
    result.name_cache_ = std::make_shared<NameCache>();
    result.file_size_ = size;
    if (count == 0) {
        out = std::move(result);  // the native reports success without mounting anything
        return true;
    }
    if (!sections.count(kTagRecords) || !sections.count(kTagParallel) || !sections.count(kTagData)) {
        return false;
    }
    result.data_ = sections[kTagData];
    if (sections.count(kTagNames)) {
        result.names_section_ = sections[kTagNames];
        result.has_names_ = true;
    }

    const Section* sources[2] = {&sections[kTagRecords], &sections[kTagParallel]};
    for (int which = 0; which < 2; ++which) {
        const Section& source = *sources[which];
        if (source.size < kTableHeaderMin || source.size > 256ULL * 1024 * 1024) {
            return false;
        }
        if (result.stream_->view != nullptr) {
            result.table_ptr_[which] = result.stream_->view + source.payload;
            result.table_size_[which] = static_cast<std::size_t>(source.size);
        } else {
            result.tables_fallback_[which].resize(static_cast<std::size_t>(source.size));
            if (!readAt(result.stream_->handle, source.payload,
                        result.tables_fallback_[which].data(), result.tables_fallback_[which].size())) {
                return false;
            }
            result.table_ptr_[which] = result.tables_fallback_[which].data();
            result.table_size_[which] = result.tables_fallback_[which].size();
        }
        if (!result.tableValid(which, 0)) {
            return false;
        }
    }
    out = std::move(result);
    return true;
}

// A table is valid when its header and both record arrays lie inside the buffer.
bool WarcArchive::tableValid(int which, std::size_t table) const {
    const std::size_t sz = table_size_[which];
    const unsigned char* ptr = table_ptr_[which];
    if (ptr == nullptr || table > sz || sz - table < kTableHeaderMin) {
        return false;
    }
    const unsigned char* base = ptr + table;
    const std::uint64_t header = readU32(base);
    const std::uint64_t dirs = readU32(base + 0x10);
    const std::uint64_t files = readU32(base + 0x14);
    const std::uint64_t end = header + (dirs + files) * kRecordSize;
    return header >= kTableHeaderMin && end <= sz - table;
}

bool WarcArchive::lookupDirectory(int which, std::size_t table, std::uint64_t key, std::size_t& nested) const {
    if (!tableValid(which, table)) {
        return false;
    }
    const unsigned char* ptr = table_ptr_[which];
    const std::size_t sz = table_size_[which];
    const unsigned char* base = ptr + table;
    const std::uint64_t header = readU32(base);
    const std::uint64_t dirs = readU32(base + 0x10);
    std::uint64_t low = 0;
    std::uint64_t high = dirs;
    while (low < high) {
        const std::uint64_t mid = (low + high) / 2;
        if (readU64(base + header + mid * kRecordSize) < key) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    if (low == dirs || readU64(base + header + low * kRecordSize) != key) {
        return false;
    }
    const std::uint64_t relative = readU64(base + header + low * kRecordSize + 8);
    if (relative > sz - table) {
        return false;
    }
    nested = table + static_cast<std::size_t>(relative);
    return tableValid(which, nested);
}

// Files are searched with a lower bound on the sorted keys. When `recurse` is set and
// the key is missing, every directory is searched in turn (FUN_180089b30).
bool WarcArchive::lookupFile(int which, std::size_t table, std::uint64_t key, std::uint64_t& value, bool recurse) const {
    static thread_local int depth = 0;
    if (depth >= kMaxDirectoryDepth || !tableValid(which, table)) {
        return false;
    }
    const unsigned char* ptr = table_ptr_[which];
    const std::size_t sz = table_size_[which];
    const unsigned char* base = ptr + table;
    const std::uint64_t header = readU32(base);
    const std::uint64_t dirs = readU32(base + 0x10);
    const std::uint64_t files = readU32(base + 0x14);
    const unsigned char* records = base + header + dirs * kRecordSize;
    std::uint64_t low = 0;
    std::uint64_t high = files;
    while (low < high) {
        const std::uint64_t mid = (low + high) / 2;
        if (readU64(records + mid * kRecordSize) < key) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    if (low < files && readU64(records + low * kRecordSize) == key) {
        value = readU64(records + low * kRecordSize + 8);
        return true;
    }
    if (!recurse) {
        return false;
    }
    ++depth;
    bool found = false;
    for (std::uint64_t i = 0; i < dirs && !found; ++i) {
        const std::uint64_t relative = readU64(base + header + i * kRecordSize + 8);
        if (relative <= sz - table && tableValid(which, table + static_cast<std::size_t>(relative))) {
            found = lookupFile(which, table + static_cast<std::size_t>(relative), key, value, true);
        }
    }
    --depth;
    return found;
}

void WarcArchive::visitTableFiles(
    int which, std::size_t table, bool recurse,
    void (*callback)(std::uint64_t key, std::uint64_t value, void* user), void* user) const {
    if (which < 0 || which > 1 || callback == nullptr) return;
    visitTableFilesImpl(which, table, recurse, 0, callback, user);
}

void WarcArchive::visitTableFilesImpl(
    int which, std::size_t table, bool recurse, int depth,
    void (*callback)(std::uint64_t key, std::uint64_t value, void* user), void* user) const {
    if (depth >= kMaxDirectoryDepth || !tableValid(which, table)) {
        return;
    }
    const unsigned char* ptr = table_ptr_[which];
    const std::size_t sz = table_size_[which];
    const unsigned char* base = ptr + table;
    const std::uint64_t header = readU32(base);
    const std::uint64_t dirs = readU32(base + 0x10);
    const std::uint64_t files = readU32(base + 0x14);
    const unsigned char* file_records = base + header + dirs * kRecordSize;
    for (std::uint64_t i = 0; i < files; ++i) {
        const unsigned char* rec = file_records + i * kRecordSize;
        callback(readU64(rec), readU64(rec + 8), user);
    }
    if (!recurse) {
        return;
    }
    for (std::uint64_t i = 0; i < dirs; ++i) {
        const std::uint64_t relative = readU64(base + header + i * kRecordSize + 8);
        if (relative <= sz - table) {
            visitTableFilesImpl(which, table + static_cast<std::size_t>(relative), true, depth + 1, callback, user);
        }
    }
}

bool WarcArchive::find(std::wstring_view name, std::uint64_t& value, bool utf8_keys) const {
    // The native matches "name " to "name"; trailing spaces are dropped before splitting.
    while (!name.empty() && name.back() == L' ') {
        name.remove_suffix(1);
    }
    if (name.empty() || table_ptr_[0] == nullptr || table_size_[0] == 0) {
        return false;
    }
    const auto parts = splitComponents(name);
    if (parts.empty()) {
        return false;
    }
    const int which = utf8_keys ? 1 : 0;
    const auto key = [&](const std::wstring& part) {
        return utf8_keys ? archiveNameKeyUtf8(part) : archiveNameKey(part);
    };
    std::size_t table = 0;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        if (!lookupDirectory(which, table, key(parts[i]), table)) {
            return false;
        }
    }
    return lookupFile(which, table, key(parts.back()), value, parts.size() == 1);
}

// A section or member is { compress, crypt, decodedSize, payloadSize } + payload
// (FUN_180089760 / FUN_180089800).
bool WarcArchive::readSection(const Section& section, std::vector<unsigned char>& out) const {
    std::unique_ptr<std::byte[]> bytes;
    std::uint32_t size = 0;
    if (!readSectionOwned(section, bytes, size)) return false;
    const auto* first = reinterpret_cast<const unsigned char*>(bytes.get());
    out.assign(first, first + size);
    return true;
}

bool WarcArchive::readSectionOwned(const Section& section, std::unique_ptr<std::byte[]>& out, std::uint32_t& size) const {
    if (!stream_) return false;
    ProfileScope scope("ArchiveMember.Decode");

    unsigned char header[16];
    const unsigned char* mapped_payload = nullptr;
    std::vector<unsigned char> fallback_buf;
    std::uint32_t compress = 0;
    std::uint32_t crypt = 0;
    std::uint32_t decoded = 0;
    std::uint32_t length = 0;

    if (stream_->view != nullptr) {
        if (section.size < sizeof(header) ||
            section.payload > stream_->view_size ||
            sizeof(header) > stream_->view_size - section.payload) {
            return false;
        }
        std::memcpy(header, stream_->view + section.payload, sizeof(header));
        compress = readU32(header);
        crypt = readU32(header + 4);
        decoded = readU32(header + 8);
        length = readU32(header + 12);
        if (length > section.size - sizeof(header) ||
            section.payload + sizeof(header) > stream_->view_size ||
            length > stream_->view_size - (section.payload + sizeof(header))) {
            return false;
        }
        mapped_payload = stream_->view + section.payload + sizeof(header);
    } else {
        std::lock_guard<std::mutex> lock(g_mounted_archive_reads);
        HANDLE file = stream_->handle;
        RestoreFilePosition restore(file);
        if (!restore.valid || section.size < sizeof(header) || !readAt(file, section.payload, header, sizeof(header))) {
            return false;
        }
        compress = readU32(header);
        crypt = readU32(header + 4);
        decoded = readU32(header + 8);
        length = readU32(header + 12);
        if (length > section.size - sizeof(header)) {
            return false;
        }
        fallback_buf.resize(length);
        if (length != 0 && !readAt(file, section.payload + sizeof(header), fallback_buf.data(), fallback_buf.size())) {
            return false;
        }
        mapped_payload = fallback_buf.data();
    }

    auto result = std::make_unique<std::byte[]>(decoded);
    const unsigned char* src = mapped_payload;
    std::size_t src_len = length;
    std::vector<unsigned char> work;

    if (crypt == 1) {
        if (compress == 0) {
            if (src_len < decoded) return false;
            if (decoded != 0) {
                std::memcpy(result.get(), src, decoded);
                auto* dst = reinterpret_cast<unsigned char*>(result.get());
                const std::size_t n = decoded < 16 ? decoded : 16;
                for (std::size_t i = 0; i < n; ++i) {
                    dst[i] ^= 0xcf;
                }
            }
            size = decoded;
            out = std::move(result);
            return true;
        }
        work.assign(src, src + src_len);
        for (std::size_t i = 0; i < work.size() && i < 16; ++i) {
            work[i] ^= 0xcf;
        }
        src = work.data();
        src_len = work.size();
    } else if (crypt == 2) {
        if (compress == 0) {
            std::size_t produced = 0;
            if (!decryptCarrierRaw(src, src_len, decoded,
                                   reinterpret_cast<unsigned char*>(result.get()), decoded, produced) ||
                produced != decoded) {
                return false;
            }
            size = decoded;
            out = std::move(result);
            return true;
        }
        std::size_t plain_size = 0;
        if (!carrierSize(src, src_len, plain_size)) return false;
        work.resize(plain_size);
        std::size_t produced = 0;
        if (!decryptCarrierRaw(src, src_len, decoded, work.data(), work.size(), produced)) return false;
        src = work.data();
        src_len = produced;
    }

    if (compress == 1) {
        if (decoded > static_cast<std::uint32_t>(INT_MAX) || src_len > static_cast<std::size_t>(INT_MAX)) return false;
        const int produced = stbi_zlib_decode_buffer(reinterpret_cast<char*>(result.get()),
            static_cast<int>(decoded), reinterpret_cast<const char*>(src), static_cast<int>(src_len));
        if (produced < 0 || static_cast<std::uint32_t>(produced) != decoded) return false;
    } else if (src_len < decoded) {
        return false;
    } else if (decoded != 0) {
        std::memcpy(result.get(), src, decoded);
    }
    size = decoded;
    out = std::move(result);
    return true;
}

bool WarcArchive::read(std::uint64_t value, std::vector<unsigned char>& out) const {
    if (value > data_.size) {
        return false;
    }
    Section member;
    member.payload = data_.payload + value;
    member.size = data_.size - value;
    return readSection(member, out);
}

bool WarcArchive::readOwned(std::uint64_t value, std::unique_ptr<std::byte[]>& out, std::uint32_t& size) const {
    if (value > data_.size) return false;
    return readSectionOwned(Section{data_.payload + value, data_.size - value}, out, size);
}

bool WarcArchive::readHead(unsigned char* out, std::size_t size) const {
    if (!stream_) return false;
    if (stream_->view != nullptr) {
        const std::size_t to_copy = static_cast<std::size_t>(
            size < stream_->view_size ? size : stream_->view_size);
        if (to_copy != 0) {
            std::memcpy(out, stream_->view, to_copy);
        }
        return true;
    }
    std::lock_guard<std::mutex> lock(g_mounted_archive_reads);
    HANDLE file = stream_->handle;
    RestoreFilePosition restore(file);
    if (!restore.valid || size > MAXDWORD || !SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN)) return false;
    DWORD completed = 0;
    ReadFile(file, out, static_cast<DWORD>(size), &completed, nullptr); // short-read tail stays untouched
    return true;
}

const std::vector<WarcName>& WarcArchive::names() const {
    static const std::vector<WarcName> empty;
    if (!name_cache_) return empty;
    std::call_once(name_cache_->names_once, [this] {
        std::vector<unsigned char> buffer;
        if (!has_names_ || !readSection(names_section_, buffer)) {
            return;
        }
        std::size_t at = 0;
        while (at + 12 <= buffer.size()) {
            WarcName entry;
            entry.key = readU64(buffer.data() + at);
            const std::size_t characters = readU32(buffer.data() + at + 8);
            at += 12;
            if (characters > (buffer.size() - at) / 2) {
                break;
            }
            entry.name.resize(characters);
            std::memcpy(entry.name.data(), buffer.data() + at, characters * 2);
            at += characters * 2;
            name_cache_->names.push_back(std::move(entry));
        }
    });
    return name_cache_->names;
}

const MsvcOrderedNameMap& WarcArchive::nameMap() const {
    static const MsvcOrderedNameMap empty;
    if (!name_cache_) return empty;
    std::call_once(name_cache_->map_once, [this] {
        for (const auto& entry : names()) {
            name_cache_->name_map.tryEmplace(entry.key, entry.name);
        }
    });
    return name_cache_->name_map;
}

bool WarcArchive::descendDirectories(
    int which, std::size_t table, const std::vector<std::uint64_t>& keys, std::size_t& out) const {
    if (which < 0 || which > 1 || !tableValid(which, table)) {
        return false;
    }
    for (const auto key : keys) {
        if (!lookupDirectory(which, table, key, table)) {
            return false;
        }
    }
    out = table;
    return true;
}

bool WarcArchive::lookupInTable(
    int which, std::size_t table, std::uint64_t key, bool recurse, std::uint64_t& value) const {
    if (which < 0 || which > 1 || !tableValid(which, table)) {
        return false;
    }
    return lookupFile(which, table, key, value, recurse);
}

bool WarcArchive::readTable(int which, std::size_t table, TableContents& out) const {
    if (which < 0 || which > 1 || !tableValid(which, table)) {
        return false;
    }
    const unsigned char* ptr = table_ptr_[which];
    const std::size_t sz = table_size_[which];
    const unsigned char* base = ptr + table;
    const std::uint64_t header = readU32(base);
    const std::uint64_t dirs = readU32(base + 0x10);
    const std::uint64_t files = readU32(base + 0x14);
    out.files.clear();
    out.directories.clear();
    for (std::uint64_t i = 0; i < dirs; ++i) {
        const auto* record = base + header + i * kRecordSize;
        const std::uint64_t relative = readU64(record + 8);
        if (relative > sz - table) {
            continue;
        }
        out.directories.emplace_back(readU64(record), table + static_cast<std::size_t>(relative));
    }
    for (std::uint64_t i = 0; i < files; ++i) {
        const auto* record = base + header + (dirs + i) * kRecordSize;
        out.files.emplace_back(readU64(record), readU64(record + 8));
    }
    return true;
}

} // namespace cm3d2::internal
