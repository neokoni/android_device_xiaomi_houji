#define LOG_TAG "HoujiCameraSession"

#include <android/binder_auto_utils.h>
#include <dlfcn.h>
#include <log/log.h>

namespace aidl::android::hardware::camera::device {
class CameraMetadata;
}

namespace {

using AidlMetadata = aidl::android::hardware::camera::device::CameraMetadata;
constexpr int32_t kOperationNotSupported = 4;

#define HOUJI_CAMX_RECONFIGURATION_QUERY \
    "_ZN7android8hardware6camera6device14implementation19CameraDeviceSession" \
    "25isReconfigurationRequiredERKN4aidl7android8hardware6camera6device14CameraMetadataESC_Pb"

}  // namespace

__attribute__((visibility("default"))) ndk::ScopedAStatus queryReconfiguration(
    void* session, const AidlMetadata& oldParams, const AidlMetadata& newParams,
    bool* required) asm(HOUJI_CAMX_RECONFIGURATION_QUERY);

ndk::ScopedAStatus queryReconfiguration(void* session, const AidlMetadata& oldParams,
                                       const AidlMetadata& newParams, bool* required) {
    static const auto stockQuery = [] {
        auto* handle = dlopen("camx.device-impl.so", RTLD_NOW | RTLD_NOLOAD);
        auto* query = handle ? dlsym(handle, HOUJI_CAMX_RECONFIGURATION_QUERY) : nullptr;
        if (handle) dlclose(handle);
        return reinterpret_cast<decltype(&queryReconfiguration)>(query);
    }();
    LOG_ALWAYS_FATAL_IF(!stockQuery || stockQuery == &queryReconfiguration,
                        "Cannot locate the CamX reconfiguration query");
    auto status = stockQuery(session, oldParams, newParams, required);
    if (status.getExceptionCode() == EX_SERVICE_SPECIFIC &&
        status.getServiceSpecificError() == kOperationNotSupported) {
        *required = false;
        ALOGD("Skipping reconfiguration for an unsupported HAL query");
        return ndk::ScopedAStatus::ok();
    }
    return status;
}
