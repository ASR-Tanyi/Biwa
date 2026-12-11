# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# yuzu's shader recompiler (UPSTREAM.md): Maxwell code to SPIR-V. Built as yuzu built it (C++20
# features, exceptions), with its warnings off: it is not Biwa's code, so Biwa's warnings and
# -Werror do not apply. biwa/ holds Biwa's stand-ins for the yuzu headers it does not take.
add_library(biwa_yuzu_shader STATIC
    src/shader_recompiler/backend/spirv/emit_spirv.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_atomic.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_barriers.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_bitwise_conversion.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_composite.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_context_get_set.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_control_flow.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_convert.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_floating_point.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_image.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_image_atomic.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_integer.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_logical.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_memory.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_select.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_shared_memory.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_special.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_undefined.cpp
    src/shader_recompiler/backend/spirv/emit_spirv_warp.cpp
    src/shader_recompiler/backend/spirv/spirv_emit_context.cpp
    src/shader_recompiler/frontend/ir/attribute.cpp
    src/shader_recompiler/frontend/ir/basic_block.cpp
    src/shader_recompiler/frontend/ir/condition.cpp
    src/shader_recompiler/frontend/ir/flow_test.cpp
    src/shader_recompiler/frontend/ir/ir_emitter.cpp
    src/shader_recompiler/frontend/ir/microinstruction.cpp
    src/shader_recompiler/frontend/ir/opcodes.cpp
    src/shader_recompiler/frontend/ir/patch.cpp
    src/shader_recompiler/frontend/ir/post_order.cpp
    src/shader_recompiler/frontend/ir/program.cpp
    src/shader_recompiler/frontend/ir/type.cpp
    src/shader_recompiler/frontend/ir/value.cpp
    src/shader_recompiler/frontend/maxwell/control_flow.cpp
    src/shader_recompiler/frontend/maxwell/decode.cpp
    src/shader_recompiler/frontend/maxwell/indirect_branch_table_track.cpp
    src/shader_recompiler/frontend/maxwell/opcodes.cpp
    src/shader_recompiler/frontend/maxwell/structured_control_flow.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/atomic_operations_global_memory.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/atomic_operations_shared_memory.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/attribute_memory_to_physical.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/barrier_operations.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/bitfield_extract.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/bitfield_insert.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/branch_indirect.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/common_funcs.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/condition_code_set.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/double_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/double_compare_and_set.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/double_fused_multiply_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/double_min_max.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/double_multiply.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/double_set_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/exit_program.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/find_leading_one.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_compare.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_compare_and_set.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_conversion_floating_point.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_conversion_integer.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_fused_multiply_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_min_max.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_multi_function.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_multiply.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_range_reduction.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_set_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/floating_point_swizzled_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_fused_multiply_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_helper.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_multiply.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_set.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/half_floating_point_set_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/impl.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_add_three_input.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_compare.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_compare_and_set.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_floating_point_conversion.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_funnel_shift.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_minimum_maximum.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_popcount.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_scaled_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_set_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_shift_left.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_shift_right.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_short_multiply_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/integer_to_integer_conversion.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/internal_stage_buffer_entry_read.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/load_constant.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/load_effective_address.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/load_store_attribute.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/load_store_local_shared.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/load_store_memory.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/logic_operation.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/logic_operation_three_input.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/move_predicate_to_register.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/move_register.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/move_register_to_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/move_special_register.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/not_implemented.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/output_geometry.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/pixel_load.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/predicate_set_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/predicate_set_register.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/select_source_with_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/surface_atomic_operations.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/surface_load_store.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_fetch.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_fetch_swizzled.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_gather.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_gather_swizzled.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_gradient.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_load.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_load_swizzled.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_mipmap_level.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/texture_query.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/video_helper.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/video_minimum_maximum.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/video_multiply_add.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/video_set_predicate.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/vote.cpp
    src/shader_recompiler/frontend/maxwell/translate/impl/warp_shuffle.cpp
    src/shader_recompiler/frontend/maxwell/translate/translate.cpp
    src/shader_recompiler/frontend/maxwell/translate_program.cpp
    src/shader_recompiler/ir_opt/collect_shader_info_pass.cpp
    src/shader_recompiler/ir_opt/conditional_barrier_pass.cpp
    src/shader_recompiler/ir_opt/constant_propagation_pass.cpp
    src/shader_recompiler/ir_opt/dead_code_elimination_pass.cpp
    src/shader_recompiler/ir_opt/dual_vertex_pass.cpp
    src/shader_recompiler/ir_opt/global_memory_to_storage_buffer_pass.cpp
    src/shader_recompiler/ir_opt/identity_removal_pass.cpp
    src/shader_recompiler/ir_opt/layer_pass.cpp
    src/shader_recompiler/ir_opt/lower_fp16_to_fp32.cpp
    src/shader_recompiler/ir_opt/lower_fp64_to_fp32.cpp
    src/shader_recompiler/ir_opt/lower_int64_to_int32.cpp
    src/shader_recompiler/ir_opt/position_pass.cpp
    src/shader_recompiler/ir_opt/rescaling_pass.cpp
    src/shader_recompiler/ir_opt/ssa_rewrite_pass.cpp
    src/shader_recompiler/ir_opt/texture_pass.cpp
    src/shader_recompiler/ir_opt/vendor_workaround_pass.cpp
    src/shader_recompiler/ir_opt/verification_pass.cpp
    biwa/log.cpp)
target_include_directories(biwa_yuzu_shader SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/biwa ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(biwa_yuzu_shader PUBLIC fmt::fmt Boost::container Boost::intrusive biwa_sirit)
target_compile_options(biwa_yuzu_shader PRIVATE -w -fbracket-depth=1024)

# yuzu's ASTC decoder (UPSTREAM.md): blocks to RGBA8, for textures in ASTC formats on devices that
# do not sample them.
add_library(biwa_yuzu_astc STATIC src/video_core/textures/astc.cpp)
target_include_directories(biwa_yuzu_astc SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/biwa ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(biwa_yuzu_astc PRIVATE Boost::container)
target_compile_options(biwa_yuzu_astc PRIVATE -w)
