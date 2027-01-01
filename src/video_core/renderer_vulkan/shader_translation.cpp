// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <bitset>
#include <cstring>
#include <map>
#include <type_traits>
#include <utility>

#include "common/assert.h"
#include "common/logging.h"

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/program_header.h"
#include "video_core/renderer_vulkan/shader_translation.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/surface.h"
#include "video_core/transform_feedback.h"

#include "translator_version.h"

import common.hash;
import common.settings;
import common.types;

namespace Vulkan {
namespace {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;
using Shader::Backend::SPIRV::EmitSPIRV;
using Shader::Maxwell::ConvertLegacyToGeneric;
using Shader::Maxwell::GenerateGeometryPassthrough;
using Shader::Maxwell::MergeDualVertexPrograms;
using Shader::Maxwell::TranslateProgram;

Shader::OutputTopology MaxwellToOutputTopology(Maxwell::PrimitiveTopology topology) {
    switch (topology) {
    case Maxwell::PrimitiveTopology::Points:
        return Shader::OutputTopology::PointList;
    case Maxwell::PrimitiveTopology::LineStrip:
        return Shader::OutputTopology::LineStrip;
    default:
        return Shader::OutputTopology::TriangleStrip;
    }
}

Shader::CompareFunction MaxwellToCompareFunction(Maxwell::ComparisonOp comparison) {
    switch (comparison) {
    case Maxwell::ComparisonOp::Never_D3D:
    case Maxwell::ComparisonOp::Never_GL:
        return Shader::CompareFunction::Never;
    case Maxwell::ComparisonOp::Less_D3D:
    case Maxwell::ComparisonOp::Less_GL:
        return Shader::CompareFunction::Less;
    case Maxwell::ComparisonOp::Equal_D3D:
    case Maxwell::ComparisonOp::Equal_GL:
        return Shader::CompareFunction::Equal;
    case Maxwell::ComparisonOp::LessEqual_D3D:
    case Maxwell::ComparisonOp::LessEqual_GL:
        return Shader::CompareFunction::LessThanEqual;
    case Maxwell::ComparisonOp::Greater_D3D:
    case Maxwell::ComparisonOp::Greater_GL:
        return Shader::CompareFunction::Greater;
    case Maxwell::ComparisonOp::NotEqual_D3D:
    case Maxwell::ComparisonOp::NotEqual_GL:
        return Shader::CompareFunction::NotEqual;
    case Maxwell::ComparisonOp::GreaterEqual_D3D:
    case Maxwell::ComparisonOp::GreaterEqual_GL:
        return Shader::CompareFunction::GreaterThanEqual;
    case Maxwell::ComparisonOp::Always_D3D:
    case Maxwell::ComparisonOp::Always_GL:
        return Shader::CompareFunction::Always;
    }
    UNIMPLEMENTED_MSG("Unimplemented comparison op={}", comparison);
    return {};
}

Shader::AttributeType CastAttributeType(const FixedPipelineState::VertexAttribute& attr) {
    if (attr.enabled == 0) {
        return Shader::AttributeType::Disabled;
    }
    switch (attr.Type()) {
    case Maxwell::VertexAttribute::Type::UnusedEnumDoNotUseBecauseItWillGoAway:
        ASSERT_MSG(false, "Invalid vertex attribute type!");
        return Shader::AttributeType::Disabled;
    case Maxwell::VertexAttribute::Type::SNorm:
    case Maxwell::VertexAttribute::Type::UNorm:
    case Maxwell::VertexAttribute::Type::Float:
        return Shader::AttributeType::Float;
    case Maxwell::VertexAttribute::Type::SInt:
        return Shader::AttributeType::SignedInt;
    case Maxwell::VertexAttribute::Type::UInt:
        return Shader::AttributeType::UnsignedInt;
    case Maxwell::VertexAttribute::Type::UScaled:
        return Shader::AttributeType::UnsignedScaled;
    case Maxwell::VertexAttribute::Type::SScaled:
        return Shader::AttributeType::SignedScaled;
    }
    return Shader::AttributeType::Float;
}

Shader::AttributeType AttributeType(const FixedPipelineState& state, size_t index) {
    switch (state.DynamicAttributeType(index)) {
    case 0:
        return Shader::AttributeType::Disabled;
    case 1:
        return Shader::AttributeType::Float;
    case 2:
        return Shader::AttributeType::SignedInt;
    case 3:
        return Shader::AttributeType::UnsignedInt;
    }
    return Shader::AttributeType::Disabled;
}

Shader::RuntimeInfo MakeRuntimeInfo(std::span<const Shader::IR::Program> programs,
                                    const GraphicsPipelineCacheKey& key,
                                    const Shader::IR::Program& program,
                                    const Shader::IR::Program* previous_program,
                                    const TranslationDevice& device) {
    Shader::RuntimeInfo info;
    if (previous_program) {
        info.previous_stage_stores = previous_program->info.stores;
        info.previous_stage_legacy_stores_mapping = previous_program->info.legacy_stores_mapping;
        if (previous_program->is_geometry_passthrough) {
            info.previous_stage_stores.mask |= previous_program->info.passthrough.mask;
        }
    } else {
        info.previous_stage_stores.mask.set();
    }
    const Shader::Stage stage{program.stage};
    const bool has_geometry{key.unique_hashes[4] != 0 && !programs[4].is_geometry_passthrough};
    const bool gl_ndc{key.state.ndc_minus_one_to_one != 0};
    const float point_size{std::bit_cast<float>(key.state.point_size)};
    switch (stage) {
    case Shader::Stage::VertexB:
        if (!has_geometry) {
            if (key.state.topology == Maxwell::PrimitiveTopology::Points) {
                info.fixed_state_point_size = point_size;
            }
            if (key.state.xfb_enabled) {
                if (device.has_transform_feedback) {
                    auto [varyings, count] =
                        VideoCommon::MakeTransformFeedbackVaryings(key.state.xfb_state);
                    info.xfb_varyings = varyings;
                    info.xfb_count = count;
                } else {
                    LOG_WARNING(Render_Vulkan, "XFB requested in pipeline key but device lacks VK_EXT_transform_feedback; ignoring XFB decorations");
                }
            }
            info.convert_depth_mode = gl_ndc;
        }
        if (key.state.dynamic_vertex_input) {
            for (size_t index = 0; index < Maxwell::NumVertexAttributes; ++index) {
                info.generic_input_types[index] = AttributeType(key.state, index);
            }
        } else {
            std::ranges::transform(key.state.attributes, info.generic_input_types.begin(),
                                   &CastAttributeType);
        }
        break;
    case Shader::Stage::TessellationEval:
        info.tess_clockwise = key.state.tessellation_clockwise != 0;
        info.tess_primitive = [&key] {
            const u32 raw{key.state.tessellation_primitive.Value()};
            switch (static_cast<Maxwell::Tessellation::DomainType>(raw)) {
            case Maxwell::Tessellation::DomainType::Isolines:
                return Shader::TessPrimitive::Isolines;
            case Maxwell::Tessellation::DomainType::Triangles:
                return Shader::TessPrimitive::Triangles;
            case Maxwell::Tessellation::DomainType::Quads:
                return Shader::TessPrimitive::Quads;
            }
            ASSERT(false);
            return Shader::TessPrimitive::Triangles;
        }();
        info.tess_spacing = [&] {
            const u32 raw{key.state.tessellation_spacing};
            switch (static_cast<Maxwell::Tessellation::Spacing>(raw)) {
            case Maxwell::Tessellation::Spacing::Integer:
                return Shader::TessSpacing::Equal;
            case Maxwell::Tessellation::Spacing::FractionalOdd:
                return Shader::TessSpacing::FractionalOdd;
            case Maxwell::Tessellation::Spacing::FractionalEven:
                return Shader::TessSpacing::FractionalEven;
            }
            ASSERT(false);
            return Shader::TessSpacing::Equal;
        }();
        break;
    case Shader::Stage::Geometry:
        if (program.output_topology == Shader::OutputTopology::PointList) {
            info.fixed_state_point_size = point_size;
        }
        if (key.state.xfb_enabled != 0) {
            if (device.has_transform_feedback) {
                auto [varyings, count] =
                    VideoCommon::MakeTransformFeedbackVaryings(key.state.xfb_state);
                info.xfb_varyings = varyings;
                info.xfb_count = count;
            } else {
                LOG_WARNING(Render_Vulkan, "XFB requested in pipeline key but device lacks VK_EXT_transform_feedback; ignoring XFB decorations");
            }
        }
        info.convert_depth_mode = gl_ndc;
        break;
    case Shader::Stage::Fragment: {
        info.alpha_test_func = MaxwellToCompareFunction(
            key.state.UnpackComparisonOp(key.state.alpha_test_func.Value()));
        info.alpha_test_reference = std::bit_cast<float>(key.state.alpha_test_ref);

        info.dual_source_blend = key.state.attachment0_dual_source_blend != 0;

        if (device.is_molten_vk) {
            for (size_t i = 0; i < 8; ++i) {
                const auto format = static_cast<Tegra::RenderTargetFormat>(key.state.color_formats[i]);
                const auto pixel_format = VideoCore::Surface::PixelFormatFromRenderTargetFormat(format);
                if (VideoCore::Surface::IsPixelFormatInteger(pixel_format)) {
                    if (VideoCore::Surface::IsPixelFormatSignedInteger(pixel_format)) {
                        info.color_output_types[i] = Shader::AttributeType::SignedInt;
                    } else {
                        info.color_output_types[i] = Shader::AttributeType::UnsignedInt;
                    }
                } else {
                    info.color_output_types[i] = Shader::AttributeType::Float;
                }
            }
        }
        break;
    }
    default:
        break;
    }
    switch (key.state.topology) {
    case Maxwell::PrimitiveTopology::Points:
        info.input_topology = Shader::InputTopology::Points;
        break;
    case Maxwell::PrimitiveTopology::Lines:
    case Maxwell::PrimitiveTopology::LineLoop:
    case Maxwell::PrimitiveTopology::LineStrip:
        info.input_topology = Shader::InputTopology::Lines;
        break;
    case Maxwell::PrimitiveTopology::Triangles:
    case Maxwell::PrimitiveTopology::TriangleStrip:
    case Maxwell::PrimitiveTopology::TriangleFan:
    case Maxwell::PrimitiveTopology::Quads:
    case Maxwell::PrimitiveTopology::QuadStrip:
    case Maxwell::PrimitiveTopology::Polygon:
    case Maxwell::PrimitiveTopology::Patches:
        info.input_topology = Shader::InputTopology::Triangles;
        break;
    case Maxwell::PrimitiveTopology::LinesAdjacency:
    case Maxwell::PrimitiveTopology::LineStripAdjacency:
        info.input_topology = Shader::InputTopology::LinesAdjacency;
        break;
    case Maxwell::PrimitiveTopology::TrianglesAdjacency:
    case Maxwell::PrimitiveTopology::TriangleStripAdjacency:
        info.input_topology = Shader::InputTopology::TrianglesAdjacency;
        break;
    }
    info.force_early_z = key.state.early_z != 0;
    info.y_negate = key.state.y_negate != 0;
    return info;
}

/// Reads or writes values one after the other. One list of members serves both directions, so what is
/// read can not differ from what was written.
class Writer {
public:
    static constexpr bool IS_READER = false;

