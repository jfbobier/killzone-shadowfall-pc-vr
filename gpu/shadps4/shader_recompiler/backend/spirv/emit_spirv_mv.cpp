// SPDX-License-Identifier: GPL-2.0-or-later
// VR (flat2vr): see emit_spirv_mv.h.

#include <cstdlib>
#include <cstring>

#include "shader_recompiler/backend/spirv/emit_spirv_mv.h"

namespace Shader::Backend::SPIRV::Mv {

bool MultiviewShaders() {
    static const bool on = [] {
        const char* vr = std::getenv("KZSF_VR");
        const char* v = std::getenv("KZSF_VR_STEREO");
        return vr && vr[0] == '1' && v && std::strcmp(v, "mv") == 0;
    }();
    return on;
}

bool ArrayedImage(AmdGpu::ImageType view_type) {
    return MultiviewShaders() && view_type == AmdGpu::ImageType::Color2D;
}

void Define(EmitContext& ctx) {
    if (!MultiviewShaders() || ctx.sw_stage == SwStage::Compute) {
        return;
    }
    ctx.AddExtension("SPV_KHR_multiview");
    ctx.AddCapability(spv::Capability::MultiView);
    ctx.vr_view_index = ctx.DefineVariable(ctx.U32[1], spv::BuiltIn::ViewIndex, spv::StorageClass::Input);
    if (ctx.sw_stage == SwStage::Fragment) {
        ctx.Decorate(ctx.vr_view_index, spv::Decoration::Flat);
    }
    ctx.Name(ctx.vr_view_index, "vr_view_index");
}

namespace {

// The eye this invocation draws: the view index in graphics stages, push data vr_eye in compute.
Id Layer(EmitContext& ctx) {
    if (ctx.sw_stage == SwStage::Compute) {
        const Id pointer = ctx.TypePointer(spv::StorageClass::PushConstant, ctx.U32[1]);
        return ctx.OpLoad(ctx.U32[1],
                          ctx.OpAccessChain(pointer, ctx.push_data_block, ctx.ConstU32(PushData::VrEyeIndex)));
    }
    return ctx.OpLoad(ctx.U32[1], ctx.vr_view_index);
}

// Specialisation constant 200: the pipeline is the multiview twin (the plain pipelines keep their positions).
Id MultiviewSpec(EmitContext& ctx) {
    if (!Sirit::ValidId(ctx.vr_multiview)) {
        ctx.vr_multiview = ctx.SpecConstantFalse(ctx.U1[1]);
        ctx.Decorate(ctx.vr_multiview, spv::Decoration::SpecId, 200U);
        ctx.Name(ctx.vr_multiview, "vr_multiview");
    }
    return ctx.vr_multiview;
}

} // namespace

Id Coords(EmitContext& ctx, const EmitContext::TextureDefinition& texture, Id image, Id coords, bool integer) {
    if (!texture.vr_array) {
        return coords;
    }
    Id layer = Layer(ctx);
    if (!integer) {
        return ctx.OpCompositeConstruct(ctx.F32[3], ctx.OpCompositeExtract(ctx.F32[1], coords, 0),
                                        ctx.OpCompositeExtract(ctx.F32[1], coords, 1),
                                        ctx.OpConvertUToF(ctx.F32[1], layer));
    }
    // Fetches and storage access out of the layers are undefined: one-layer images give layer 0.
    if (!Sirit::ValidId(image)) {
        image = ctx.OpLoad(texture.image_type, texture.id);
    }
    const Id size = texture.is_storage ? ctx.OpImageQuerySize(ctx.U32[3], image)
                                       : ctx.OpImageQuerySizeLod(ctx.U32[3], image, ctx.u32_zero_value);
    const Id last = ctx.OpISub(ctx.U32[1], ctx.OpCompositeExtract(ctx.U32[1], size, 2), ctx.ConstU32(1U));
    layer = ctx.OpUMin(ctx.U32[1], layer, last);
    return ctx.OpCompositeConstruct(ctx.U32[3], ctx.OpCompositeExtract(ctx.U32[1], coords, 0),
                                    ctx.OpCompositeExtract(ctx.U32[1], coords, 1), layer);
}

void EyeShift(EmitContext& ctx) {
    if (!MultiviewShaders() || ctx.hw_stage != HwStage::Vertex ||
        (ctx.sw_stage != SwStage::Vertex && ctx.sw_stage != SwStage::TessellationEval) ||
        ctx.runtime_info.hw.vs.clip_disable || !Sirit::ValidId(ctx.output_position)) {
        return;
    }
    const Id f32{ctx.F32[1]};
    const Id vec4{ctx.F32[4]};
    const Id vec4_pointer{ctx.TypePointer(spv::StorageClass::PushConstant, vec4)};
    // The view's clip offset: push data vr_delta0 / vr_delta1 (a vec4 each).
    const Id view = ctx.OpLoad(ctx.U32[1], ctx.vr_view_index);
    const Id d0 = ctx.OpLoad(vec4, ctx.OpAccessChain(vec4_pointer, ctx.push_data_block,
                                                     ctx.ConstU32(PushData::VrDeltaIndex)));
    const Id d1 = ctx.OpLoad(vec4, ctx.OpAccessChain(vec4_pointer, ctx.push_data_block,
                                                     ctx.ConstU32(PushData::VrDeltaIndex + 1)));
    const Id delta = ctx.OpSelect(vec4, ctx.OpIEqual(ctx.U1[1], view, ctx.u32_zero_value), d0, d1);
    // Perspective vertices only (w != 1: full-screen and UI passes draw at w = 1), in the multiview twin.
    const Id position{ctx.OpLoad(vec4, ctx.output_position)};
    const Id w{ctx.OpCompositeExtract(f32, position, 3u)};
    const Id apply = ctx.OpLogicalAnd(ctx.U1[1], MultiviewSpec(ctx),
                                      ctx.OpFOrdNotEqual(ctx.U1[1], w, ctx.Constant(f32, 1.0f)));
    const Id moved = ctx.OpFAdd(vec4, position, delta);
    const Id apply4 = ctx.OpCompositeConstruct(ctx.U1[4], apply, apply, apply, apply);
    ctx.OpStore(ctx.output_position, ctx.OpSelect(vec4, apply4, moved, position));
}

} // namespace Shader::Backend::SPIRV::Mv
