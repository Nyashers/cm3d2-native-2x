#include "cm3d2/csv_api.h"
#include "aes_cbc_helper.h"
#include "file_api_internal.h"
#include "profiler.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

namespace {

constexpr std::uint32_t kDecodedCsvMagic = 0xff767377U;
/* Copied by the DLL's startup initializer from its read-only image constant. */
constexpr std::array<unsigned char, 16> kCsvAesKey{
    0xaa, 0xc9, 0xd2, 0x35,
    0x22, 0x87, 0x20, 0xf2,
    0x40, 0xc5, 0x61, 0x7c,
    0x01, 0xdf, 0x66, 0x54
};

struct Cell {
    std::uint32_t offset = 0;
    std::uint32_t stored_size = 0;
};

struct DecodedCsvBlob {
    std::unique_ptr<std::byte[]> bytes;
    std::uint64_t size = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::size_t blob_offset = 0;
    std::vector<Cell> cells;
};

struct CsvParserState {
    std::shared_ptr<const DecodedCsvBlob> blob;
};

/* Matches the observed outer allocation: parser, decoded buffer, byte count. */
struct CsvHandleLayout {
    CsvParserState* parser = nullptr;
    std::byte* decoded = nullptr;  // non-owning alias into parser->blob->bytes
    std::uint64_t decoded_size = 0;
};

static_assert(sizeof(CsvHandleLayout) == 0x18);

// Bounded in-memory cache of decrypted + parsed .nei tables keyed by content fingerprint.
// Avoids repeated AES decryption and descriptor parsing when the same .nei is reopened.
struct CsvCacheKey {
    std::uint64_t size = 0;
    std::uint64_t hash1 = 0;
    std::uint64_t hash2 = 0;
    std::uint32_t trailer = 0;

