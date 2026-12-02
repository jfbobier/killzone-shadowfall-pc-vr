KILLZONE SHADOW FALL VR - test build (flat2vr)
===============================================

What it is
  A VR mode for the Killzone Shadow Fall PC port (lesca-191204/killzone-shadowfall-pc, v0.8.x).
  OpenXR: SteamVR, Oculus/Meta, Virtual Desktop (VDXR) or any OpenXR runtime set as active.
  Test build: tried in an OpenXR simulator only, not on a real headset yet.

Install (nothing of your port is changed)
  1. Unzip. Copy "Play Killzone VR.bat" and the "vr" folder into your port's Launcher folder,
     next to "Killzone Shadow Fall.exe".
  2. Start your headset's OpenXR runtime.
  3. Open "Play Killzone VR.bat": the usual launcher opens; press PLAY.
  Remove: delete "Play Killzone VR.bat" and the "vr" folder.

Settings for this test (launcher)
  - Graphics > Render resolution: Native (1080p). Frame generation: off.
    (Upscalers and frame generation are not made for VR yet.)
  - Motion blur, depth of field and camera shake are turned off by VR whatever the settings say.

In the headset
  - Your head turns and moves the game's camera. The game's own FOV is set to fill the headset's
    view (the FOV setting is overridden).
  - Stereo: both eyes are rendered in the same frame (Vulkan multiview). The first start of a level
    compiles the VR shaders (a longer loading screen, once).
    Other modes: KZSF_VR_STEREO=aer (alternate eyes, each frame for one eye) or mono (flat).
  - Menus, loading screens and movies float on a screen in front of you.
  - Recentre: F10 (keyboard, game window in front). Also automatic after menus and loading.
  - The HUD is drawn on a panel in the middle of the view, 2 m away (KZSF_VR_HUD=0.45 its height,
    KZSF_VR_HUD_DEPTH=2.0 its distance in metres, KZSF_VR_HUD=1 the game's own full-screen HUD).
  - Known: the gun and shots follow the stick/mouse aim, not your head (the crosshair stays in the
    middle of your view); pitch from the stick adds to your head's pitch.

Logs
  user\logs\<date>\game.log (lines starting with "VR:"). Please send it with what you saw.

Options (environment variables, set before starting the .bat)
  KZSF_VR_STEREO=mv|aer|mono   KZSF_VR_IPD=0.063 (metres)   KZSF_VR_HUD / KZSF_VR_HUD_DEPTH   KZSF_VR_FOV=<vertical degrees>
  KZSF_VR_FOV_LOCK=0 (keep the game's FOV)   KZSF_VR_ASPECT=1.0 (rendered width/height)
  KZSF_VR_POSITION=0 (no head translation)   KZSF_VR_HEAD=0 (no head camera: floating screen)

Licences: GPL-2.0 (the port and this mode), Apache-2.0 (OpenXR loader): vr\licenses.
Killzone is a trademark of Sony Interactive Entertainment; not affiliated with Sony or Guerrilla Games.
