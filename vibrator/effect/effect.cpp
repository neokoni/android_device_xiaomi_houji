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

#include <aidl/android/hardware/vibrator/CompositePrimitive.h>
#include <aidl/android/hardware/vibrator/Effect.h>
#include <android-base/logging.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <unordered_map>
#include <vector>

#include "effect.h"

namespace {

using aidl::android::hardware::vibrator::CompositePrimitive;
using aidl::android::hardware::vibrator::Effect;

const uint32_t kDefaultPlayRateHz = 24000;
const uint32_t kHeavyClickPlayRateHz = 16000;
constexpr uint32_t kNominalResonanceHz = 170;
constexpr uint32_t kLowTickFrequencyHz = 150;
const uint16_t kPrimitiveMask = (1 << 15);
const uint32_t kMaxFifoSamples = std::numeric_limits<uint32_t>::max() / 1000;
constexpr uint32_t kTextureTickStartSample = 98;
constexpr uint32_t kTextureTickSamples = kDefaultPlayRateHz * 10 / 1000;
constexpr uint32_t kTextureTickFadeSamples = kDefaultPlayRateHz * 2 / 1000;
constexpr int32_t kTextureTickAmplitudeDivisor = 4;
constexpr int32_t kLightTickAmplitudeDivisor = 2;
constexpr uint32_t kShortestShapedPulseMs = 16;
constexpr uint32_t kLongestShapedPulseMs = 24;
constexpr int32_t kShortPulsePeak = 94;

struct CachedEffect {
    CachedEffect(uint32_t id, uint32_t length, uint32_t playRateHz = kDefaultPlayRateHz)
        : data(length), stream(id, length, playRateHz, data.data()) {}

    std::vector<int8_t> data;
    effect_stream stream;
};

std::mutex sEffectMutex;
std::unordered_map<uint32_t, std::unique_ptr<CachedEffect>> sEffectStreams;
std::array<std::unique_ptr<CachedEffect>, kLongestShapedPulseMs - kShortestShapedPulseMs + 1>
        sShortTimedStreams;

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

std::unique_ptr<CachedEffect> makeTextureTick(uint32_t effectId, int32_t amplitudeDivisor) {
    auto tick = readEffectStreamFromFile(static_cast<uint32_t>(Effect::TICK));
    if (!tick || tick->data.size() < kTextureTickStartSample + kTextureTickSamples) {
        return nullptr;
    }

    auto texture = std::make_unique<CachedEffect>(effectId, kTextureTickSamples);
    for (uint32_t index = 0; index < kTextureTickSamples; ++index) {
        const int32_t envelope = std::min({index, kTextureTickSamples - 1 - index,
                                           kTextureTickFadeSamples});
        const int32_t sample = tick->data[kTextureTickStartSample + index];
        texture->data[index] = sample * envelope /
                (static_cast<int32_t>(kTextureTickFadeSamples) * amplitudeDivisor);
    }
    return texture;
}

std::unique_ptr<CachedEffect> makePrimitivePulse(CompositePrimitive primitive, uint32_t frequencyHz,
                                                 uint32_t cycles, float attackFraction,
                                                 int32_t peak) {
    const uint32_t sampleCount = (kDefaultPlayRateHz * cycles + frequencyHz / 2) / frequencyHz;
    auto effect = std::make_unique<CachedEffect>(static_cast<uint32_t>(primitive), sampleCount);
    const float radiansPerSample = 2 * std::numbers::pi_v<float> * frequencyHz / kDefaultPlayRateHz;
    for (uint32_t index = 0; index < sampleCount; ++index) {
        const float position = static_cast<float>(index) / (sampleCount - 1);
        const float ramp = std::min(position / attackFraction,
                                    (1.0f - position) / (1.0f - attackFraction));
        const float envelope = ramp * ramp * (3.0f - 2.0f * ramp);
        effect->data[index] = std::lround(peak * envelope * std::sin(index * radiansPerSample));
    }
    return effect;
}

std::unique_ptr<CachedEffect> makePrimitive(CompositePrimitive primitive) {
    Effect source;
    switch (primitive) {
        case CompositePrimitive::CLICK:
            source = Effect::CLICK;
            break;
        case CompositePrimitive::THUD:
            source = Effect::THUD;
            break;
        case CompositePrimitive::LIGHT_TICK:
            source = Effect::TEXTURE_TICK;
            break;
        case CompositePrimitive::QUICK_RISE:
            return makePrimitivePulse(primitive, kNominalResonanceHz, 3, 0.75f, 90);
        case CompositePrimitive::SLOW_RISE:
            return makePrimitivePulse(primitive, kNominalResonanceHz, 7, 0.85f, 90);
        case CompositePrimitive::QUICK_FALL:
            return makePrimitivePulse(primitive, kNominalResonanceHz, 3, 0.20f, 90);
        case CompositePrimitive::LOW_TICK:
            return makePrimitivePulse(primitive, kLowTickFrequencyHz, 2, 0.35f, 36);
        default:
            return nullptr;
    }

    auto effect = readEffectStreamFromFile(static_cast<uint32_t>(source));
    if (!effect && source == Effect::TEXTURE_TICK) {
        effect = makeTextureTick(static_cast<uint32_t>(primitive), kLightTickAmplitudeDivisor);
    }
    if (effect) {
        effect->stream.effect_id = static_cast<uint32_t>(primitive);
        if (primitive == CompositePrimitive::CLICK) {
            for (auto& sample : effect->data) {
                sample += sample * (128 - std::abs(sample)) / 256;
            }
        }
    }
    return effect;
}

std::unique_ptr<CachedEffect> makeShortTimedPulse(uint32_t durationMs) {
    constexpr uint32_t samplesPerMs = kDefaultPlayRateHz / 1000;
    constexpr uint32_t tapSamples = 9 * samplesPerMs;
    constexpr float attackSamples = 1.5f * samplesPerMs;
    constexpr float releaseSamples = 3 * samplesPerMs;
    constexpr float radiansPerSample =
            2 * std::numbers::pi_v<float> * kNominalResonanceHz / kDefaultPlayRateHz;
    const uint32_t sampleCount = durationMs * samplesPerMs;
    auto pulse = std::make_unique<CachedEffect>(0, sampleCount);
    static_assert(tapSamples <= kShortestShapedPulseMs * samplesPerMs);
    for (uint32_t index = 0; index < tapSamples; ++index) {
        const float ramp = std::min({1.0f, index / attackSamples,
                                     (tapSamples - 1 - index) / releaseSamples});
        const float envelope = ramp * ramp * (3.0f - 2.0f * ramp);
        pulse->data[index] = std::lround(kShortPulsePeak * envelope *
                                        std::sin(index * radiansPerSample));
    }
    return pulse;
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
            effect = makeTextureTick(effectId, kTextureTickAmplitudeDivisor);
        } else if (!effect && (effectId & kPrimitiveMask) != 0) {
            effect = makePrimitive(static_cast<CompositePrimitive>(effectId & ~kPrimitiveMask));
        }
        entry->second = std::move(effect);
    }
    return entry->second ? &entry->second->stream : nullptr;
}

const effect_stream* get_short_timed_effect_stream(uint32_t durationMs) {
    if (durationMs < kShortestShapedPulseMs || durationMs > kLongestShapedPulseMs) {
        return nullptr;
    }

    std::lock_guard lock(sEffectMutex);
    auto& pulse = sShortTimedStreams[durationMs - kShortestShapedPulseMs];
    if (!pulse) {
        pulse = makeShortTimedPulse(durationMs);
    }
    return &pulse->stream;
}