    bool operator==(const CsvCacheKey& other) const {
        return size == other.size && hash1 == other.hash1 &&
               hash2 == other.hash2 && trailer == other.trailer;
    }
};

struct CsvCacheKeyHash {
    std::size_t operator()(const CsvCacheKey& k) const noexcept {
        std::uint64_t h = k.hash1 ^ (k.hash2 * 0x9e3779b97f4a7c15ULL);
        h ^= (k.size * 0xbf58476d1ce4e5b9ULL) ^ k.trailer;
        return static_cast<std::size_t>(h ^ (h >> 32));
    }
};

constexpr std::size_t kMaxCachedCsvEntries = 2048;
constexpr std::size_t kMaxCachedCsvBytes = 64ULL * 1024 * 1024;

std::mutex g_csv_cache_mutex;
std::unordered_map<CsvCacheKey, std::shared_ptr<const DecodedCsvBlob>, CsvCacheKeyHash> g_csv_cache;
std::size_t g_csv_cache_bytes = 0;

CsvHandleLayout* handle(CM3D2_CsvHandle csv) {
    return static_cast<CsvHandleLayout*>(csv);
}

const CsvHandleLayout* handle(const void* csv) {
    return static_cast<const CsvHandleLayout*>(csv);
}

std::uint32_t readU32(const std::byte* source) {
    std::uint32_t value = 0;
    std::memcpy(&value, source, sizeof(value));
    return value;
}

CsvCacheKey fingerprintCarrier(const std::byte* data, std::uint64_t size) {
    CsvCacheKey key{};
    key.size = size;
    if (size >= 4) {
        key.trailer = readU32(data + size - 4);
    }
    std::uint64_t h1 = 0xcbf29ce484222325ULL;
    std::uint64_t h2 = 0x84222325cbf29ce4ULL;
    const auto* p = reinterpret_cast<const unsigned char*>(data);
    const std::size_t n = static_cast<std::size_t>(size);
    std::size_t i = 0;
    while (i + 8 <= n) {
        std::uint64_t word = 0;
        std::memcpy(&word, p + i, 8);
        h1 = (h1 ^ word) * 0x100000001b3ULL;
        h2 = ((h2 << 7) | (h2 >> 57)) ^ (word * 0x9e3779b97f4a7c15ULL);
        i += 8;
    }
    for (; i < n; ++i) {
        h1 = (h1 ^ p[i]) * 0x100000001b3ULL;
        h2 = (h2 ^ (static_cast<std::uint64_t>(p[i]) << ((i & 7) * 8))) * 0x9e3779b97f4a7c15ULL;
    }
    key.hash1 = h1;
    key.hash2 = h2;
    return key;
}

std::array<unsigned char, 16> deriveIv(std::uint32_t seed) {
    std::array<std::uint32_t, 4> state{
        0x075bcd15U, 0x159a55e5U, 0x1f123bb5U, seed
    };
    std::array<unsigned char, 16> iv{};
    for (std::size_t index = 0; index < 4; ++index) {
        const auto t = (state[0] << 11) ^ state[0];
        const auto previous = state[3];
        const auto next = (((previous >> 11) ^ t) >> 8) ^ previous ^ t;
        state[0] = state[1];
        state[1] = state[2];
        state[2] = previous;
        state[3] = next;
        std::memcpy(iv.data() + index * sizeof(next), &next, sizeof(next));
    }
    return iv;
}

bool decryptCarrier(
    const std::byte* carrier,
    std::uint64_t carrier_size,
    std::unique_ptr<std::byte[]>& plaintext,
    std::uint64_t& plaintext_size) {
    plaintext.reset();
    plaintext_size = 0;
    if (carrier == nullptr || carrier_size < 5 ||
        carrier_size - 5 > std::numeric_limits<ULONG>::max()) {
        return false;
    }

    const auto cipher_size = static_cast<std::size_t>(carrier_size - 5);
    if (cipher_size == 0 || (cipher_size & 0xfU) != 0) {
        return false;
    }

    const auto pad_count = std::to_integer<std::uint8_t>(carrier[cipher_size]) ^
        std::to_integer<std::uint8_t>(carrier[cipher_size + 1]);
    if (pad_count >= 16 || pad_count > cipher_size) {
        return false;
    }
    const auto encoded_seed = readU32(carrier + cipher_size + 1);
    const auto seed = encoded_seed ^ 0xbfbfbfbfU;
    const auto iv = deriveIv(seed);

    const std::size_t out_size = cipher_size - pad_count;
    std::unique_ptr<std::byte[]> output(new (std::nothrow) std::byte[out_size > 0 ? out_size : 1]);
    if (!output) {
        return false;
    }

    if (!cm3d2::internal::decryptAes128CbcTrimmed(
            kCsvAesKey.data(),
            iv.data(),
            reinterpret_cast<const unsigned char*>(carrier),
            cipher_size,
            pad_count,
            reinterpret_cast<unsigned char*>(output.get()))) {
        return false;
    }

    plaintext = std::move(output);
    plaintext_size = out_size;
    return true;
}

void reset(CsvHandleLayout& csv) {
    csv.decoded = nullptr;
    csv.decoded_size = 0;
    if (csv.parser != nullptr) {
        csv.parser->blob.reset();
    }
}

std::shared_ptr<const DecodedCsvBlob> parseDecodedBlob(
    std::unique_ptr<std::byte[]> bytes, std::uint64_t size) {
    constexpr std::uint64_t header_size = 3 * sizeof(std::uint32_t);
    if (!bytes || size < header_size || readU32(bytes.get()) != kDecodedCsvMagic) {
        return nullptr;
    }

    const auto width = static_cast<std::int32_t>(readU32(bytes.get() + 4));
    const auto height = static_cast<std::int32_t>(readU32(bytes.get() + 8));
    if (width < 0 || height < 0) {
        return nullptr;
    }

    const auto cell_count = static_cast<std::uint64_t>(width) *
        static_cast<std::uint64_t>(height);
    if (cell_count > (std::numeric_limits<std::uint64_t>::max() - header_size) / 8) {
        return nullptr;
    }
    const auto blob_offset = header_size + cell_count * 8;
    if (blob_offset > size || cell_count > std::numeric_limits<std::size_t>::max()) {
        return nullptr;
    }

    auto blob = std::make_shared<DecodedCsvBlob>();
    blob->cells.reserve(static_cast<std::size_t>(cell_count));
    const auto blob_size = size - blob_offset;
    for (std::uint64_t index = 0; index < cell_count; ++index) {
        const auto descriptor = bytes.get() + header_size + index * 8;
        const Cell item{readU32(descriptor), readU32(descriptor + 4)};
        if (item.offset > blob_size || item.stored_size > blob_size - item.offset) {
            return nullptr;
        }
        blob->cells.push_back(item);
    }

    blob->bytes = std::move(bytes);
    blob->size = size;
    blob->width = width;
    blob->height = height;
    blob->blob_offset = static_cast<std::size_t>(blob_offset);
    return blob;
}

const Cell* cell(const CsvHandleLayout* csv, std::int32_t x, std::int32_t y) {
    if (csv == nullptr || csv->parser == nullptr || !csv->parser->blob ||
        x < 0 || y < 0 || x >= csv->parser->blob->width || y >= csv->parser->blob->height) {
        return nullptr;
    }
    const auto& blob = *csv->parser->blob;
    const auto index = static_cast<std::size_t>(y) *
        static_cast<std::size_t>(blob.width) + static_cast<std::size_t>(x);
    const auto& result = blob.cells[index];
    return result.stored_size == 0 ? nullptr : &result;
}

const char* cellData(const CsvHandleLayout& csv, const Cell& item) {
    const auto& blob = *csv.parser->blob;
    return reinterpret_cast<const char*>(blob.bytes.get() + blob.blob_offset + item.offset);
}

} // namespace

