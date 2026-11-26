// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "HoujiCameraShim"

#include <dlfcn.h>
#include <log/log.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

using ChiEntryFn = void (*)(void*);
using DestroyPipelineDescriptorFn = void (*)(void*, void*);

// OS3.0.307 camera.qcom.so, BuildId 24fbe3f1faba35e3000fadced18f6e25.
// These private ABI offsets must be reviewed together with the extract fixup
// whenever the camera blob changes.
constexpr uint32_t kChiOpsSize = 0xe8;
constexpr uint32_t kChiOpsMajorVersion = 3;
constexpr size_t kChiOpsDestroyOffset = 0x40;
constexpr uintptr_t kVendorDestroyOffset = 0x2c5090;
constexpr size_t kPortCountOffset = 0x10;
constexpr size_t kFirstWrapperOffset = 0x38;
constexpr size_t kPortStride = 0x28;
constexpr size_t kMaxPorts = 16;
constexpr uintptr_t kUntaggedAddressMask = UINT64_C(0x00ffffffffffffff);

static_assert(sizeof(void*) == 8, "The CHI shim requires the 64-bit vendor ABI");

std::atomic<DestroyPipelineDescriptorFn> gVendorDestroy{nullptr};
std::mutex gEntryMutex;

// Access the opaque vendor structures without assuming C++ object types.
template <typename T>
T ReadField(const void* base, size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const uint8_t*>(base) + offset, sizeof(value));
    return value;
}
template <typename T>
void WriteField(void* base, size_t offset, T value) {
    std::memcpy(static_cast<uint8_t*>(base) + offset, &value, sizeof(value));
}

// Offline pipeline descriptors can alias one wrapper in multiple port records
// (observed at ports 0 and 2). The vendor destructor deletes every non-null
// wrapper and clears its slot, causing a double free for aliased records.
// Clear only later aliases at teardown; the original destructor still releases
// each unique wrapper and the remaining pipeline resources.
void DestroyPipelineDescriptor(void* context, void* descriptor) {
    if (descriptor != nullptr) {
        const auto count = ReadField<uint32_t>(descriptor, kPortCountOffset);
        LOG_ALWAYS_FATAL_IF(count > kMaxPorts, "Unsupported CHI port count: %u", count);
        std::array<uintptr_t, kMaxPorts> seen{};
        size_t used = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t offset = kFirstWrapperOffset + kPortStride * i;
            const uintptr_t pointer = ReadField<uintptr_t>(descriptor, offset);
            if (pointer == 0) {
                continue;
            }
            // Compare addresses without Android's top-byte heap tag.
            const uintptr_t address = pointer & kUntaggedAddressMask;
            bool duplicate = false;
            for (size_t j = 0; j < used; ++j) {
                if (seen[j] == address) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                WriteField<uintptr_t>(descriptor, offset, 0);
                ALOGD("Cleared duplicate pipeline wrapper at port %u", i);
            } else {
                seen[used++] = address;
            }
        }
    }
    gVendorDestroy.load(std::memory_order_acquire)(context, descriptor);
}

}  // namespace

// extract-files.py renames the vendor entry to HoujiChiEntry and adds this
// library as a dependency. A dlsym(camera.qcom.so, "ChiEntry") consequently
// resolves here; all other exports and CHI operations stay in the vendor DSO.
extern "C" __attribute__((visibility("default"))) void ChiEntry(void* operations) {
    std::lock_guard<std::mutex> guard(gEntryMutex);
    void* handle = dlopen("/odm/lib64/hw/camera.qcom.so", RTLD_NOW | RTLD_NOLOAD);
    LOG_ALWAYS_FATAL_IF(handle == nullptr, "Cannot find loaded camera.qcom.so: %s", dlerror());
    const auto entry = reinterpret_cast<ChiEntryFn>(dlsym(handle, "HoujiChiEntry"));
    LOG_ALWAYS_FATAL_IF(entry == nullptr, "Missing vendor HoujiChiEntry");
    entry(operations);
    if (operations != nullptr) {
        LOG_ALWAYS_FATAL_IF(ReadField<uint32_t>(operations, 0) != kChiOpsSize ||
                                ReadField<uint32_t>(operations, 4) != kChiOpsMajorVersion,
                            "Unsupported CHI operations ABI");
        const auto destroy =
            ReadField<DestroyPipelineDescriptorFn>(operations, kChiOpsDestroyOffset);
        Dl_info info{};
        LOG_ALWAYS_FATAL_IF(
            !dladdr(reinterpret_cast<void*>(entry), &info) ||
                reinterpret_cast<uintptr_t>(destroy) !=
                    reinterpret_cast<uintptr_t>(info.dli_fbase) + kVendorDestroyOffset,
            "Unsupported camera descriptor destructor");
        const auto previous = gVendorDestroy.load(std::memory_order_relaxed);
        LOG_ALWAYS_FATAL_IF(previous != nullptr && previous != destroy,
                            "Camera destructor changed unexpectedly");
        gVendorDestroy.store(destroy, std::memory_order_release);
        WriteField<DestroyPipelineDescriptorFn>(operations, kChiOpsDestroyOffset,
                                                DestroyPipelineDescriptor);
        ALOGI("Installed OS3.0.307 pipeline wrapper ownership fix");
    }
    dlclose(handle);
}
