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

Settings (launcher) - for a sharp image
  - Graphics > Render resolution: 4K (or 1800p / 1440p on a slower GPU), and under Advanced the
    resolution method "Classic" (the port's own resolution patch: the game itself renders at that
    resolution). Without "Classic", VR plays at 1080p: each eye gets 1080 lines for the whole
    headset view, visibly soft. For flat play you can switch back to FSR / DLSS afterwards.
  - The other methods (FSR, DLSS, quality modes) and frame generation are switched off in VR:
    they mix frames over time, which smears when your head moves. VR then falls back to 1080p.
  - Known with "Classic" above 1080p (the port's own note): some lighting flicker or a shadow
    band may show.
  - Motion blur, depth of field and camera shake are turned off by VR whatever the settings say.

In the headset
  - Your head turns and moves the game's camera. The game's own FOV is set to fill the headset's
    view (the FOV setting is overridden). Wider: KZSF_VR_FOV_SCALE in "Play Killzone VR.bat".
    Check your runtime's own field-of-view setting too (Virtual Desktop: Streaming settings):
    the game renders what the runtime says the headset shows.
  - Stereo: both eyes are rendered in the same frame (Vulkan multiview). The first start of a level
    compiles the VR shaders (a longer loading screen, once).
    Other modes: KZSF_VR_STEREO=aer (alternate eyes, each frame for one eye) or mono (flat).
  - Menus, loading screens and movies float on a screen in front of you.
  - Head aim: you shoot where you look. The stick / mouse turns you left and right (smooth turn);
    looking up and down is the head's. The reticle is in the middle of the view.
    KZSF_VR_AIM=0: the stick / mouse aims as in flat play (the head only looks around).
  - The first-person gun, hands and their lights are not drawn (KZSF_VR_HIDE_GUN=0 brings them back).
  - Frame rate: the game renders uncapped (an RTX 5090 reached ~120 FPS at 1080p in VR); 4K costs
    a lot more. Set your runtime to a refresh rate the game can reach (Virtual Desktop: 90/100/120 Hz).
  - Recentre: F10 (keyboard, game window in front). Also automatic after menus and loading.
  - The HUD is drawn on a panel in the middle of the view, 2 m away (KZSF_VR_HUD=0.45 its height,
    KZSF_VR_HUD_DEPTH=2.0 its distance in metres, KZSF_VR_HUD=1 the game's own full-screen HUD).
  - Known: while the game steers the camera itself (scripted moments) head aim lets go and picks up
    again where you look; radial menus that use the right stick may not respond while head aim is on.

Logs
  user\logs\<date>\game.log (lines starting with "VR:"). Please send it with what you saw.

Options (environment variables, set before starting the .bat)
  KZSF_VR_STEREO=mv|aer|mono   KZSF_VR_IPD=0.063 (metres)   KZSF_VR_HUD / KZSF_VR_HUD_DEPTH   KZSF_VR_FOV=<vertical degrees>
  KZSF_VR_FOV_SCALE=1.15 (wider than the headset reports)   KZSF_VR_FOV_LOCK=0 (keep the game's FOV)   KZSF_VR_ASPECT=1.0 (rendered width/height)
  KZSF_VR_AIM=0 (no head aim)   KZSF_VR_HIDE_GUN=0 (show the gun)   KZSF_VR_POSITION=0 (no head translation)   KZSF_VR_HEAD=0 (no head camera: floating screen)

Licences: GPL-2.0 (the port and this mode), Apache-2.0 (OpenXR loader): vr\licenses.
Killzone is a trademark of Sony Interactive Entertainment; not affiliated with Sony or Guerrilla Games.
