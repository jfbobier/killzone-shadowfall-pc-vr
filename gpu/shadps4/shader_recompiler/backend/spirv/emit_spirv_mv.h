// SPDX-License-Identifier: GPL-2.0-or-later
// VR (flat2vr): native stereo with Vulkan multiview (KZSF_VR_STEREO=mv), shader side. The picture of both eyes is drawn
// in one pass (view mask 0b11): main-view images are 2D arrays with the eye as layer, the vertex shaders of the
// multiview twin pipelines add the eye's clip offset (push data vr_delta[view]), the compute passes that write a
// two-layer image run once per eye (push data vr_eye). See video_core/renderer_vulkan/vr/vr_multiview.h.
#pragma once

#include "shader_recompiler/backend/spirv/spirv_emit_context.h"

namespace Shader::Backend::SPIRV::Mv {

/// KZSF_VR_STEREO=mv: the shaders are translated for multiview (fixed for the session; it is part of the cache name).
bool MultiviewShaders();

/// A guest 2D view of this type is declared as a 2D array in the shaders (the eye is the layer).
bool ArrayedImage(AmdGpu::ImageType view_type);

/// Context creation: the view index input (graphics stages).
void Define(EmitContext& ctx);

/// `coords` of a sample, fetch or storage access of an array-declared 2D image, with the eye's layer appended
/// (float layer for sampling, integer for fetches, clamped to the image's layers).
Id Coords(EmitContext& ctx, const EmitContext::TextureDefinition& texture, Id image, Id coords, bool integer);

/// End of the hardware vertex shader: the eye's clip offset in the multiview twin (specialisation constant 200).
void EyeShift(EmitContext& ctx);

} // namespace Shader::Backend::SPIRV::Mv
