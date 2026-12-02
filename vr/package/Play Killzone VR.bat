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
set "KZSF_VR=1"
if not defined KZSF_VR_STEREO set "KZSF_VR_STEREO=mv"
if not defined KZSF_VR_LOG set "KZSF_VR_LOG=1"
start "" "%~dp0Killzone Shadow Fall.exe"
