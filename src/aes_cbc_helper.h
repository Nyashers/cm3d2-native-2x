#pragma once

#include <Windows.h>
#include <bcrypt.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace cm3d2::internal {

// Process-wide immortal AES-128-CBC CNG provider + pooled symmetric key handles.
// Neither static nor thread_local destructors call BCryptCloseAlgorithmProvider or BCryptDestroyKey,
// avoiding Windows Loader Lock deadlocks during DLL_PROCESS_DETACH / DLL_THREAD_DETACH.
// Handles are owned by process-lifetime singletons and reclaimed cleanly by the OS on process exit.
class AesCbcProvider {
public:
    static AesCbcProvider& instance() {
        static AesCbcProvider* provider = new AesCbcProvider();
        return *provider;
    }

    bool valid() const { return alg_ != nullptr && object_length_ > 0; }
    BCRYPT_ALG_HANDLE algorithm() const { return alg_; }
    DWORD objectLength() const { return object_length_; }

private:
    AesCbcProvider() {
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0) {
            alg_ = nullptr;
            return;
        }
        if (BCryptSetProperty(
                alg_,
                BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_CBC)),
                0) < 0) {
            BCryptCloseAlgorithmProvider(alg_, 0);
            alg_ = nullptr;
            return;
        }
        DWORD result_size = 0;
        if (BCryptGetProperty(
                alg_,
                BCRYPT_OBJECT_LENGTH,
                reinterpret_cast<PUCHAR>(&object_length_),
                sizeof(object_length_),
                &result_size,
                0) < 0 ||
            object_length_ == 0) {
            BCryptCloseAlgorithmProvider(alg_, 0);
            alg_ = nullptr;
            object_length_ = 0;
        }
    }

    // Intentional no-op: provider lives for the process lifetime; OS reclaims handles on exit.
    ~AesCbcProvider() = default;

    BCRYPT_ALG_HANDLE alg_ = nullptr;
    DWORD object_length_ = 0;
};

struct PooledAesKey {
    BCRYPT_KEY_HANDLE handle = nullptr;
    std::vector<UCHAR> key_object;
    std::array<unsigned char, 16> key_bytes{};
};

class AesCbcKeyPool {
public:
    static AesCbcKeyPool& instance() {
        static AesCbcKeyPool* pool = new AesCbcKeyPool();
        return *pool;
    }

    class Lease {
    public:
        Lease(AesCbcKeyPool& pool, std::unique_ptr<PooledAesKey> slot) noexcept
            : pool_(&pool), slot_(std::move(slot)) {}
        ~Lease() {
            if (slot_ != nullptr) {
                pool_->release(std::move(slot_));
            }
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        BCRYPT_KEY_HANDLE handle() const noexcept { return slot_ != nullptr ? slot_->handle : nullptr; }

    private:
        AesCbcKeyPool* pool_;
        std::unique_ptr<PooledAesKey> slot_;
    };

    Lease acquire(const unsigned char key_bytes[16]) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (std::size_t i = idle_.size(); i > 0; --i) {
                auto& entry = idle_[i - 1];
                if (std::memcmp(entry->key_bytes.data(), key_bytes, 16) == 0) {
                    auto picked = std::move(entry);
                    idle_.erase(idle_.begin() + static_cast<std::ptrdiff_t>(i - 1));
                    return Lease(*this, std::move(picked));
                }
            }
        }

        auto& provider = AesCbcProvider::instance();
        if (!provider.valid()) {
            return Lease(*this, nullptr);
        }
        auto slot = std::make_unique<PooledAesKey>();
        slot->key_object.resize(provider.objectLength());
        if (BCryptGenerateSymmetricKey(
                provider.algorithm(),
                &slot->handle,
                slot->key_object.data(),
                provider.objectLength(),
                const_cast<PUCHAR>(key_bytes),
                16,
                0) < 0) {
            return Lease(*this, nullptr);
        }
        std::memcpy(slot->key_bytes.data(), key_bytes, 16);
        return Lease(*this, std::move(slot));
    }

private:
    AesCbcKeyPool() = default;
    ~AesCbcKeyPool() = default;

    void release(std::unique_ptr<PooledAesKey> slot) {
        if (slot == nullptr) return;
        std::lock_guard<std::mutex> lock(mutex_);
        idle_.push_back(std::move(slot));
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<PooledAesKey>> idle_;
};

// Decrypts `cipher_size` (multiple of 16) bytes with AES-128-CBC into `out` (capacity >= cipher_size - pad).
// Uses a process-lifetime key pool (zero CNG teardown under Loader Lock, 100% thread-safe).
inline bool decryptAes128CbcTrimmed(
    const unsigned char key_bytes[16],
    const unsigned char iv_bytes[16],
    const unsigned char* cipher,
    std::size_t cipher_size,
    std::size_t pad,
    unsigned char* out) {
    if (cipher_size == 0) {
        return pad == 0;
    }
    if ((cipher_size & 0xfU) != 0 || pad >= 16 || pad > cipher_size) {
        return false;
    }

    auto lease = AesCbcKeyPool::instance().acquire(key_bytes);
    BCRYPT_KEY_HANDLE key = lease.handle();
    if (key == nullptr) {
        return false;
    }

    std::array<unsigned char, 16> iv{};
    std::memcpy(iv.data(), iv_bytes, 16);

    const std::size_t prefix = (pad == 0) ? cipher_size : (cipher_size - 16);
    if (prefix != 0) {
        ULONG written = 0;
        if (BCryptDecrypt(
                key,
                const_cast<PUCHAR>(cipher),
                static_cast<ULONG>(prefix),
                nullptr,
                iv.data(),
                16,
                out,
                static_cast<ULONG>(prefix),
                &written,
                0) < 0 ||
            written != prefix) {
            return false;
        }
    }

    if (pad == 0) {
        return true;
    }

    // Explicit CBC IV for final block (ciphertext of previous block, or original IV when cipher_size == 16).
    if (prefix != 0) {
        std::memcpy(iv.data(), cipher + prefix - 16, 16);
    }
    std::array<unsigned char, 16> tail{};
    ULONG written = 0;
    if (BCryptDecrypt(
            key,
            const_cast<PUCHAR>(cipher + prefix),
            16,
            nullptr,
            iv.data(),
            16,
            tail.data(),
            16,
            &written,
            0) < 0 ||
        written != 16) {
        return false;
    }
    std::memcpy(out + prefix, tail.data(), 16 - pad);
    return true;
}

} // namespace cm3d2::internal
