// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "HoujiCameraVideo"

#include <algorithm>
#include <array>
#include <cstring>
#include <dlfcn.h>
#include <hardware/camera3.h>
#include <hardware/camera_common.h>
#include <hardware/gralloc.h>
#include <log/log.h>
#include <memory>
#include <mutex>
#include <system/camera_metadata.h>
#include <vector>

namespace aidl::android::hardware::camera::device {
class CameraMetadata;
class ICameraDeviceCallback;
}

// The optional provider loads the Ultra RAW adapter alongside this shim.
extern "C" __attribute__((weak)) camera_metadata_t* houjiAdaptOfflineRawMetadata(
    const camera_metadata_t* metadata);

namespace android::hardware::camera::device::implementation {

using AidlMetadata = aidl::android::hardware::camera::device::CameraMetadata;
__attribute__((visibility("default")))
void convertToAidl(const camera_metadata_t* metadata, AidlMetadata* output);

namespace {

constexpr int32_t kMainRearRole = 64;
constexpr int32_t kVideoFps = 60;
constexpr int64_t kVideoFrameDuration = 1000000000 / kVideoFps;
constexpr std::array<int32_t, 2> kVideoFpsRange{kVideoFps, kVideoFps};
using VideoSize = std::array<int32_t, 2>;
constexpr std::array<VideoSize, 4> kVideoSizes{{
    {720, 480}, {1280, 720}, {1920, 1080}, {3840, 2160},
}};
constexpr size_t kStreamFields = 4;
using Metadata = std::unique_ptr<camera_metadata_t, decltype(&free_camera_metadata)>;
using Convert = decltype(&convertToAidl);

constexpr char kConvertSymbol[] =
    "_ZN7android8hardware6camera6device14implementation13convertToAidlEPK15"
    "camera_metadataPN4aidl7android8hardware6camera6device14CameraMetadataE";

Convert stockConvert() {
    static const Convert convert = [] {
        // CamX is already in the provider's link map. Do not load a second copy.
        void* handle = dlopen("camx.device-impl.so", RTLD_NOW | RTLD_NOLOAD);
        void* symbol = handle ? dlsym(handle, kConvertSymbol) : nullptr;
        if (handle) dlclose(handle);
        if (!symbol || symbol == reinterpret_cast<void*>(&convertToAidl)) {
            symbol = dlsym(RTLD_NEXT, kConvertSymbol);
        }
        return reinterpret_cast<Convert>(symbol);
    }();
    return convert;
}

using Callback = std::shared_ptr<aidl::android::hardware::camera::device::ICameraDeviceCallback>;
using SessionConstructor = void (*)(void*, camera3_device_t*, const camera_metadata_t*,
                                    const Callback&);
// CamX's complete-object session constructor is an exported symbol.
#define HOUJI_CAMX_SESSION_CTOR \
    "_ZN7android8hardware6camera6device14implementation19CameraDeviceSessionC1EP14" \
    "camera3_devicePK15camera_metadataRKNSt3__110shared_ptrIN4aidl7android8hardware6" \
    "camera6device21ICameraDeviceCallbackEEE"

camera3_device_ops_t* stockSessionOps;
camera3_device_ops_t adaptedSessionOps;
std::once_flag initSessionOps;

SessionConstructor stockSessionConstructor() {
    static const auto construct = [] {
        void* handle = dlopen("camx.device-impl.so", RTLD_NOW | RTLD_NOLOAD);
        void* symbol = handle ? dlsym(handle, HOUJI_CAMX_SESSION_CTOR) : nullptr;
        if (handle) dlclose(handle);
        return reinterpret_cast<SessionConstructor>(symbol);
    }();
    return construct;
}

bool hasFixedVideoFps(const camera_metadata_ro_entry_t& table, int32_t width, int32_t height) {
    for (size_t i = 0; i < table.count; i += kStreamFields) {
        const auto* row = table.data.i32 + i;
        if (row[0] == width && row[1] == height && row[2] == kVideoFps && row[3] == kVideoFps) {
            return true;
        }
    }
    return false;
}

bool readMainRearFpsTable(const camera_metadata_t* source, camera_metadata_ro_entry_t* table) {
    if (!source || validate_camera_metadata_structure(source, nullptr) != 0) return false;

    camera_metadata_ro_entry_t role{};
    const size_t count = get_camera_metadata_entry_count(source);
    for (size_t i = 0; i < count; ++i) {
        camera_metadata_ro_entry_t entry{};
        if (get_camera_metadata_ro_entry(source, i, &entry) || entry.type != TYPE_INT32 ||
            entry.tag < static_cast<uint32_t>(VENDOR_SECTION_START)) continue;
        const char* section = get_local_camera_metadata_section_name(entry.tag, source);
        const char* name = get_local_camera_metadata_tag_name(entry.tag, source);
        if (!section || !name) continue;
        if (!strcmp(section, "com.xiaomi.cameraid.role") && !strcmp(name, "cameraId")) {
            role = entry;
        } else if (!strcmp(section, "org.quic.camera2.streamBasedFPS.info") &&
                   !strcmp(name, "StreamBasedFPSTable")) {
            *table = entry;
        }
    }

    // Aperture exposes the fixed range at every available recording quality.
    return role.count == 1 && role.data.i32[0] == kMainRearRole && table->count &&
        table->count % kStreamFields == 0 &&
        std::all_of(kVideoSizes.begin(), kVideoSizes.end(), [table](const VideoSize& size) {
            return hasFixedVideoFps(*table, size[0], size[1]);
        });
}

bool isEncoderStream(const camera3_stream_t* stream) {
    return stream && stream->stream_type == CAMERA3_STREAM_OUTPUT &&
        (stream->usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) != 0;
}

bool hasSupportedEncoder(const camera3_stream_configuration_t& config) {
    bool encoderFound = false;
    for (size_t i = 0; i < config.num_streams; ++i) {
        const auto* stream = config.streams[i];
        if (!isEncoderStream(stream)) continue;
        const VideoSize size{static_cast<int32_t>(stream->width),
                             static_cast<int32_t>(stream->height)};
        if (std::find(kVideoSizes.begin(), kVideoSizes.end(), size) == kVideoSizes.end()) {
            return false;
        }
        encoderFound = true;
    }
    return encoderFound;
}

int configureVideoStreams(const camera3_device_t* device, camera3_stream_configuration_t* config) {
    const auto configure = stockSessionOps->configure_streams;
    if (!config || config->operation_mode != CAMERA3_STREAM_CONFIGURATION_NORMAL_MODE ||
        !config->num_streams || !config->streams ||
        !hasSupportedEncoder(*config)) {
        return configure(device, config);
    }

    const camera_metadata_t* original = config->session_parameters;
    constexpr uint32_t kFpsTag = ANDROID_CONTROL_AE_TARGET_FPS_RANGE;
    camera_metadata_ro_entry_t entry{};
    bool hasRange = false;
    if (original) {
        if (validate_camera_metadata_structure(original, nullptr) != 0) {
            return configure(device, config);
        }
        hasRange = !find_camera_metadata_ro_entry(original, kFpsTag, &entry);
        if (hasRange && (entry.type != TYPE_INT32 || entry.count != 2 || entry.data.i32[1] > 30)) {
            return configure(device, config);
        }
    }

    Metadata params(allocate_camera_metadata(
        (original ? get_camera_metadata_entry_count(original) : 0) + 1,
        (original ? get_camera_metadata_data_count(original) : 0) +
            calculate_camera_metadata_entry_data_size(TYPE_INT32, kVideoFpsRange.size())),
        free_camera_metadata);
    if (!params || (original && append_camera_metadata(params.get(), original))) {
        return configure(device, config);
    }
    const int updated = hasRange
        ? update_camera_metadata_entry(params.get(), entry.index, kVideoFpsRange.data(),
                                       kVideoFpsRange.size(), nullptr)
        : add_camera_metadata_entry(params.get(), kFpsTag, kVideoFpsRange.data(), kVideoFpsRange.size());
    if (updated) return configure(device, config);

    // Permit the proven 60 fps sensor mode before CameraX starts its repeating request.
    // The application still controls the actual frame rate through its capture requests.
    ALOGI("Main rear camera: configure encoder streams with 60 fps available");
    config->session_parameters = params.get();
    const int result = configure(device, config);
    config->session_parameters = original;
    return result;
}

void adaptSessionOps(camera3_device_t* device, const camera_metadata_t* characteristics) {
    camera_metadata_ro_entry_t table{};
    if (!device || !device->ops || !device->ops->configure_streams ||
        !readMainRearFpsTable(characteristics, &table)) return;

    std::call_once(initSessionOps, [device] {
        stockSessionOps = device->ops;
        adaptedSessionOps = *device->ops;
        adaptedSessionOps.configure_streams = configureVideoStreams;
    });
    if (device->ops == stockSessionOps) {
        device->ops = &adaptedSessionOps;
    }
}

Metadata normalizeVideoFps(const camera_metadata_t* source) {
    Metadata result(nullptr, free_camera_metadata);
    camera_metadata_ro_entry_t streamFps{};
    if (!stockSessionConstructor() || !readMainRearFpsTable(source, &streamFps)) return result;

    constexpr uint32_t kFpsTag = ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES;
    constexpr uint32_t kDurationsTag = ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS;
    camera_metadata_ro_entry_t fps{}, durations{};
    if (find_camera_metadata_ro_entry(source, kFpsTag, &fps) || fps.type != TYPE_INT32 ||
        !fps.count || fps.count % 2 ||
        find_camera_metadata_ro_entry(source, kDurationsTag, &durations) ||
        durations.type != TYPE_INT64 || !durations.count || durations.count % kStreamFields) {
        return result;
    }

    std::vector<int64_t> minDurations(durations.data.i64, durations.data.i64 + durations.count);
    bool updated = false;
    for (size_t i = 0; i < minDurations.size(); i += kStreamFields) {
        if (minDurations[i] != HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED ||
            minDurations[i + 3] <= kVideoFrameDuration) continue;
        if (hasFixedVideoFps(streamFps, minDurations[i + 1], minDurations[i + 2])) {
            minDurations[i + 3] = kVideoFrameDuration;
            updated = true;
        }
    }
    if (!updated) return result;

    std::vector<int32_t> ranges(fps.data.i32, fps.data.i32 + fps.count);
    bool listed = false;
    for (size_t i = 0; i < ranges.size(); i += 2) {
        if (ranges[i] == kVideoFps && ranges[i + 1] == kVideoFps) listed = true;
    }
    if (!listed) ranges.insert(ranges.end(), {kVideoFps, kVideoFps});

    const size_t bytes = get_camera_metadata_data_count(source) +
        calculate_camera_metadata_entry_data_size(TYPE_INT32, ranges.size());
    result.reset(allocate_camera_metadata(get_camera_metadata_entry_count(source), bytes));
    if (!result || append_camera_metadata(result.get(), source) ||
        update_camera_metadata_entry(result.get(), fps.index, ranges.data(), ranges.size(), nullptr) ||
        update_camera_metadata_entry(result.get(), durations.index, minDurations.data(),
                                     minDurations.size(), nullptr) ||
        sort_camera_metadata(result.get())) {
        result.reset();
    }
    if (result) ALOGI("Main rear camera: publish supported 60 fps video streams");
    return result;
}

}  // namespace

__attribute__((visibility("default")))
void constructSession(void* self, camera3_device_t* device, const camera_metadata_t* characteristics,
                      const Callback& callback) asm(HOUJI_CAMX_SESSION_CTOR);

void constructSession(void* self, camera3_device_t* device, const camera_metadata_t* characteristics,
                      const Callback& callback) {
    const auto construct = stockSessionConstructor();
    LOG_ALWAYS_FATAL_IF(!construct || construct == constructSession,
                        "Cannot locate original CamX session constructor");
    adaptSessionOps(device, characteristics);
    construct(self, device, characteristics, callback);
}

void convertToAidl(const camera_metadata_t* metadata, AidlMetadata* output) {
    const auto convert = stockConvert();
    if (!convert || convert == &convertToAidl) {
        ALOGE("Cannot locate original CamX metadata converter");
        return;
    }
    auto normalized = normalizeVideoFps(metadata);
    if (!normalized && houjiAdaptOfflineRawMetadata) {
        normalized.reset(houjiAdaptOfflineRawMetadata(metadata));
    }
    convert(normalized ? normalized.get() : metadata, output);
}

}  // namespace android::hardware::camera::device::implementation
