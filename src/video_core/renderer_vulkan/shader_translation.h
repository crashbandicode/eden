// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/shader_environment.h"

import common.types;

namespace Vulkan {

struct GraphicsPipelineCacheKey;

struct ShaderPools {
    void ReleaseContents() {
        flow_block.ReleaseContents();
        block.ReleaseContents();
        inst.ReleaseContents();
    }

    Shader::ObjectPool<Shader::IR::Inst> inst{8192};
    Shader::ObjectPool<Shader::IR::Block> block{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_block{32};
};

/// Everything about the device that a translation depends on. Nothing else of the device may be used to
/// translate: the whole struct is part of the name under which translations are kept on the disk.
struct TranslationDevice {
    Shader::Profile profile{};
    Shader::HostTranslateInfo host_info{};
    u32 driver_id{};
    u32 driver_version{};
    u32 api_version{};
    bool has_transform_feedback{};
    bool is_molten_vk{};
    /// Refuse shaders that are known to break the driver
    bool refuse_broken_patterns{};
    /// Limit of the shared memory of a compute shader, zero to keep what the guest asks for
    u32 max_shared_memory{};
};

/// The settings a translation reads by itself
struct TranslationSettings {
    [[nodiscard]] static TranslationSettings Current();

    u32 up_scale{};
    u32 down_shift{};
    u32 up_factor{};
    u32 down_factor{};
    u32 rescaling{};
    u32 no_loop_safety_checks{};

    bool operator==(const TranslationSettings&) const = default;
};

struct TranslatedStage {
    Shader::Info info{};
    std::vector<u32> code; ///< SPIR-V, empty when the stage is not used

    bool operator==(const TranslatedStage& rhs) const;
};

/// The stages of a graphics pipeline. A compute pipeline uses the first one.
using TranslatedShaders =
    std::array<TranslatedStage, Tegra::Engines::Maxwell3D::Regs::MaxShaderStage>;

/// Translates the shaders of a graphics pipeline. Returns nothing for shaders the driver can not take,
/// throws Shader::Exception for shaders Eden can not translate.
[[nodiscard]] std::optional<TranslatedShaders> TranslateGraphics(
    ShaderPools& pools, const TranslationDevice& device, const GraphicsPipelineCacheKey& key,
    std::span<Shader::Environment* const> envs);

[[nodiscard]] TranslatedShaders TranslateCompute(ShaderPools& pools, const TranslationDevice& device,
                                                 u64 unique_hash, u64 pipeline_hash,
                                                 Shader::Environment& env);

/// The name of one translation: a hash of everything that went into it, or of a SPIR-V module: of itself
struct TranslationKey {
    u128 hash{};
    u32 input_size{};

    bool operator==(const TranslationKey&) const = default;
};

/// The build of the translator and the device
[[nodiscard]] u128 HashTranslator(const TranslationDevice& device, std::span<const char> version);
[[nodiscard]] u128 HashTranslator(const TranslationDevice& device);

[[nodiscard]] TranslationKey MakeTranslationKey(
    const u128& translator, const TranslationSettings& settings, std::span<const char> pipeline_key,
    std::span<const VideoCommon::FileEnvironment> envs);

/// The name of a SPIR-V module. Never the same as a name of MakeTranslationKey.
[[nodiscard]] TranslationKey MakeCodeKey(std::span<const u32> code);

/// Translated shaders as bytes, the same bytes for the same shaders. The modules are only named: most
/// pipelines of a game share theirs with others.
[[nodiscard]] std::vector<char> EncodeTranslation(const TranslatedShaders& shaders);

/// Gives the module of a name, or an empty one
using LoadCode = std::function<std::vector<u32>(const TranslationKey& key)>;

/// Returns nothing unless the bytes are exactly one complete translation and every module is there
[[nodiscard]] std::optional<TranslatedShaders> DecodeTranslation(std::span<const char> data,
                                                                 const LoadCode& load_code);

} // namespace Vulkan
