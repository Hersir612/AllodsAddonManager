; Allods Addon Manager — Windows installer (NSIS / MUI2).
;
; PER-USER, no admin (PrivilegesRequired=lowest), installing into
; %LOCALAPPDATA%\Programs\AllodsAddonManager. This mirrors Telegram Desktop's
; Inno Setup script ({userappdata}, PrivilegesRequired=lowest) and is what makes
; the in-app self-updater work without UAC: the non-elevated helper can swap
; files in a user-writable install dir.
;
; No conflict with the self-updater: NSIS copies files and exits — it does not
; run afterwards, has no repair/verify pass (unlike MSI), so files the updater
; later swaps are never reverted. The uninstaller removes the WHOLE dir
; (RMDir /r), so files added by an update are cleaned up too. The updater keeps
; the Add/Remove-Programs DisplayVersion fresh after it applies an update.
;
; Build (from the repo root, after windeploy-cross.sh):
;   makensis -DVERSION=x.y.z -DBUNDLE=dist/windows \
;            -DOUTFILE=dist/allods-addon-manager-x.y.z-setup.exe \
;            installer/allods-addon-manager.nsi

Unicode true
SetCompressor /SOLID lzma

!include "MUI2.nsh"

!ifndef VERSION
  !define VERSION "0.0.0"
!endif
!ifndef BUNDLE
  !define BUNDLE "dist/windows"
!endif
!ifndef OUTFILE
  !define OUTFILE "dist/allods-addon-manager-${VERSION}-setup.exe"
!endif
!ifndef ICON
  !define ICON "resources/windows/allods-addon-manager.ico"
!endif

!define APP_NAME    "Allods Addon Manager"
!define APP_EXE     "allods-addon-manager.exe"
!define PUBLISHER   "ltr"
!define ARP_KEY     "Software\Microsoft\Windows\CurrentVersion\Uninstall\AllodsAddonManager"

Name "${APP_NAME}"
OutFile "${OUTFILE}"
RequestExecutionLevel user                     ; per-user, never prompts for admin
InstallDir "$LOCALAPPDATA\Programs\AllodsAddonManager"
InstallDirRegKey HKCU "${ARP_KEY}" "InstallLocation"
ShowInstDetails show
ShowUninstDetails show
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${APP_NAME}"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "CompanyName" "${PUBLISHER}"
VIAddVersionKey "LegalCopyright" "© ${PUBLISHER}"
VIAddVersionKey "FileDescription" "${APP_NAME} Setup"

!define MUI_ICON "${ICON}"
!define MUI_UNICON "${ICON}"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_EXE}"
!define MUI_FINISHPAGE_RUN_TEXT "Launch ${APP_NAME}"

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "Russian"

Section "Install"
  SetOutPath "$INSTDIR"
  ; The whole deployed bundle: the app exe, aam-updater.exe, Qt DLLs + plugins.
  ; Forward slashes so an absolute Linux path from make-installer.sh globs cleanly.
  File /r "${BUNDLE}/*"

  ; Start Menu + Desktop shortcuts.
  CreateDirectory "$SMPROGRAMS\${APP_NAME}"
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0
  CreateShortcut "$SMPROGRAMS\${APP_NAME}\Uninstall ${APP_NAME}.lnk" "$INSTDIR\uninstall.exe"
  CreateShortcut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\${APP_EXE}" 0

  WriteUninstaller "$INSTDIR\uninstall.exe"

  ; Add/Remove Programs entry (per-user hive). DisplayVersion is kept current by
  ; the self-updater after it applies an update.
  WriteRegStr   HKCU "${ARP_KEY}" "DisplayName"     "${APP_NAME}"
  WriteRegStr   HKCU "${ARP_KEY}" "DisplayVersion"  "${VERSION}"
  WriteRegStr   HKCU "${ARP_KEY}" "Publisher"       "${PUBLISHER}"
  WriteRegStr   HKCU "${ARP_KEY}" "DisplayIcon"     "$INSTDIR\${APP_EXE}"
  WriteRegStr   HKCU "${ARP_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr   HKCU "${ARP_KEY}" "UninstallString" "$\"$INSTDIR\uninstall.exe$\""
  WriteRegStr   HKCU "${ARP_KEY}" "QuietUninstallString" "$\"$INSTDIR\uninstall.exe$\" /S"
  WriteRegDWORD HKCU "${ARP_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${ARP_KEY}" "NoRepair" 1
SectionEnd

Section "Uninstall"
  ; Remove the whole install tree so files added by self-update are cleaned up
  ; too (we don't track an install-time manifest).
  Delete "$DESKTOP\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\${APP_NAME}.lnk"
  Delete "$SMPROGRAMS\${APP_NAME}\Uninstall ${APP_NAME}.lnk"
  RMDir  "$SMPROGRAMS\${APP_NAME}"

  RMDir /r "$INSTDIR"

  DeleteRegKey HKCU "${ARP_KEY}"
  ; User data (addons.db, staged updates) lives under %APPDATA% and is left in
  ; place intentionally, like Telegram's installer leaves its data dir.
SectionEnd