extern "C" {

CM3D2_CsvHandle CM3D2_CALL DLL_CSV_CreateCsvParser(void) {
    auto* csv = new CsvHandleLayout{};
    csv->parser = new CsvParserState{};
    return csv;
}

void CM3D2_CALL DLL_CSV_DeleteCsvParser(CM3D2_CsvHandle csv_handle) {
    auto* csv = handle(csv_handle);
    if (csv == nullptr) {
        return;
    }
    reset(*csv);
    delete csv->parser;
    delete csv;
}

// The managed declaration returns Boolean. The original returns 0 for an invalid file and otherwise the result of the table loader
// (FUN_18010a780: 1, or 0 when the decoded bytes do not start with the table magic).
uint32_t CM3D2_CALL DLL_CSV_Open(CM3D2_CsvHandle csv_handle, CM3D2_FileHandle file) {
    cm3d2::internal::ProfileScope scope("DLL_CSV_Open");
    auto* csv = handle(csv_handle);
    if (csv == nullptr || csv->parser == nullptr) {
        return 0;
    }
    CM3D2_FileHandle local_file = file;
    if (!DLL_File_IsValid(&local_file)) {
        return 0;  // native (0x1800679f0) returns here without touching the parser or the decoded buffer
    }
    reset(*csv);
    const auto size = DLL_File_GetSize(&local_file);
    if (size == 0 || size > std::numeric_limits<std::size_t>::max()) {
        return 0;
    }

    // Zero-copy path when the file is already backed by a memory buffer (archive members / FileMemory).
    const std::byte* carrier_ptr = cm3d2::internal::fileData(file);
    std::unique_ptr<std::byte[]> temp_buf;
    if (carrier_ptr == nullptr) {
        temp_buf.reset(new (std::nothrow) std::byte[static_cast<std::size_t>(size)]);
        if (!temp_buf) {
            return 0;
        }
        if (DLL_File_Read(&local_file, temp_buf.get(), size) != size) {
            return 0;
        }
        carrier_ptr = temp_buf.get();
    }

    const CsvCacheKey cache_key = fingerprintCarrier(carrier_ptr, size);
    {
        std::lock_guard<std::mutex> lock(g_csv_cache_mutex);
        const auto it = g_csv_cache.find(cache_key);
        if (it != g_csv_cache.end()) {
            cm3d2::internal::recordProfileCount("CSV.CacheHit");
            csv->parser->blob = it->second;
            csv->decoded = it->second->bytes.get();
            csv->decoded_size = it->second->size;
            return 1;
        }
    }

    // Native always runs the carrier decryption (FUN_18010a140); there is no path for already decoded tables.
    std::unique_ptr<std::byte[]> plaintext;
    std::uint64_t plaintext_size = 0;
    {
        cm3d2::internal::ProfileScope dec_scope("CSV.Decrypt");
        if (!decryptCarrier(carrier_ptr, size, plaintext, plaintext_size)) {
            return 0;
        }
    }

    auto blob = parseDecodedBlob(std::move(plaintext), plaintext_size);
    if (!blob) {
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_csv_cache_mutex);
        if (g_csv_cache.size() < kMaxCachedCsvEntries &&
            g_csv_cache_bytes + blob->size <= kMaxCachedCsvBytes) {
            auto inserted = g_csv_cache.emplace(cache_key, blob);
            if (inserted.second) {
                g_csv_cache_bytes += static_cast<std::size_t>(blob->size);
            }
        }
    }

    csv->parser->blob = blob;
    csv->decoded = blob->bytes.get();
    csv->decoded_size = blob->size;
    return 1;
}