    void Bytes(const void* data, size_t size) {
        const char* const bytes{static_cast<const char*>(data)};
        out.insert(out.end(), bytes, bytes + size);
    }

    std::vector<char> out;
};

class Reader {
public:
    static constexpr bool IS_READER = true;

    explicit Reader(std::span<const char> data_, const LoadCode& load_code_)
        : data{data_}, load_code{&load_code_} {}

    void Bytes(void* out, size_t size) {
        if (failed || size > data.size()) {
            failed = true;
            std::memset(out, 0, size);
            return;
        }
        std::memcpy(out, data.data(), size);
        data = data.subspan(size);
    }

    std::span<const char> data;
    const LoadCode* load_code{};
    bool failed{};
};

/// Number of elements that follow. An impossible number stops the reading.
template <typename Archive>
size_t Count(Archive& archive, size_t size, size_t limit) {
    u32 count{static_cast<u32>(size)};
    archive.Bytes(&count, sizeof(count));
    if constexpr (Archive::IS_READER) {
        if (count > limit) {
            archive.failed = true;
            count = 0;
        }
    }
    return count;
}

// More elements than any shader has. Only keeps damaged data from asking for memory.
constexpr size_t MAX_ELEMENTS = 1U << 16;
constexpr u32 SPIRV_MAGIC = 0x07230203;
// Set in the size of a module's name, which is never that large
constexpr u32 CODE_KEY_FLAG = 1U << 31;

template <typename Archive, typename... Values>
void Visit(Archive& archive, Values&... values);

template <typename Archive, typename T>
    requires std::is_arithmetic_v<T> || std::is_enum_v<T>
void VisitOne(Archive& archive, T& value) {
    if constexpr (std::is_same_v<std::remove_const_t<T>, bool>) {
        u8 byte{Archive::IS_READER ? u8{} : static_cast<u8>(value)};
        archive.Bytes(&byte, sizeof(byte));
        if constexpr (Archive::IS_READER) {
            archive.failed |= byte > 1;
            value = byte == 1;
        }
    } else {
        archive.Bytes(&value, sizeof(value));
    }
}

template <typename Archive, size_t Bits>
void VisitOne(Archive& archive, std::bitset<Bits>& value) {
    static_assert(std::is_trivially_copyable_v<std::bitset<Bits>>);
    archive.Bytes(&value, sizeof(value));
}

template <typename Archive, typename T, size_t Size>
void VisitOne(Archive& archive, std::array<T, Size>& values) {
    for (T& value : values) {
        Visit(archive, value);
    }
}

template <typename Archive, typename Key, typename Value>
void VisitOne(Archive& archive, std::map<Key, Value>& map) {
    const size_t count{Count(archive, map.size(), MAX_ELEMENTS)};
    if constexpr (Archive::IS_READER) {
        map.clear();
        for (size_t index = 0; index < count && !archive.failed; ++index) {
            Key key{};
            Value value{};
            Visit(archive, key, value);
            map.emplace(key, value);
        }
    } else {
        for (auto& [key, value] : map) {
            Visit(archive, key, value);
        }
    }
}

template <typename Archive, typename Container>
void VisitList(Archive& archive, Container& values, size_t limit) {
    const size_t count{Count(archive, values.size(), limit)};
    if constexpr (Archive::IS_READER) {
        values.clear();
        for (size_t index = 0; index < count && !archive.failed; ++index) {
            Visit(archive, values.emplace_back());
        }
    } else {
        for (auto& value : values) {
            Visit(archive, value);
        }
    }
}

template <typename Archive, typename T, size_t Size>
void VisitOne(Archive& archive, boost::container::static_vector<T, Size>& values) {
    VisitList(archive, values, Size);
}

template <typename Archive, typename T, size_t Size>
void VisitOne(Archive& archive, boost::container::small_vector<T, Size>& values) {
    VisitList(archive, values, MAX_ELEMENTS);
}

// The lists of names below are complete by construction: with a member too many or too few the
// compiler refuses them.

template <typename Archive>
void VisitOne(Archive& archive, Shader::VaryingState& value) {
    auto& [mask] = value;
    Visit(archive, mask);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::ConstantBufferDescriptor& value) {
    auto& [index, count] = value;
    Visit(archive, index, count);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::StorageBufferDescriptor& value) {
    auto& [cbuf_index, cbuf_offset, count, is_written] = value;
    Visit(archive, cbuf_index, cbuf_offset, count, is_written);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::TextureBufferDescriptor& value) {
    auto& [has_secondary, cbuf_index, cbuf_offset, shift_left, secondary_cbuf_index,
           secondary_cbuf_offset, secondary_shift_left, count, size_shift, mask, secondary_mask] =
        value;
    Visit(archive, has_secondary, cbuf_index, cbuf_offset, shift_left, secondary_cbuf_index,
          secondary_cbuf_offset, secondary_shift_left, count, size_shift, mask, secondary_mask);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::ImageBufferDescriptor& value) {
    auto& [format, is_written, is_read, is_integer, cbuf_index, cbuf_offset, count, size_shift] =
        value;
    Visit(archive, format, is_written, is_read, is_integer, cbuf_index, cbuf_offset, count,
          size_shift);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::TextureDescriptor& value) {
    auto& [type, is_depth, is_multisample, is_integer, has_secondary, cbuf_index, cbuf_offset,
           shift_left, secondary_cbuf_index, secondary_cbuf_offset, secondary_shift_left, count,
           size_shift, has_index_cbuf, index_cbuf_index, index_cbuf_offset, index_shift, mask,
           secondary_mask] = value;
    Visit(archive, type, is_depth, is_multisample, is_integer, has_secondary, cbuf_index, cbuf_offset,
          shift_left, secondary_cbuf_index, secondary_cbuf_offset, secondary_shift_left, count,
          size_shift, has_index_cbuf, index_cbuf_index, index_cbuf_offset, index_shift, mask,
          secondary_mask);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::ImageDescriptor& value) {
    auto& [type, format, is_written, is_read, is_integer, cbuf_index, cbuf_offset, count,
           size_shift] = value;
    Visit(archive, type, format, is_written, is_read, is_integer, cbuf_index, cbuf_offset, count,
          size_shift);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::Info& value) {
    auto& [uses_workgroup_id, uses_local_invocation_id, uses_invocation_id, uses_invocation_info,
           uses_sample_id, uses_is_helper_invocation, uses_subgroup_invocation_id,
           uses_subgroup_shuffles, uses_quad_shuffles, uses_patches, interpolation, loads, stores,
           passthrough, legacy_stores_mapping, loads_indexed_attributes, stores_frag_color,
           stores_sample_mask, stores_frag_depth, stores_tess_level_outer, stores_tess_level_inner,
           stores_indexed_attributes, stores_global_memory, uses_local_memory, uses_fp16,
           uses_fp64, uses_fp16_denorms_flush, uses_fp16_denorms_preserve, uses_fp32_denorms_flush,
           uses_fp32_denorms_preserve, uses_int8, uses_int16, uses_int64, uses_image_1d,
           uses_sampled_1d, uses_sparse_residency, uses_demote_to_helper_invocation,
           uses_subgroup_vote, uses_subgroup_mask, uses_fswzadd, uses_derivatives,
           uses_typeless_image_reads, uses_typeless_image_writes, uses_image_buffers,
           uses_shared_increment, uses_shared_decrement, uses_global_increment,
           uses_global_decrement, uses_atomic_f32_add, uses_atomic_f16x2_add,
           uses_atomic_f16x2_min, uses_atomic_f16x2_max, uses_atomic_f32x2_add,
           uses_atomic_f32x2_min, uses_atomic_f32x2_max, uses_atomic_s32_min, uses_atomic_s32_max,
           uses_int64_bit_atomics, uses_global_memory, uses_atomic_image_u32, uses_shadow_lod,
           uses_rescaling_uniform, uses_cbuf_indirect, uses_render_area,
           used_constant_buffer_types, used_storage_buffer_types, used_indirect_cbuf_types,
           constant_buffer_mask, constant_buffer_used_sizes, nvn_buffer_base, nvn_buffer_used,
           requires_layer_emulation, emulated_layer, used_clip_distances,
           constant_buffer_descriptors, storage_buffers_descriptors, texture_buffer_descriptors,
           image_buffer_descriptors, texture_descriptors, image_descriptors] = value;
    Visit(archive, uses_workgroup_id, uses_local_invocation_id, uses_invocation_id,
                   uses_invocation_info, uses_sample_id, uses_is_helper_invocation,
                   uses_subgroup_invocation_id, uses_subgroup_shuffles, uses_quad_shuffles,
                   uses_patches, interpolation, loads, stores, passthrough, legacy_stores_mapping,
                   loads_indexed_attributes, stores_frag_color, stores_sample_mask,
                   stores_frag_depth, stores_tess_level_outer, stores_tess_level_inner,
                   stores_indexed_attributes, stores_global_memory, uses_local_memory, uses_fp16,
                   uses_fp64, uses_fp16_denorms_flush, uses_fp16_denorms_preserve,
                   uses_fp32_denorms_flush, uses_fp32_denorms_preserve, uses_int8, uses_int16,
                   uses_int64, uses_image_1d, uses_sampled_1d, uses_sparse_residency,
                   uses_demote_to_helper_invocation, uses_subgroup_vote, uses_subgroup_mask,
                   uses_fswzadd, uses_derivatives, uses_typeless_image_reads,
                   uses_typeless_image_writes, uses_image_buffers, uses_shared_increment,
                   uses_shared_decrement, uses_global_increment, uses_global_decrement,
                   uses_atomic_f32_add, uses_atomic_f16x2_add, uses_atomic_f16x2_min,
                   uses_atomic_f16x2_max, uses_atomic_f32x2_add, uses_atomic_f32x2_min,
                   uses_atomic_f32x2_max, uses_atomic_s32_min, uses_atomic_s32_max,
                   uses_int64_bit_atomics, uses_global_memory, uses_atomic_image_u32,
                   uses_shadow_lod, uses_rescaling_uniform, uses_cbuf_indirect, uses_render_area,
                   used_constant_buffer_types, used_storage_buffer_types, used_indirect_cbuf_types,
                   constant_buffer_mask, constant_buffer_used_sizes, nvn_buffer_base,
                   nvn_buffer_used, requires_layer_emulation, emulated_layer, used_clip_distances,
                   constant_buffer_descriptors, storage_buffers_descriptors,
                   texture_buffer_descriptors, image_buffer_descriptors, texture_descriptors,
                   image_descriptors);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::Profile& value) {
    auto& [supported_spirv, unified_descriptor_binding, support_descriptor_aliasing, support_int8,
           support_uniform_and_storage_buffer_8bit, support_storage_buffer_8bit, support_int16,
           support_uniform_and_storage_buffer_16bit, support_storage_buffer_16bit, support_int64,
           support_vertex_instance_id, support_float_controls, support_separate_denorm_behavior,
           support_separate_rounding_mode, support_fp16_denorm_preserve,
           support_fp32_denorm_preserve, support_fp16_denorm_flush, support_fp32_denorm_flush,
           support_fp16_signed_zero_nan_preserve, support_fp32_signed_zero_nan_preserve,
           support_fp64_signed_zero_nan_preserve, support_explicit_workgroup_layout,
           support_workgroup_layout_8bit_access, support_workgroup_layout_16bit_access,
           support_shader_quad_control, support_quad_shuffles, support_vote,
           support_shuffle_relative, supported_subgroup_stages,
           support_viewport_index_layer_non_geometry, support_viewport_mask,
           support_typeless_image_loads, support_demote_to_helper_invocation,
           support_int64_atomics, support_shared_int64_atomics, support_derivative_control,
           support_geometry_shader_passthrough, support_native_ndc, support_gl_nv_gpu_shader_5,
           support_gl_amd_gpu_shader_half_float, support_gl_texture_shadow_lod,
           support_gl_warp_intrinsics, support_gl_variable_aoffi, support_gl_sparse_textures,
           support_gl_derivative_control, support_scaled_attributes, support_multi_viewport,
           support_geometry_streams, support_sampled_image_array_nonuniform_indexing,
           support_storage_image_array_nonuniform_indexing,
           support_uniform_texel_buffer_array_nonuniform_indexing,
           support_storage_texel_buffer_array_nonuniform_indexing,
           warp_size_potentially_larger_than_guest, lower_left_origin_mode,
           need_declared_frag_colors, need_fastmath_off, need_gather_subpixel_offset,
           has_broken_spirv_clamp, has_broken_spirv_position_input,
           has_broken_unsigned_image_offsets, has_broken_signed_operations,
           has_broken_fp16_float_controls, has_broken_fp32_denorm_flush,
           has_gl_component_indexing_bug, has_gl_precise_bug, has_gl_cbuf_ftou_bug,
           has_gl_bool_ref_bug, ignore_nan_fp_comparisons,
           has_broken_spirv_subgroup_mask_vector_extract_dynamic,
           has_broken_spirv_subgroup_shuffle, max_subgroup_size, gl_max_compute_smem_size,
           has_broken_robust, min_ssbo_alignment, max_user_clip_distances] = value;
    Visit(archive, supported_spirv, unified_descriptor_binding, support_descriptor_aliasing,
                   support_int8, support_uniform_and_storage_buffer_8bit,
                   support_storage_buffer_8bit, support_int16,
                   support_uniform_and_storage_buffer_16bit, support_storage_buffer_16bit,
                   support_int64, support_vertex_instance_id, support_float_controls,
                   support_separate_denorm_behavior, support_separate_rounding_mode,
                   support_fp16_denorm_preserve, support_fp32_denorm_preserve,
                   support_fp16_denorm_flush, support_fp32_denorm_flush,
                   support_fp16_signed_zero_nan_preserve, support_fp32_signed_zero_nan_preserve,
                   support_fp64_signed_zero_nan_preserve, support_explicit_workgroup_layout,
                   support_workgroup_layout_8bit_access, support_workgroup_layout_16bit_access,
                   support_shader_quad_control, support_quad_shuffles, support_vote,
                   support_shuffle_relative, supported_subgroup_stages,
                   support_viewport_index_layer_non_geometry, support_viewport_mask,
                   support_typeless_image_loads, support_demote_to_helper_invocation,
                   support_int64_atomics, support_shared_int64_atomics, support_derivative_control,
                   support_geometry_shader_passthrough, support_native_ndc,
                   support_gl_nv_gpu_shader_5, support_gl_amd_gpu_shader_half_float,
                   support_gl_texture_shadow_lod, support_gl_warp_intrinsics,
                   support_gl_variable_aoffi, support_gl_sparse_textures,
                   support_gl_derivative_control, support_scaled_attributes,
                   support_multi_viewport, support_geometry_streams,
                   support_sampled_image_array_nonuniform_indexing,
                   support_storage_image_array_nonuniform_indexing,
                   support_uniform_texel_buffer_array_nonuniform_indexing,
                   support_storage_texel_buffer_array_nonuniform_indexing,
                   warp_size_potentially_larger_than_guest, lower_left_origin_mode,
                   need_declared_frag_colors, need_fastmath_off, need_gather_subpixel_offset,
                   has_broken_spirv_clamp, has_broken_spirv_position_input,
                   has_broken_unsigned_image_offsets, has_broken_signed_operations,
                   has_broken_fp16_float_controls, has_broken_fp32_denorm_flush,
                   has_gl_component_indexing_bug, has_gl_precise_bug, has_gl_cbuf_ftou_bug,
                   has_gl_bool_ref_bug, ignore_nan_fp_comparisons,
                   has_broken_spirv_subgroup_mask_vector_extract_dynamic,
                   has_broken_spirv_subgroup_shuffle, max_subgroup_size, gl_max_compute_smem_size,
                   has_broken_robust, min_ssbo_alignment, max_user_clip_distances);
}

template <typename Archive>
void VisitOne(Archive& archive, Shader::HostTranslateInfo& value) {
    auto& [min_ssbo_alignment, max_per_stage_descriptor_sampled_images, max_per_stage_resources,
           max_descriptor_set_samplers, max_descriptor_set_uniform_buffers,
           max_descriptor_set_uniform_buffers_dynamic, max_descriptor_set_storage_buffers,
           max_descriptor_set_storage_buffers_dynamic, max_descriptor_set_sampled_images,
           max_descriptor_set_storage_images, max_descriptor_set_input_attachements,
           support_float64, support_float16, support_int64, needs_demote_reorder,
           support_snorm_render_buffer, support_viewport_index_layer, support_viewport_mask,
           support_geometry_shader_passthrough, support_conditional_barrier,
           single_lane_geometry_subgroups, support_attribute_texture_handle] = value;
    Visit(archive, min_ssbo_alignment, max_per_stage_descriptor_sampled_images,
                   max_per_stage_resources, max_descriptor_set_samplers,
                   max_descriptor_set_uniform_buffers, max_descriptor_set_uniform_buffers_dynamic,
                   max_descriptor_set_storage_buffers, max_descriptor_set_storage_buffers_dynamic,
                   max_descriptor_set_sampled_images, max_descriptor_set_storage_images,
                   max_descriptor_set_input_attachements, support_float64, support_float16,
                   support_int64, needs_demote_reorder, support_snorm_render_buffer,
                   support_viewport_index_layer, support_viewport_mask,
                   support_geometry_shader_passthrough, support_conditional_barrier,
                   single_lane_geometry_subgroups, support_attribute_texture_handle);
}

template <typename Archive>
void VisitOne(Archive& archive, TranslationDevice& value) {
    auto& [profile, host_info, driver_id, driver_version, api_version, has_transform_feedback,
           is_molten_vk, refuse_broken_patterns, max_shared_memory] = value;
    Visit(archive, profile, host_info, driver_id, driver_version, api_version, has_transform_feedback,
          is_molten_vk, refuse_broken_patterns, max_shared_memory);
}

template <typename Archive>
void VisitOne(Archive& archive, TranslatedStage& value) {
    auto& [info, code] = value;
    bool is_used{!code.empty()};
    Visit(archive, is_used);
    if (!is_used) {
        return;
    }
    TranslationKey name;
    if constexpr (!Archive::IS_READER) {
        name = MakeCodeKey(code);
    }
    Visit(archive, name.hash, name.input_size, info);
    if constexpr (Archive::IS_READER) {
        if (!archive.failed) {
            code = (*archive.load_code)(name);
            archive.failed = code.empty() || code.front() != SPIRV_MAGIC ||
                             name.input_size != (code.size() * sizeof(u32) | CODE_KEY_FLAG);
        }
    }
}

template <typename Archive, typename... Values>
void Visit(Archive& archive, Values&... values) {
    (VisitOne(archive, values), ...);
}

u128 Hash(std::span<const char> data) {
    return Common::CityHash128(data.data(), data.size());
}

} // Anonymous namespace

TranslationSettings TranslationSettings::Current() {
    const auto& resolution{Settings::values.resolution_info};
    return {
        .up_scale = resolution.up_scale,
        .down_shift = resolution.down_shift,
        .up_factor = std::bit_cast<u32>(resolution.up_factor),
        .down_factor = std::bit_cast<u32>(resolution.down_factor),
        .rescaling = resolution.active ? 1U : 0U,
        .no_loop_safety_checks =
            Settings::values.disable_shader_loop_safety_checks.GetValue() ? 1U : 0U,
    };
}

std::optional<TranslatedShaders> TranslateGraphics(ShaderPools& pools,
                                                   const TranslationDevice& device,
                                                   const GraphicsPipelineCacheKey& key,
                                                   std::span<Shader::Environment* const> envs) {
    size_t env_index{0};
    std::array<Shader::IR::Program, Maxwell::MaxShaderProgram> programs;
    const bool uses_vertex_a{key.unique_hashes[0] != 0};
    const bool uses_vertex_b{key.unique_hashes[1] != 0};

    // Layer passthrough generation for devices without VK_EXT_shader_viewport_index_layer
    Shader::IR::Program* layer_source_program{};

    for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
        const bool is_emulated_stage = layer_source_program != nullptr &&
                                       index == static_cast<u32>(Maxwell::ShaderType::Geometry);
        if (key.unique_hashes[index] == 0 && is_emulated_stage) {
            auto topology = MaxwellToOutputTopology(key.state.topology);
            programs[index] = GenerateGeometryPassthrough(pools.inst, pools.block, device.host_info,
                                                          *layer_source_program, topology);
            continue;
        }
        if (key.unique_hashes[index] == 0) {
            continue;
        }
        Shader::Environment& env{*envs[env_index]};
        ++env_index;

        const u32 cfg_offset{static_cast<u32>(env.StartAddress() + sizeof(Shader::ProgramHeader))};
        Shader::Maxwell::Flow::CFG cfg(env, pools.flow_block, cfg_offset, index == 0);
        if (!uses_vertex_a || index != 1) {
            // Normal path
            programs[index] = TranslateProgram(pools.inst, pools.block, env, cfg, device.host_info);
        } else {
            // VertexB path when VertexA is present.
            auto& program_va{programs[0]};
            auto program_vb{TranslateProgram(pools.inst, pools.block, env, cfg, device.host_info)};
            programs[index] = MergeDualVertexPrograms(program_va, program_vb, env);
        }

        if (device.refuse_broken_patterns &&
            Shader::Optimization::HasBrokenPattern(programs[index])) {
            LOG_WARNING(Render_Vulkan, "0x{:016x}: Skipping shader with known issues",
                        key.unique_hashes[index]);
            return std::nullopt;
        }

        if (Settings::values.dump_guest_shaders) {
            env.Dump(key.Hash(), key.unique_hashes[index]);
        }

        if (programs[index].info.requires_layer_emulation) {
            layer_source_program = &programs[index];
        }
    }

