; Extra NSIS steps (included automatically by electron-builder).

; Installed for all users (administrator): the PairDesk service too, so that
; administrator windows and the secure desktop (UAC prompts, lock screen) can
; be controlled remotely (native/service). Also on updates: it is replaced by
; the new version. Installed for the current user only, it is offered in the
; settings instead.
!macro customInstall
  ${if} $installMode == "all"
    nsExec::ExecToLog '"$INSTDIR\resources\service\PairDeskService.exe" --install --client "$INSTDIR\PairDesk.exe"'
    Pop $0
  ${endIf}
!macroend

!macro customUnInstall
  ; Remove the "start with Windows" entry, except during an update
  ; (updates run the previous uninstaller with the --updated flag).
  ${ifNot} ${isUpdated}
    DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "com.azukkia.pairdesk"
    ; The "PairDesk Camera" webcam registered for this user (src/main/camera/registration.js).
    DeleteRegKey HKCU "Software\Classes\CLSID\{860BB310-5D01-11D0-BD3B-00A0C911CE86}\Instance\{DC55A64C-A76A-40C0-8494-4D5E79100E45}"
    DeleteRegKey HKCU "Software\Classes\CLSID\{DC55A64C-A76A-40C0-8494-4D5E79100E45}"
    RMDir /r "$LOCALAPPDATA\PairDesk\camera"
    ${if} $installMode == "all"
      nsExec::ExecToLog '"$PROGRAMFILES64\PairDesk Service\PairDeskService.exe" --uninstall'
      Pop $0
    ${endIf}
  ${endIf}
!macroend
