#include "file_system_archive.h"

#include "file_system_windows.h"
#include "profiler.h"

#include <algorithm>
#include <fstream>
#include <mutex>

namespace cm3d2::internal {

ArchiveFolderSet::~ArchiveFolderSet() {
    joinAutoPathWorkers();
}

void ArchiveFolderSet::joinAutoPathWorkers() const {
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

void ArchiveFolderSet::invalidateIndex() const {
    std::unique_lock<std::shared_mutex> lock(index_mutex_);
    bare_index_valid_[0] = false;
    bare_index_valid_[1] = false;
}

void ArchiveFolderSet::setTreeMode(bool enabled) {
    if (tree_mode_.exchange(enabled, std::memory_order_acq_rel) != enabled) {
        invalidateIndex();
    }
}

bool ArchiveFolderSet::addArchive(const std::wstring& normalized_path) {
    const std::uint64_t id = fileSystemNameHash(normalized_path);
    if (isMounted(id)) {
        return true;
    }
    WarcArchive archive;
    if (!WarcArchive::open(normalized_path, archive)) {
        return false;
    }
    return addArchiveShared(normalized_path, std::make_shared<const WarcArchive>(std::move(archive)));
}

bool ArchiveFolderSet::addArchiveShared(const std::wstring& normalized_path, std::shared_ptr<const WarcArchive> archive) {
    if (!archive) {
        return false;
    }
    joinAutoPathWorkers();
    const std::uint64_t id = fileSystemNameHash(normalized_path);
    if (isMounted(id)) {
        return true;
    }
    Entry entry;
    entry.archive = std::move(archive);
    entry.id = id;
    entry.path = normalized_path;
    entry.tables[0].push_back(0);
    entry.tables[1].push_back(0);
    {
        ProfileScope menu_scope("ArchiveMount.MenuRegistration");
        // FUN_180089f50: every tag 3 name whose extension is exactly "menu" joins the menu set.
        for (const auto& item : entry.archive->names()) {
            const auto dot = item.name.rfind(L'.');
            std::wstring extension = dot == std::wstring::npos ? std::wstring() : item.name.substr(dot + 1);
            while (!extension.empty() && extension.back() == L' ') {
                extension.pop_back();
            }
            if (extension == L"menu") {
                menu_files_.insert(item.name);
            }
        }
    }
    const std::size_t idx = archives_.size();
    archives_.push_back(std::move(entry));
    mounted_ids_.insert(id);
    id_to_index_[id] = idx;
    {
        ProfileScope ap_scope("ArchiveMount.ApplyAutoPaths");
        applyAutoPaths();
    }
    invalidateIndex();
    return true;
}

bool ArchiveFolderSet::readMountedHead(std::uint64_t id, unsigned char* out, std::size_t size) const {
    const auto it = id_to_index_.find(id);
    if (it == id_to_index_.end()) {
        return false;
    }
    return archives_[it->second].archive->readHead(out, size);
}

void ArchiveFolderSet::applyAutoPaths() {
    for (auto& path : auto_paths_) {
        for (auto& entry : archives_) {
            if (!path.processed.insert(entry.id).second) {
                continue;
            }
            for (int which = 0; which < 2; ++which) {
                if (path.keys[which].empty()) {
                    continue;
                }
                std::size_t table = 0;
                if (entry.archive->descendDirectories(which, 0, path.keys[which], table)) {
                    std::lock_guard<std::mutex> tlock(*entry.tables_mutex);
                    entry.tables[which].push_back(table);
                }
            }
        }
    }
}

ArchiveFolderSet::AutoPath ArchiveFolderSet::makeAutoPath(std::wstring name) {
    const auto parts = splitFileSystemName(normalizeFileSystemName(std::move(name)));
    AutoPath path;
    for (const auto& part : parts) {
        path.keys[0].push_back(archiveNameKey(part));
        path.keys[1].push_back(archiveNameKeyUtf8(part));
    }
    return path;
}

bool ArchiveFolderSet::addAutoPath(std::wstring name) {
    joinAutoPathWorkers();
    auto path = makeAutoPath(std::move(name));
    for (const auto& existing : auto_paths_) {
        if (existing.keys[0] == path.keys[0] && existing.keys[1] == path.keys[1]) {
            return false;
        }
    }
    auto_paths_.push_back(std::move(path));
    applyAutoPaths();
    invalidateIndex();
    return true;
}

void ArchiveFolderSet::addAutoPathForAllFolder(bool asynchronous) {
    if (!treeMode()) return;
    joinAutoPathWorkers();
    // 18008b7a0: collect all directory names, compare both key vectors against
    // the original path-record snapshot, append without synchronous attachment.
    const auto existing_count = auto_paths_.size();
    for (const auto& name : list(L"", 1)) {
        auto path = makeAutoPath(name);
        bool duplicate = false;
        for (std::size_t i = 0; i < existing_count; ++i) {
            if (auto_paths_[i].keys[0] == path.keys[0] && auto_paths_[i].keys[1] == path.keys[1]) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) auto_paths_.push_back(std::move(path));
    }
    if (!asynchronous) {
        applyAutoPaths();
        invalidateIndex();
        return; // no completion-flag writes in the synchronous helper
    }
    if (job_completion_.allFinished()) return;
    releaseAddAutoPathJob();
    if (job_roots_.capacity() < archives_.size()) job_roots_.reserve(archives_.size());
    const auto capacity = job_roots_.capacity();
    for (std::size_t i = 0; i < capacity; ++i) job_roots_.push_back(std::make_unique<AutoPathRootMutex>());
    invalidateIndex();
    std::vector<std::thread> spawned;
    launchAutoPathWorkerRanges([this] { return static_cast<std::int32_t>(auto_paths_.size()); },
        [this, &spawned](std::int32_t worker, std::int32_t begin, std::int32_t end) {
            spawned.emplace_back([this, worker, begin, end] {
                attachAutoPathRange(begin, end);
                invalidateIndex();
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

void ArchiveFolderSet::attachAutoPathRange(std::int32_t begin, std::int32_t end) {
    // 18008f780: each path belongs to one worker. Archives are visited in forward
    // list order; processed IDs are recorded even when the directory is absent.
    for (auto index = begin; index < end; ++index) {
        auto& path = auto_paths_[static_cast<std::size_t>(index)];
        for (std::size_t root_index = 0; root_index < archives_.size(); ++root_index) {
            auto& entry = archives_[root_index];
            if (!path.processed.insert(entry.id).second) continue;
            for (int which = 0; which < 2; ++which) {
                if (path.keys[which].empty()) continue;
                std::size_t table = 0;
                if (entry.archive->descendDirectories(which, 0, path.keys[which], table)) {
                    std::lock_guard<std::mutex> guard(*entry.tables_mutex);
                    entry.tables[which].push_back(table);
                }
            }
        }
    }
}

bool ArchiveFolderSet::isFinishedAddAutoPathJob(bool wait) const {
    const bool done = job_completion_.isFinished(wait, [this] { return treeMode(); },
                                                 [](int milliseconds) { Sleep(static_cast<DWORD>(milliseconds)); });
    if (done) {
        joinAutoPathWorkers();
        invalidateIndex();
    }
    return done;
}

void ArchiveFolderSet::releaseAddAutoPathJob() {
    // Join active workers before clearing per-job state so no thread can dereference freed memory.
    joinAutoPathWorkers();
    job_roots_.clear();
}

void ArchiveFolderSet::rebuildBareIndexLocked(int which, bool tree_mode) const {
    ProfileScope scope("GetFile.Archive.IndexBuild");
    auto& index = bare_index_[which];
    index.clear();
    if (!archives_.empty()) {
        index.reserve(archives_.size() * 64);
    }

    struct BuilderState {
        std::unordered_map<std::uint64_t, BareIndexEntry>* index;
        const WarcArchive* current_archive;
        std::unordered_set<std::uint64_t> blocked_get;
        std::unordered_set<std::uint64_t> blocked_exists;
    };

    BuilderState state{&index, nullptr, {}, {}};

    auto visit_cb = [](std::uint64_t key, std::uint64_t value, void* user) {
        auto* st = static_cast<BuilderState*>(user);
        auto& slot = (*st->index)[key];
        const bool need_get = (slot.get_hit.archive == nullptr) &&
            (st->blocked_get.empty() || st->blocked_get.find(key) == st->blocked_get.end());
        const bool need_exists = (slot.exists_hit.archive == nullptr) &&
            (st->blocked_exists.empty() || st->blocked_exists.find(key) == st->blocked_exists.end());
        if (!need_get && !need_exists) {
            return;
        }

        if (need_get) {
            if (static_cast<std::int64_t>(value) >= 0) {
                slot.get_hit.archive = st->current_archive;
                slot.get_hit.value = value;
            } else {
                // Negative value terminates search in THIS archive for for_get_file,
                // allowing older archives to satisfy it.
                st->blocked_get.insert(key);
            }
        }
        if (need_exists) {
            if (value != ~0ULL) {
                slot.exists_hit.archive = st->current_archive;
                slot.exists_hit.value = value;
            } else {
                // ~0ULL terminates search in THIS archive for IsExistentFile.
                st->blocked_exists.insert(key);
            }
        }
    };

    const bool recurse = !tree_mode;
    std::vector<std::size_t> tables_copy;
    for (auto it = archives_.rbegin(); it != archives_.rend(); ++it) {
        state.current_archive = it->archive.get();
        state.blocked_get.clear();
        state.blocked_exists.clear();
        {
            std::lock_guard<std::mutex> tlock(*it->tables_mutex);
            tables_copy = it->tables[which];
        }
        for (auto table = tables_copy.rbegin(); table != tables_copy.rend(); ++table) {
            it->archive->visitTableFiles(which, *table, recurse, visit_cb, &state);
        }
    }

    bare_index_tree_mode_[which] = tree_mode;
    bare_index_valid_[which] = true;
}

bool ArchiveFolderSet::find(const std::wstring& name, bool for_get_file, Hit& hit, bool wide_keys) const {
    const auto parts = splitFileSystemName(normalizeFileSystemName(name));
    if (parts.empty()) {
        return false;
    }
    std::vector<std::uint64_t> keys;
    for (const auto& part : parts) {
        keys.push_back(wide_keys ? archiveNameKey(part) : archiveNameKeyUtf8(part));
    }
    return findKeys(keys, wide_keys ? 0 : 1, for_get_file, hit);
}

bool ArchiveFolderSet::findHashes(const std::vector<std::uint64_t>& keys, bool for_get_file, Hit& hit) const {
    return findKeys(keys, 1, for_get_file, hit);
}

bool ArchiveFolderSet::findWideHashes(const std::vector<std::uint64_t>& keys, bool for_get_file, Hit& hit) const {
    return findKeys(keys, 0, for_get_file, hit);
}

// FUN_18008db40 / FUN_18008e420 (tag 1) and FUN_18008d6e0 / FUN_18008dfc0 (tag 0) after the name has become hashes.
bool ArchiveFolderSet::findKeys(const std::vector<std::uint64_t>& keys, int which, bool for_get_file, Hit& hit) const {
    if (keys.empty() || archives_.empty()) {
        return false;
    }

    // Fast O(1) flat index path for bare filenames (99%+ of game lookups).
    if (keys.size() == 1) {
        const bool cur_tree = treeMode();
        {
            std::shared_lock<std::shared_mutex> slock(index_mutex_);
            if (bare_index_valid_[which] && bare_index_tree_mode_[which] == cur_tree) {
                const auto it = bare_index_[which].find(keys[0]);
                if (it == bare_index_[which].end()) {
                    return false;
                }
                const Hit& chosen = for_get_file ? it->second.get_hit : it->second.exists_hit;
                if (chosen.archive == nullptr) {
                    return false;
                }
                hit = chosen;
                return true;
            }
        }
        {
            std::unique_lock<std::shared_mutex> ulock(index_mutex_);
            if (!bare_index_valid_[which] || bare_index_tree_mode_[which] != cur_tree) {
                rebuildBareIndexLocked(which, cur_tree);
            }
            const auto it = bare_index_[which].find(keys[0]);
            if (it == bare_index_[which].end()) {
                return false;
            }
            const Hit& chosen = for_get_file ? it->second.get_hit : it->second.exists_hit;
            if (chosen.archive == nullptr) {
                return false;
            }
            hit = chosen;
            return true;
        }
    }

    const std::vector<std::uint64_t> directories(keys.begin(), keys.end() - 1);
    const auto accepted = [&](std::uint64_t value) {
        return for_get_file ? static_cast<std::int64_t>(value) >= 0 : value != ~0ULL;
    };
    std::vector<std::size_t> tables_copy;
    for (auto it = archives_.rbegin(); it != archives_.rend(); ++it) {
        {
            std::lock_guard<std::mutex> tlock(*it->tables_mutex);
            tables_copy = it->tables[which];
        }
        for (auto table = tables_copy.rbegin(); table != tables_copy.rend(); ++table) {
            std::uint64_t value = 0;
            std::size_t child = 0;
            const bool found = it->archive->descendDirectories(which, *table, directories, child) &&
                it->archive->lookupInTable(which, child, keys.back(), false, value);
            if (!found) {
                continue;
            }
            if (accepted(value)) {
                hit.archive = it->archive.get();
                hit.value = value;
                return true;
            }
            break;  // a record with a negative value ends the search in this archive
        }
    }
    return false;
}

std::wstring ArchiveFolderSet::nameOf(std::uint64_t key) const {
    for (const auto& entry : archives_) {
        if (const auto* name = entry.archive->nameMap().find(key)) {
            return *name;
        }
    }
    return {};
}

void ArchiveFolderSet::listTable(const WarcArchive& archive, std::size_t table, const std::wstring& prefix, int mode,
    std::vector<std::wstring>& out) const {
    WarcArchive::TableContents contents;
    if (!archive.readTable(0, table, contents)) {
        return;
    }
    const auto& local_names = archive.nameMap();
    auto resolve_name = [&](std::uint64_t key) -> std::wstring {
        if (const auto* found = local_names.find(key)) {
            return *found;
        }
        return nameOf(key);
    };
    if (mode >= 2) {
        for (const auto& file : contents.files) {
            out.push_back(prefix + resolve_name(file.first));
        }
    }
    for (const auto& directory : contents.directories) {
        const std::wstring name = prefix + resolve_name(directory.first) + L"\\";
        if (mode < 2) {
            out.push_back(name);
        }
        if (mode == 1 || mode == 3) {
            listTable(archive, directory.second, name, mode, out);
        }
    }
}

std::vector<std::wstring> ArchiveFolderSet::list(const std::wstring& name, int mode) const {
    std::vector<std::wstring> out;
    std::wstring prefix;
    std::vector<std::uint64_t> keys;
    const bool everything = name.empty() || name == L"*";
    if (!everything) {
        prefix = normalizeFileSystemName(name) + L"\\";
        for (const auto& part : splitFileSystemName(prefix)) {
            keys.push_back(archiveNameKey(part));
        }
    }
    for (const auto& entry : archives_) {
        std::size_t table = 0;
        if (!everything && !entry.archive->descendDirectories(0, 0, keys, table)) {
            continue;
        }
        listTable(*entry.archive, table, prefix, mode, out);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::wstring> ArchiveFolderSet::nameMapLastArchive() const {
    std::vector<std::wstring> out;
    if (archives_.empty()) {
        return out;
    }
    for (const auto* name : archives_.back().archive->nameMap().values()) {
        out.push_back(*name);
    }
    return out;
}

} // namespace cm3d2::internal
