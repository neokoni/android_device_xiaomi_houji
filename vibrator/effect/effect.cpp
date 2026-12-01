/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2022-2023 The LineageOS Project
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above
 *       copyright notice, this list of conditions and the following
 *       disclaimer in the documentation and/or other materials provided
 *       with the distribution.
 *     * Neither the name of The Linux Foundation nor the names of its
 *       contributors may be used to endorse or promote products derived
 *       from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
 * OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * Changes from Qualcomm Innovation Center are provided under the following license:
 * Copyright (c) 2022-2023 Qualcomm Innovation Center, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#define LOG_TAG "libqtivibratoreffect.xiaomi"

#include <aidl/android/hardware/vibrator/Effect.h>
#include <android-base/logging.h>
#include <algorithm>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "effect.h"

namespace {

using aidl::android::hardware::vibrator::Effect;

const uint32_t kDefaultPlayRateHz = 24000;
const uint32_t kHeavyClickPlayRateHz = 16000;
const uint16_t kPrimitiveMask = (1 << 15);
const uint32_t kMaxFifoSamples = std::numeric_limits<uint32_t>::max() / 1000;
constexpr uint32_t kTextureTickStartSample = 98;
constexpr uint32_t kTextureTickSamples = kDefaultPlayRateHz * 10 / 1000;
constexpr uint32_t kTextureTickFadeSamples = kDefaultPlayRateHz * 2 / 1000;
constexpr int32_t kTextureTickAmplitudeDivisor = 4;

struct CachedEffect {
    CachedEffect(uint32_t id, uint32_t length, uint32_t playRateHz = kDefaultPlayRateHz)
        : data(length), stream(id, length, playRateHz, data.data()) {}

    std::vector<int8_t> data;
    effect_stream stream;
};

std::mutex sEffectMutex;
std::unordered_map<uint32_t, std::unique_ptr<CachedEffect>> sEffectStreams;

std::unique_ptr<CachedEffect> readEffectStreamFromFile(uint32_t uniqueEffectId) {
    std::string filePath;

    uint32_t effectId = uniqueEffectId & ~kPrimitiveMask;

    if ((uniqueEffectId & kPrimitiveMask) != 0) {
        filePath = "/vendor/etc/vibrator/primitive_effect_" + std::to_string(effectId) + ".bin";
    } else {
        filePath = "/vendor/etc/vibrator/effect_" + std::to_string(effectId) + ".bin";
    }

    LOG(VERBOSE) << "Reading fifo data for effect " << effectId << " from " << filePath;

    std::ifstream data(filePath, std::ios::binary | std::ios::ate);
    if (!data.is_open()) {
        return nullptr;
    }

    const std::streamoff fileSize = data.tellg();
    if (fileSize <= 0 || fileSize > kMaxFifoSamples) {
        LOG(ERROR) << "Invalid RTP waveform size for " << filePath;
        return nullptr;
    }

    const uint32_t playRateHz = uniqueEffectId == static_cast<uint32_t>(Effect::HEAVY_CLICK)
                                        ? kHeavyClickPlayRateHz
                                        : kDefaultPlayRateHz;
    auto effect = std::make_unique<CachedEffect>(effectId, static_cast<uint32_t>(fileSize),
                                                 playRateHz);
    data.seekg(0);
    if (!data.read(reinterpret_cast<char*>(effect->data.data()), fileSize)) {
        LOG(ERROR) << "Failed to read RTP waveform " << filePath;
        return nullptr;
    }
    return effect;
}

std::unique_ptr<CachedEffect> repeatForDoubleClick(const CachedEffect& pulse) {
    const uint32_t pulseSamples = pulse.stream.length;
    const uint32_t gapSamples = 2 * pulseSamples;
    const uint32_t totalSamples = 2 * pulseSamples + gapSamples;
    if (totalSamples > kMaxFifoSamples) {
        LOG(ERROR) << "Double click waveform exceeds the FIFO sample limit";
        return nullptr;
    }

    auto effect = std::make_unique<CachedEffect>(pulse.stream.effect_id, totalSamples);
    std::copy(pulse.data.begin(), pulse.data.end(), effect->data.begin());
    std::copy(pulse.data.begin(), pulse.data.end(), effect->data.begin() + pulseSamples + gapSamples);
    return effect;
}

std::unique_ptr<CachedEffect> makeTextureTick() {
    auto tick = readEffectStreamFromFile(static_cast<uint32_t>(Effect::TICK));
    if (!tick || tick->data.size() < kTextureTickStartSample + kTextureTickSamples) {
        return nullptr;
    }

    auto texture = std::make_unique<CachedEffect>(static_cast<uint32_t>(Effect::TEXTURE_TICK),
                                                  kTextureTickSamples);
    for (uint32_t index = 0; index < kTextureTickSamples; ++index) {
        const int32_t envelope = std::min({index, kTextureTickSamples - 1 - index,
                                           kTextureTickFadeSamples});
        const int32_t sample = tick->data[kTextureTickStartSample + index];
        texture->data[index] = sample * envelope /
                (static_cast<int32_t>(kTextureTickFadeSamples) * kTextureTickAmplitudeDivisor);
    }
    return texture;
}

}  // namespace

const struct effect_stream* get_effect_stream(uint32_t effectId) {
    std::lock_guard lock(sEffectMutex);
    auto [entry, inserted] = sEffectStreams.try_emplace(effectId);
    if (inserted) {
        auto effect = readEffectStreamFromFile(effectId);
        if (effect && effectId == static_cast<uint32_t>(Effect::DOUBLE_CLICK)) {
            effect = repeatForDoubleClick(*effect);
        } else if (!effect && effectId == static_cast<uint32_t>(Effect::TEXTURE_TICK)) {
            effect = makeTextureTick();
        }
        entry->second = std::move(effect);
    }
    return entry->second ? &entry->second->stream : nullptr;
}