    std::optional<TranslatedShaders> shaders{std::in_place};
    const Shader::IR::Program* previous_stage{};
    Shader::Backend::Bindings binding;
    for (size_t index = uses_vertex_a && uses_vertex_b ? 1 : 0; index < Maxwell::MaxShaderProgram;
         ++index) {
        const bool is_emulated_stage = layer_source_program != nullptr &&
                                       index == static_cast<u32>(Maxwell::ShaderType::Geometry);
        if (key.unique_hashes[index] == 0 && !is_emulated_stage) {
            continue;
        }
        UNIMPLEMENTED_IF(index == 0);

        Shader::IR::Program& program{programs[index]};
        const auto runtime_info{MakeRuntimeInfo(programs, key, program, previous_stage, device)};
        ConvertLegacyToGeneric(program, runtime_info);
        (*shaders)[index - 1].code = EmitSPIRV(device.profile, runtime_info, program, binding);
        previous_stage = &program;
    }
    for (size_t index = 1; index < Maxwell::MaxShaderProgram; ++index) {
        if (!(*shaders)[index - 1].code.empty()) {
            (*shaders)[index - 1].info = std::move(programs[index].info);
        }
    }
    return shaders;
}

TranslatedShaders TranslateCompute(ShaderPools& pools, const TranslationDevice& device,
                                   u64 unique_hash, u64 pipeline_hash, Shader::Environment& env) {
    Shader::Maxwell::Flow::CFG cfg{env, pools.flow_block, env.StartAddress()};

    // Dump it before error.
    if (Settings::values.dump_guest_shaders) {
        env.Dump(pipeline_hash, unique_hash);
    }

    auto program{TranslateProgram(pools.inst, pools.block, env, cfg, device.host_info)};
    if (device.max_shared_memory != 0 && program.shared_memory_size > device.max_shared_memory) {
        LOG_WARNING(Render_Vulkan,
                    "Compute shader {:#016x} requests {}KB shared memory but device max is {}KB - clamping",
                    unique_hash, program.shared_memory_size / 1024, device.max_shared_memory / 1024);
        program.shared_memory_size = device.max_shared_memory;
    }
    TranslatedShaders shaders;
    shaders[0].code = EmitSPIRV(device.profile, program);
    shaders[0].info = std::move(program.info);
    return shaders;
}

