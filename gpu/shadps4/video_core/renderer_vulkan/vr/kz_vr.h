// SPDX-License-Identifier: GPL-2.0-or-later
// flat2vr harness: OpenXR output for Killzone Shadow Fall (opt-in with KZSF_VR=1).
// Everything VR lives in renderer_vulkan/vr/; the renderer calls in at a few points marked "VR:". The runtime comes from the
// OpenXR loader (XR_RUNTIME_JSON picks e.g. the simulator). Adapted from our Gravity Rush 2 module (jfbobier/gr2_pc-vr,
// renderer_vulkan/vr/gr2_vr.cpp): the same headset thread, screen ring and eye layers; the camera side is new: the head pose
// is written into the game's own camera (src/free_camera_hook.h visit, gow3gpu_vr_camera), and each displayed frame finds the
// head pose it was rendered with by matching the world camera the rasterizer saw (vk_camera_motion.cpp) against the poses the
// camera hook wrote.
#pragma once

#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::Vr {

/// An OpenXR instance and headset system exist (made by the first call to InstanceExtensions).
bool Active();

/// The Vulkan instance / device extensions the runtime needs. The first call makes the OpenXR instance.
const std::vector<const char*>& InstanceExtensions();
const std::vector<const char*>& DeviceExtensions(VkInstance instance, VkPhysicalDevice physical_device);

/// Device creation: how many queues of the graphics family to create (`used` for the renderer, one more for the headset's
/// own so OpenXR never needs the game's queue lock). Remembers which index the headset gets.
u32 QueueCount(VkPhysicalDevice physical_device, u32 queue_family, u32 used);

/// After the Vulkan device exists: creates the session and starts the headset's frame thread.
void OnDeviceCreated(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device, u32 queue_family);

/// Rasterizer, the pass copying a finished frame to the display buffer: the frame's world camera (CameraMotion: view to
/// world as 3x4 rows, columns right, up, forward, position; projection x and y scales), or null when the frame had none.
void NoteFrameCamera(const float* inv_view, const float* proj);

/// A draw's 640-byte view constants (Killzone's G-buffer layout, vk_camera_motion.h): true when they are the first-person
/// view model's camera (the gun and hands: a near plane of ~0.02 against the world's ~0.4) and VR hides it
/// (KZSF_VR_HIDE_GUN, default on).
bool ViewModelCamera(const float* view);
/// Another constant buffer of a draw (`bytes` long): true when it holds the hidden view model's projection (the gun's
/// emissive and forward passes, which have no 640-byte camera block).
bool ViewModelBuffer(const float* data, u32 bytes);
/// Pixel shaders of the view model's parts that carry no camera block (its emissive lights): hidden with it
/// (KZSF_VR_GUN_PS adds hashes).
bool HiddenShader(u64 ps_hash);

/// Development (KZSF_VR_DEV=1). Pass log: creating C:\temp\f2v\passlog.flag (KZSF_VR_DEV_DIR) writes the next frame's draws
/// to passlog.txt there. Skip list: skip.txt there ("vs <hex>" / "ps <hex>" lines, re-read every second).
bool DevActive();
void PassLogDraw(u64 vs, u64 ps, u32 width, u32 height, u32 format, u32 targets, bool depth, bool hidden);
bool SkipShader(u64 vs, u64 ps);
/// Development: a constant buffer of the draw being bound (the skip list's "dump n" writes draw n's to cb_<n>.txt).
void DevBuffer(u32 stage, u32 slot, const float* data, u32 bytes);

/// The FOV hook's float (src/mouse_hook.h: pi/180 times the FOV scale): the FOV lock steers it so the rendered vertical
/// field of view matches the headset's (KZSF_VR_FOV_LOCK=0: left to the game's setting; KZSF_VR_FOV=<degrees>: that one).
void SetFovCell(float* cell);
/// The frustum hook's aspect factor (src/probe.c install_ultrawide in VR): the headset's aspect / (16/9) once known.
void SetAspectCell(float* cell);

/// Presenter, PrepareFrame, after the post pass wrote `frame` (`layout`), before the flush: copies it into the next image of
/// the headset's ring. SubmitFrame, after the flush: publishes it (the GPU work's timeline tick).
/// `raw`: a byte-for-byte copy (the guest's display buffer: its real byte order may differ from its format's); `layers` 2:
/// the image holds both eyes (multiview, layer 1 = the right eye).
void RecordFrame(vk::CommandBuffer cmd, vk::Image frame, vk::ImageLayout layout, u32 width, u32 height, bool srgb,
                 bool raw = false, u32 layers = 1);
/// Whether the presenter should hand over the guest's display buffer (multiview: both eyes are its layers) instead of the
/// finished window frame.
bool WantsDisplayBuffer();
/// Rasterizer, each graphics draw: the HUD transform (`rows`: 3 rows of (a, b, c, 0), (x, y, 1) -> (X, Y, W); `ui`: push
/// data vr_ui) for the UI phase of a 3D frame (from Killzone's UI vertex shader to the next display pass). False: leave
/// the draw alone.
bool UiTransform(u64 vs_hash, u64 ps_hash, bool depth_test, float* rows, float* ui);
void SubmitFrame(VkSemaphore semaphore, u64 tick);

} // namespace Vulkan::Vr
