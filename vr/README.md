# Killzone Shadow Fall VR — a VR mod of the Killzone Shadow Fall PC port

A **mod of the mod**: this fork adds a VR mode to [lesca-191204's Killzone Shadow Fall PC port](https://github.com/lesca-191204/killzone-shadowfall-pc)
(v0.8.1, commit `4ae4791`). Everything that is not VR is the upstream port, unchanged in behaviour; started without VR
the game plays flat as before.

![Both eyes, multiview, HUD panel (OpenXR simulator capture)](docs/vr-stereo.jpg)

> No game files come with this project. You need your own dump of the game (CUSA00190, version 01.81) and a working
> install of the PC port.

**Status: test build (v0.5).** Played on an RTX 5090 with Virtual Desktop at 4K per eye; head aim and the hidden gun
verified in an OpenXR simulator.

## Features

- **OpenXR**, any runtime (SteamVR, Meta Quest Link / Air Link, Virtual Desktop, ...), with its own Vulkan queue.
- **Native stereo**: both eyes every frame (Vulkan multiview); alternate-eye and mono modes for comparison.
- **Your head turns and moves the game's own camera**: the head pose is written into the player view's final camera
  transform, before the game derives its view matrices, so culling, lighting and post effects all follow. Each frame
  shown in the headset is paired with the exact head pose it was rendered with.
- **The headset's field of view** in the game itself: the game's FOV is steered until the rendered vertical FOV matches
  the headset's, and the view frustum is made the headset's shape (rendering and culling), not a 16:9 one.
- **Head aim**: you shoot where you look. The stick / mouse turns you (smooth turn), the head looks up and down; the
  player's own aim is steered toward the view through the game's look input, and the reticle sits in the middle.
- **No first-person gun**: the gun, the hands and their lights are not drawn (they are found by their own camera's
  projection, also inside premultiplied matrices).
- **HUD on a panel** in the middle of the view, 2 m away in stereo; movies and full-screen passes stay as they are.
- Menus, loading screens and movies on a flat screen in front of you.
- **VR-safe settings forced**: no motion blur, depth of field or camera shake; no temporal upscaler, jitter, frame
  generation or reduced scene size (they accumulate frames that now come from other head poses).
- The VR build keeps **its own shader cache**: the player's flat cache is never invalidated by it.

## Install (players)

1. Install the port (v0.8.x) and check that it plays (flat).
2. Download the latest `KZSF-VR-*.zip` from the [releases](https://github.com/jfbobier/killzone-shadowfall-pc-vr/releases)
   and unzip it. Copy `Play Killzone VR.bat` and the `vr` folder into the port's `Launcher` folder, next to
   `Killzone Shadow Fall.exe`.
3. In the launcher, set Graphics > Render resolution to 4K (or 1800p / 1440p) and the resolution method (Advanced) to
   "Classic": the game then renders at that resolution itself (FSR / DLSS are switched off in VR).
4. Start your headset's OpenXR runtime, open `Play Killzone VR.bat`, press PLAY in the usual launcher.

Nothing of the port is changed: the starter points the port's own launcher at the VR executable in `vr\bin`
(`GOW3_PROBE`). Remove VR = delete the starter and the `vr` folder. The first level load compiles the VR shaders once.

Recentre: F10 (keyboard), the headset's own recentre, and automatically after menus and loading screens.

Logs: `user\logs\<date>\game.log`, lines starting with `VR:`.

## Options (environment variables, set before the starter)

| Variable | Default | |
|---|---|---|
| `KZSF_VR` | `1` (starter) | VR on |
| `KZSF_VR_STEREO` | `mv` | `mv` both eyes per frame, `aer` alternate eyes, `mono` |
| `KZSF_VR_IPD` | the runtime's | eye distance, metres |
| `KZSF_VR_SCALE` | `1` | game units per metre |
| `KZSF_VR_FOV_LOCK` / `KZSF_VR_FOV` | on / the headset's | keep the game's FOV (`0`) or render this vertical angle |
| `KZSF_VR_ASPECT` | the headset's | rendered frustum width / height (`0`: the game's 16:9) |
| `KZSF_VR_HUD` / `KZSF_VR_HUD_DEPTH` | `0.45` / `2.0` | HUD panel height (fraction of the view, `1` = the game's) and distance (m) |
| `KZSF_VR_AIM` | on | `0`: no head aim (the stick / mouse aims as in flat play) |
| `KZSF_VR_HIDE_GUN` | on | `0`: show the first-person gun |
| `KZSF_VR_FOV_SCALE` | `1.0` | rendered and shown field of view, times the headset's |
| `KZSF_VR_POSITION` | on | `0`: no head translation |
| `KZSF_VR_HEAD` | on | `0`: no head camera (everything on the floating screen) |
| `KZSF_VR_LOG` | `1` (starter) | periodic telemetry in the log |

Development: `KZSF_VR_FAKE_HEAD=<file>` (head pose from a text file "yaw pitch [x y z]"), `KZSF_VR_UI_LOG=1` (the
shaders of the UI phase), `KZSF_VR_UI_VS=<hex,...>` (the UI vertex shaders), `KZSF_VR_RENDER=WxH` (another main view size
for multiview), `KZSF_VR_GUN_PS=<hex,...>` (more pixel shaders to hide with the gun). `KZSF_VR_DEV=1` turns on the dev
tools in `KZSF_VR_DEV_DIR` (default `C:\temp\f2v`): creating `passlog.flag` writes one frame's draws to `passlog.txt`;
`skip.txt` skips draws by `vs <hex>` / `ps <hex>`, `range <first> <last>`, and `dump <n>` writes draw n's constants.

## Build

As the port ([packaging/windows/README.md](../packaging/windows/README.md)): MSYS2 CLANG64 with the port's packages, plus
the OpenXR SDK:

```bash
pacman -S --needed mingw-w64-clang-x86_64-openxr-sdk
bash build.sh                            # out/gow3-probe.exe
bash vr/package/make_package.sh 0.2      # out/kzvr-pkg/KZSF-VR-0.2.zip
```

`launcher/kzsf.ico` is made from the player's own dump (`packaging/windows/make_kzsf_icon.py`); the build needs it.

## How it works (code map)

- `gpu/shadps4/video_core/renderer_vulkan/vr/kz_vr.{h,cpp}`: OpenXR session, headset thread, eye-image ring, head camera
  (`gow3gpu_vr_camera`, called from the free camera's hook in `src/probe.c`), frame-to-pose matching (the world camera
  the renderer decodes, `vk_camera_motion.cpp`), FOV lock, HUD transform, head aim (`gow3gpu_vr_look` /
  `gow3gpu_vr_look_limits`, from the mouse-look hooks in `src/runtime_pad.c`), view-model hiding (`ViewModelCamera`,
  `ViewModelBuffer`, called from the rasterizer's constant-buffer binding).
- `vr/vr_multiview.{h,cpp}`, `shader_recompiler/backend/spirv/emit_spirv_mv.{h,cpp}`: multiview (two-layer main-view
  images, twin pipelines, per-view clip offset, second compute dispatch for the right eye).
- `src/probe.c`: VR start-up settings, the headset-shaped frustum through the port's ultrawide frustum hook.
- Every change outside `vr/` is marked `VR`.

## Credits

- [lesca-191204/killzone-shadowfall-pc](https://github.com/lesca-191204/killzone-shadowfall-pc): the port this mod is
  built on (its free camera, FOV, frustum, post-effect and camera-decoding hooks made the VR camera possible), and its
  lineage: gow3_pc / SpartanPort, bloodborne_pc, uncharted_pc, iss_pc, the shadPS4 graphics core.
- [pearlxcore/KillzoneShadowFall-PC](https://github.com/pearlxcore/KillzoneShadowFall-PC): camera research the port adopted.
- [jfbobier/gr2_pc-vr](https://github.com/jfbobier/gr2_pc-vr): the headset thread, screen ring and multiview code, ported
  from our Gravity Rush 2 VR mod (its multiview follows the community VR branch of uncharted_pc).
- [jfbobier/flat2vr-harness](https://github.com/jfbobier/flat2vr-harness): the knowledge base and test harness used to
  build and verify it; [OpenXR-Simulator](https://github.com/elliotttate/OpenXR-Simulator) for headset-free testing.

Licence: GPL-2.0, as the port. Killzone is a trademark of Sony Interactive Entertainment; this project is not affiliated
with or endorsed by Sony or Guerrilla Games.
