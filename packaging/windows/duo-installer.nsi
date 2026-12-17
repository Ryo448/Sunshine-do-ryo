Name "Sunshine for Duo"
OutFile "build\Sunshine-Duo-Windows-AMD64-installer.exe"
Icon "sunshine.ico"
RequestExecutionLevel admin
Unicode true
SetCompressor /SOLID lzma
ShowInstDetails show

Page license
LicenseText "This installer updates Sunshine in your existing Duo installation. Duo sessions can be interrupted during the update."
LicenseData "LICENSE"
Page instfiles

Section "Update Sunshine for Duo"
  InitPluginsDir
  SetOutPath "$PLUGINSDIR"
  File "packaging\windows\update-duo-sunshine.ps1"
  File "build\sunshine.exe"
  File "build\sunshine_webrtc_mic.dll"
  SetOutPath "$PLUGINSDIR\web"
  File /r "build\assets\web\*"
  SetOutPath "$PLUGINSDIR"

  nsExec::ExecToLog '"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "$PLUGINSDIR\update-duo-sunshine.ps1"'
  Pop $0
  StrCmp $0 "0" done
  SetErrorLevel 1
  Abort "Sunshine for Duo could not be updated. Open the installation details for the error."
done:
SectionEnd
