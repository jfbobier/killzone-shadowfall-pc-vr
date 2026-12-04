@echo off
rem Killzone Shadow Fall VR (flat2vr): starts this port's launcher with the VR build in vr\bin.
rem Nothing of the port is changed: delete this file and the vr folder to remove VR.
setlocal
cd /d "%~dp0"
if not exist "%~dp0Killzone Shadow Fall.exe" (
  echo Put this file and the vr folder next to "Killzone Shadow Fall.exe" ^(the port's launcher^).
  pause
  exit /b 1
)
set "GOW3_PROBE=%~dp0vr\bin\KillzoneShadowFall.exe"
rem Options: remove "rem" in front of a line to use it.
rem   Field of view wider than the headset reports (1.0 = exactly the headset's; more costs sharpness):
rem set "KZSF_VR_FOV_SCALE=1.15"
rem   HUD panel height (fraction of the view) and distance (metres):
rem set "KZSF_VR_HUD=0.45"
rem set "KZSF_VR_HUD_DEPTH=2.0"
rem   Show the first-person gun and hands (hidden by default in VR):
rem set "KZSF_VR_HIDE_GUN=0"
rem   Aim with the stick / mouse only (no head aim):
rem set "KZSF_VR_AIM=0"
set "KZSF_VR=1"
if not defined KZSF_VR_STEREO set "KZSF_VR_STEREO=mv"
if not defined KZSF_VR_LOG set "KZSF_VR_LOG=1"
start "" "%~dp0Killzone Shadow Fall.exe"