void CM3D2_CALL DLL_CSV_GetCellAsBinary(
    CM3D2_CsvHandle csv_handle,
    int32_t x,
    int32_t y,
    void* destination,
    int32_t capacity) {
    const auto* csv = handle(csv_handle);
    const auto* item = cell(csv, x, y);
    if (item == nullptr || destination == nullptr || capacity <= 0) {
        return;
    }
    const auto payload_size = item->stored_size - 1;
    const auto count = std::min<std::uint32_t>(
        payload_size, static_cast<std::uint32_t>(capacity));
    std::memcpy(destination, cellData(*csv, *item), count);
}

void CM3D2_CALL DLL_CSV_GetCellAsString(
    CM3D2_CsvHandle csv_handle,
    int32_t x,
    int32_t y,
    char* destination,
    int32_t capacity) {
    if (destination == nullptr || capacity <= 0) {
        return;
    }
    const auto* csv = handle(csv_handle);
    // The export returns before touching the buffer when the table is not valid (height <= 0).
    if (csv == nullptr || csv->parser == nullptr || !csv->parser->blob || csv->parser->blob->height <= 0) {
        return;
    }
    destination[0] = '\0';
    const auto* item = cell(csv, x, y);
    if (item == nullptr) {
        return;
    }
    const auto count = std::min<std::uint32_t>(
        item->stored_size, static_cast<std::uint32_t>(capacity));
    std::memcpy(destination, cellData(*csv, *item), count);
}

uint32_t CM3D2_CALL DLL_CSV_GetCellBool(
    CM3D2_CsvHandle csv,
    int32_t x,
    int32_t y) {
    return DLL_CSV_GetCellAsInteger(csv, x, y) != 0;
}

int32_t CM3D2_CALL DLL_CSV_GetCellAsInteger(
    CM3D2_CsvHandle csv_handle,
    int32_t x,
    int32_t y) {
    const auto* csv = handle(csv_handle);
    const auto* item = cell(csv, x, y);
    return item == nullptr ? 0 : std::strtol(cellData(*csv, *item), nullptr, 10);
}

float CM3D2_CALL DLL_CSV_GetCellAsReal(
    CM3D2_CsvHandle csv_handle,
    int32_t x,
    int32_t y) {
    const auto* csv = handle(csv_handle);
    const auto* item = cell(csv, x, y);
    return item == nullptr ? 0.0F : static_cast<float>(std::atof(cellData(*csv, *item)));
}

int32_t CM3D2_CALL DLL_CSV_GetDataSizeString(
    CM3D2_CsvHandle csv_handle,
    int32_t x,
    int32_t y) {
    const auto* item = cell(handle(csv_handle), x, y);
    return item == nullptr ? 0 : static_cast<std::int32_t>(item->stored_size);
}

int32_t CM3D2_CALL DLL_CSV_GetDataSizeBinary(
    CM3D2_CsvHandle csv_handle,
    int32_t x,
    int32_t y) {
    const auto* item = cell(handle(csv_handle), x, y);
    return item == nullptr ? 0 : static_cast<std::int32_t>(item->stored_size - 1);
}

uint32_t CM3D2_CALL DLL_CSV_IsCellToExistData(
    CM3D2_CsvHandle csv_handle,
    int32_t x,
    int32_t y) {
    return cell(handle(csv_handle), x, y) != nullptr;
}

uint32_t CM3D2_CALL DLL_CSV_IsValid(CM3D2_CsvHandle csv_handle) {
    const auto* csv = handle(csv_handle);
    return csv != nullptr && csv->parser != nullptr && csv->parser->blob && csv->parser->blob->height > 0;
}

/* Native DLL_CSV_GetMaxCellX (0x180067ef0) and ...Y (0x180067f10) return 0 when the
 * decoded size is zero, otherwise the parser's width/height counts (not max indices). */
int32_t CM3D2_CALL DLL_CSV_GetMaxCellX(CM3D2_CsvHandle csv_handle) {
    const auto* csv = handle(csv_handle);
    return csv == nullptr || csv->decoded_size == 0 || csv->parser == nullptr || !csv->parser->blob
        ? 0 : csv->parser->blob->width;
}

int32_t CM3D2_CALL DLL_CSV_GetMaxCellY(CM3D2_CsvHandle csv_handle) {
    const auto* csv = handle(csv_handle);
    return csv == nullptr || csv->decoded_size == 0 || csv->parser == nullptr || !csv->parser->blob
        ? 0 : csv->parser->blob->height;
}

} // extern "C"
