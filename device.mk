
#
# Copyright (C) 2023 The Android Open Source Project
#
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from sm8650-common
$(call inherit-product, device/xiaomi/sm8650-common/common.mk)

# Get non-open-source specific aspects
$(call inherit-product, vendor/xiaomi/houji/houji-vendor.mk)

# Display
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/display/sdm_display_resolution_extn.xml:$(TARGET_COPY_OUT_VENDOR)/etc/display/sdm_display_resolution_extn.xml

PRODUCT_VENDOR_PROPERTIES += vendor.display.aspect_ratio_threshold=1

# MiuiCamera
ifneq ($(wildcard vendor/xiaomi/houji-camera/houji-camera-vendor.mk),)
$(call inherit-product-if-exists, device/xiaomi/houji-camera/device.mk)
endif

# Camera
PRODUCT_PACKAGES += \
    libhouji_camera_shim

# Euicc
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/permissions/privapp-permissions-euiccgoogle.xml:$(TARGET_COPY_OUT_PRODUCT)/etc/permissions/privapp-permissions-euiccgoogle.xml

PRODUCT_PACKAGES += \
    XiaomiEuicc \
    XiaomiEsimSwitcher

PRODUCT_BROKEN_VERIFY_USES_LIBRARIES := true

# Sensors
PRODUCT_PACKAGES += \
    lightnotifier.xiaomi \
    sensors.xiaomi.v2

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/sensors/hals.conf:$(TARGET_COPY_OUT_ODM)/etc/sensors/hals.conf

PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.lightnotifier.enabled=true \
    ro.vendor.sensors.xiaomi.udfps=true

# init
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/init/init.houji.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.houji.rc \

# Touchscreen
PRODUCT_PACKAGES += \
    vendor.lineage.touch-service.xiaomi

$(call soong_config_set, XIAOMI_TOUCH, HIGH_TOUCH_POLLING_PATH, /sys/devices/platform/synaptics_tcm.0/synaptics_tcm/high_touch_polling_rate)

# Recovery
$(call soong_config_set_bool,recovery,target_recovery_uses_qti_drm,true)

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)

# Overlays
PRODUCT_PACKAGES += \
    ApertureResHouji \
    FrameworksResHouji \
    HoujiEuiccOverlay \
    SettingsOverlayHouji \
    SystemUIResHouji

DEVICE_PACKAGE_OVERLAYS += \
    $(LOCAL_PATH)/overlay-custom

# Vibrator
PRODUCT_PACKAGES += \
    vendor.qti.hardware.vibrator.service.houji