u128 HashTranslator(const TranslationDevice& device, std::span<const char> version) {
    TranslationDevice described{device};
    Writer writer;
    Count(writer, version.size(), version.size());
    writer.Bytes(version.data(), version.size());
    Visit(writer, described);
    return Hash(writer.out);
}

u128 HashTranslator(const TranslationDevice& device) {
    return HashTranslator(device, TRANSLATOR_VERSION);
}

TranslationKey MakeTranslationKey(const u128& translator, const TranslationSettings& settings,
                                  std::span<const char> pipeline_key,
                                  std::span<const VideoCommon::FileEnvironment> envs) {
    static_assert(std::has_unique_object_representations_v<TranslationSettings>);
    Writer input;
    input.Bytes(&translator, sizeof(translator));
    input.Bytes(&settings, sizeof(settings));
    Count(input, pipeline_key.size(), pipeline_key.size());
    input.Bytes(pipeline_key.data(), pipeline_key.size());
    Count(input, envs.size(), envs.size());
    for (const auto& env : envs) {
        env.Describe(input.out);
    }
    return {
        .hash = Hash(input.out),
        .input_size = static_cast<u32>(input.out.size()),
    };
}

TranslationKey MakeCodeKey(std::span<const u32> code) {
    return {
        .hash = Hash({reinterpret_cast<const char*>(code.data()), code.size_bytes()}),
        .input_size = static_cast<u32>(code.size_bytes()) | CODE_KEY_FLAG,
    };
}

bool TranslatedStage::operator==(const TranslatedStage& rhs) const {
    const auto describe{[](const TranslatedStage& stage) {
        Writer writer;
        Visit(writer, const_cast<Shader::Info&>(stage.info)); // Writing does not change it
        return std::move(writer.out);
    }};
    return code == rhs.code && describe(*this) == describe(rhs);
}

std::vector<char> EncodeTranslation(const TranslatedShaders& shaders) {
    Writer writer;
    // Writing does not change the shaders
    Visit(writer, const_cast<TranslatedShaders&>(shaders));
    return std::move(writer.out);
}

std::optional<TranslatedShaders> DecodeTranslation(std::span<const char> data,
                                                   const LoadCode& load_code) {
    Reader reader{data, load_code};
    std::optional<TranslatedShaders> shaders{std::in_place};
    Visit(reader, *shaders);
    if (reader.failed || !reader.data.empty() ||
        std::ranges::all_of(*shaders, [](const auto& stage) { return stage.code.empty(); })) {
        return std::nullopt;
    }
    return shaders;
}

} // namespace Vulkan
