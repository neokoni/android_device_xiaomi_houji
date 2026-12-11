#define LOG_TAG "HoujiMiHal"

#include <dlfcn.h>
#include <log/log.h>
#include <ui/GraphicBuffer.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <string_view>

namespace {

constexpr char kMiHalPath[] = "/odm/lib64/hw/camera.xiaomi.so";
constexpr std::string_view kSkinBeautifier = "com.mi.node.tsskinbeautifier.so";
constexpr size_t kVendorGraphicBufferSize = 256;

#define HOUJI_MFNRTAG_LOOKUP "_ZN5mihal8Metadata14getTagFromNameEPKcPj"
#define HOUJI_FAKESAT_IMAGE_SIZE "_ZN5mihal10CameraMode19getFakeSatImageSizeEjj"

constexpr char kCreatePhotographerOverride[] =
    "_ZN5mihal10CameraMode26createPhotographerOverrideENSt3__110shared_ptrINS_14CaptureRequestEEE";
constexpr char kConvertAspectRatio[] =
    "_ZN5mihal10CameraMode36convertAspectRatioToActualResolutionERNS_18InternalStreamInfoEjPKc";

template <typename Function>
Function stockMiHalFunction(const char* name, Function hook) {
    auto* handle = dlopen(kMiHalPath, RTLD_NOW | RTLD_NOLOAD);
    auto* symbol = handle ? dlsym(handle, name) : nullptr;
    if (handle) dlclose(handle);
    auto function = reinterpret_cast<Function>(symbol);
    LOG_ALWAYS_FATAL_IF(!function || function == hook, "Cannot locate MiHAL symbol %s", name);
    return function;
}

bool calledBy(const void* address, std::string_view symbol) {
    Dl_info info{};
    return dladdr(address, &info) && info.dli_sname && symbol == info.dli_sname;
}

bool allocatesGraphicBuffer(const void* address) {
    Dl_info info{};
    if (!dladdr(address, &info) || !info.dli_fname) return false;

    const std::string_view path = info.dli_fname;
    if (path.ends_with(kSkinBeautifier)) return true;
    if (!path.ends_with("/camera.xiaomi.so") || !info.dli_sname) return false;

    std::string_view symbol = info.dli_sname;
    return symbol.starts_with("_ZN5mihal9GraBufferC1E") ||
        symbol.starts_with("_ZN5mihal9GraBufferC2E");
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void* houjiCameraAllocate(size_t size) {
    if (size == kVendorGraphicBufferSize &&
        allocatesGraphicBuffer(__builtin_return_address(0))) {
        ALOGV("Allocating %zu bytes for GraphicBuffer", sizeof(android::GraphicBuffer));
        size = sizeof(android::GraphicBuffer);
    }
    return ::operator new(size);
}

__attribute__((visibility("default"))) int lookupVendorTag(const char* name,
    uint32_t* tag) asm(HOUJI_MFNRTAG_LOOKUP);

int lookupVendorTag(const char* name, uint32_t* tag) {
    static const auto lookup = stockMiHalFunction(HOUJI_MFNRTAG_LOOKUP, &lookupVendorTag);
    if (name && std::string_view(name) == "xiaomi.supernight.mfnr.enabled" &&
        calledBy(__builtin_return_address(0), kCreatePhotographerOverride)) {
        ALOGV("Using the MFNR enable tag for the photographer override");
        name = "xiaomi.mfnr.enabled";
    }
    return lookup(name, tag);
}

__attribute__((visibility("default"))) uint64_t fakeSatImageSize(void* cameraMode,
    uint32_t role, uint32_t mode) asm(HOUJI_FAKESAT_IMAGE_SIZE);

uint64_t fakeSatImageSize(void* cameraMode, uint32_t role, uint32_t mode) {
    static const auto imageSize = stockMiHalFunction(HOUJI_FAKESAT_IMAGE_SIZE, &fakeSatImageSize);
    constexpr uint32_t kPreviewStream = 1;
    constexpr uint32_t kFullResolutionStream = 3;
    if (mode == kPreviewStream && calledBy(__builtin_return_address(0), kConvertAspectRatio)) {
        ALOGV("Using the full-resolution FakeSat stream");
        mode = kFullResolutionStream;
    }
    return imageSize(cameraMode, role, mode);
}
