#
# Copyright (C) 2023 The Android Open Source Project
#
# SPDX-License-Identifier: Apache-2.0
#

DEVICE_PATH := device/xiaomi/houji

# Inherit from sm8650-common
include device/xiaomi/sm8650-common/BoardConfigCommon.mk

# Display
TARGET_SCREEN_DENSITY := 467

# Kernel
TARGET_KERNEL_CONFIG += vendor/houji_GKI.config

# Recovery
PRODUCT_COPY_FILES += \
    $(DEVICE_PATH)/init/init.recovery.houji.rc:$(TARGET_COPY_OUT_RECOVERY)/root/vendor/etc/init/init.recovery.houji.rc

# OTA
TARGET_OTA_ASSERT_DEVICE := houji,houjiin

# Properties
TARGET_ODM_PROP += $(DEVICE_PATH)/configs/properties/odm.prop

# MiuiCamera
ifneq ($(wildcard vendor/xiaomi/houji-camera/houji-camera-vendor.mk),)
-include device/xiaomi/houji-camera/BoardConfig.mk
endif

# SEPolicy
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor

# Inherit from the proprietary version
include vendor/xiaomi/houji/BoardConfigVendor.mk
