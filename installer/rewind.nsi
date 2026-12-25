Unicode true
RequestExecutionLevel user
AllowRootDirInstall true
ManifestDPIAwareness PerMonitorV2
ManifestSupportedOS all
ManifestLongPathAware true
CRCCheck force
SetCompressor /SOLID lzma

!include "LogicLib.nsh"
!include "x64.nsh"
!include "FileFunc.nsh"
!include "TextFunc.nsh"
!include "${CLEANUP}"

Name "${PRODUCT}"
OutFile "${OUTPUT}"
InstallDir "$LOCALAPPDATA\Programs\${PRODUCT}"
Icon "${ICON}"
UninstallIcon "${ICON}"
!define REGKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${PRODUCT}"

LoadLanguageFile "${NSISDIR}\Contrib\Language files\English.nlf"
LoadLanguageFile "${NSISDIR}\Contrib\Language files\Russian.nlf"
LangString SetupCaption ${LANG_ENGLISH} "${PRODUCT} — Setup"
LangString SetupCaption ${LANG_RUSSIAN} "${PRODUCT} — установка"
LangString RemoveCaption ${LANG_ENGLISH} "${PRODUCT} — Uninstall"
LangString RemoveCaption ${LANG_RUSSIAN} "${PRODUCT} — удаление"
LangString NeedX64 ${LANG_ENGLISH} "Rewind requires 64-bit Windows."
LangString NeedX64 ${LANG_RUSSIAN} "Для Rewind нужна Windows x64."
LangString UiFailed ${LANG_ENGLISH} "Could not open Rewind Setup."
LangString UiFailed ${LANG_RUSSIAN} "Не удалось открыть окно установки Rewind."
LangString LockFailed ${LANG_ENGLISH} "Setup is already running or could not lock the folder."
LangString LockFailed ${LANG_RUSSIAN} "Установщик уже запущен или не смог заблокировать каталог."
LangString InvalidPaths ${LANG_ENGLISH} "Choose three different folders on local drives."
LangString InvalidPaths ${LANG_RUSSIAN} "Укажите три разные папки на локальных дисках."
LangString Occupied ${LANG_ENGLISH} "Rewind is already installed or the folder is in use. Uninstall the previous copy in Windows Settings before installing again."
LangString Occupied ${LANG_RUSSIAN} "Rewind уже установлен или папка занята. Перед повторной установкой удалите предыдущую копию через настройки Windows."
LangString InstallFailed ${LANG_ENGLISH} "Could not install Rewind. Check folder permissions and free space."
LangString InstallFailed ${LANG_RUSSIAN} "Не удалось установить Rewind. Проверьте доступ к папке и свободное место."
LangString UninstallPathFailed ${LANG_ENGLISH} "The folder does not match the registered Rewind installation."
LangString UninstallPathFailed ${LANG_RUSSIAN} "Папка не соответствует зарегистрированной установке Rewind."
LangString UninstallFailed ${LANG_ENGLISH} "Close Rewind and try uninstalling again."
LangString UninstallFailed ${LANG_RUSSIAN} "Закройте Rewind и повторите удаление."
LangString CloseRunningPrompt ${LANG_ENGLISH} "Rewind is currently running. Close Rewind automatically and continue?"
LangString CloseRunningPrompt ${LANG_RUSSIAN} "Rewind сейчас запущен. Закрыть Rewind автоматически и продолжить?"
LangString CloseRunningFailed ${LANG_ENGLISH} "Could not close Rewind automatically. Close Rewind manually and try again."
LangString CloseRunningFailed ${LANG_RUSSIAN} "Не удалось автоматически закрыть Rewind. Закройте Rewind вручную и повторите попытку."
Caption "$(SetupCaption)"
UninstallCaption "$(RemoveCaption)"
VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=${LANG_ENGLISH} "ProductName" "${PRODUCT}"
VIAddVersionKey /LANG=${LANG_ENGLISH} "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=${LANG_ENGLISH} "FileVersion" "${VERSION}.0"
VIAddVersionKey /LANG=${LANG_ENGLISH} "FileDescription" "Rewind Setup"
VIAddVersionKey /LANG=${LANG_ENGLISH} "CompanyName" "Rewind contributors"
VIAddVersionKey /LANG=${LANG_ENGLISH} "LegalCopyright" "Rewind contributors"
VIAddVersionKey /LANG=${LANG_RUSSIAN} "ProductName" "${PRODUCT}"
VIAddVersionKey /LANG=${LANG_RUSSIAN} "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=${LANG_RUSSIAN} "FileVersion" "${VERSION}.0"
VIAddVersionKey /LANG=${LANG_RUSSIAN} "FileDescription" "Установщик Rewind"
VIAddVersionKey /LANG=${LANG_RUSSIAN} "CompanyName" "Rewind contributors"
VIAddVersionKey /LANG=${LANG_RUSSIAN} "LegalCopyright" "Rewind contributors"

Var AutoStart
Var DataDirectory
Var ReplaysDirectory
Var SetupLanguage
Var IsUpgrade

UninstPage uninstConfirm
UninstPage instfiles

!macro DefineStopRunning un
Function ${un}IsFileLocked
  Exch $0
  Push $1
  Push $2
  IfFileExists "$0" 0 notLocked_${un}
  ; GENERIC_WRITE (0x40000000) | DELETE (0x00010000) = 0x40010000
  ; dwShareMode = 0, OPEN_EXISTING = 3, FILE_ATTRIBUTE_NORMAL = 0x80
  System::Call 'kernel32::CreateFileW(w r0, i 0x40010000, i 0, p 0, i 3, i 0x80, p 0) p .r1 ?e'
  Pop $2
  ${If} $1 == -1
  ${OrIf} $1 == 0
    ${If} $2 == 2
    ${OrIf} $2 == 3
      StrCpy $0 0
    ${Else}
      StrCpy $0 1
    ${EndIf}
  ${Else}
    System::Call 'kernel32::CloseHandle(p r1)'
    StrCpy $0 0
  ${EndIf}
  Goto done_${un}
  notLocked_${un}:
    StrCpy $0 0
  done_${un}:
  Pop $2
  Pop $1
  Exch $0
FunctionEnd

Function ${un}IsRewindLocked
  Push $0
  Push "$INSTDIR\Rewind.exe"
  Call ${un}IsFileLocked
  Pop $0
  ${If} $0 == 0
    Push "$INSTDIR\capture\Rewind.CaptureWorker.exe"
    Call ${un}IsFileLocked
    Pop $0
  ${EndIf}
  Exch $0
FunctionEnd

Function ${un}EnsureRewindStopped
  Push $0
  Push $1
  Push $2
  Call ${un}IsRewindLocked
  Pop $0
  ${If} $0 == 0
    Goto stopped_${un}
  ${EndIf}

  IfSilent closeNow_${un}
  MessageBox MB_YESNO|MB_ICONQUESTION "$(CloseRunningPrompt)" IDYES closeNow_${un}
  SetErrorLevel 1
  Quit

  closeNow_${un}:
  System::Call 'kernel32::SetEnvironmentVariableW(w "REWIND_STOP_DIR", w "$INSTDIR")'
  StrCpy $2 "$SYSDIR\WindowsPowerShell\v1.0\powershell.exe"
  IfFileExists "$WINDIR\Sysnative\WindowsPowerShell\v1.0\powershell.exe" 0 +2
    StrCpy $2 "$WINDIR\Sysnative\WindowsPowerShell\v1.0\powershell.exe"
  nsExec::Exec '"$2" -NoProfile -NonInteractive -WindowStyle Hidden -Command "$$d=[IO.Path]::GetFullPath($$env:REWIND_STOP_DIR).TrimEnd([char]92);$$t=@((Join-Path $$d Rewind.exe),(Join-Path $$d capture\Rewind.CaptureWorker.exe));$$ps=@(Get-Process -Name Rewind,Rewind.CaptureWorker -EA 0|?{$$_.Path -and ($$t -contains [IO.Path]::GetFullPath($$_.Path))});foreach($$p in $$ps){try{[void]$$p.CloseMainWindow()}catch{};& taskkill.exe /PID $$p.Id /T 2>$$null|Out-Null};if($$ps.Count -gt 0){$$end=[DateTime]::UtcNow.AddSeconds(3);while([DateTime]::UtcNow -lt $$end -and ($$ps|?{-not $$_.HasExited})){sleep -m 100};foreach($$p in $$ps){if(-not $$p.HasExited){Stop-Process -Id $$p.Id -Force -EA 0}}}"'
  Pop $1
  System::Call 'kernel32::SetEnvironmentVariableW(w "REWIND_STOP_DIR", p 0)'

  StrCpy $1 0
  ${DoWhile} $1 < 10
    Call ${un}IsRewindLocked
    Pop $0
    ${If} $0 == 0
      Goto stopped_${un}
    ${EndIf}
    Sleep 250
    IntOp $1 $1 + 1
  ${Loop}

  MessageBox MB_ICONSTOP "$(CloseRunningFailed)" /SD IDOK
  SetErrorLevel 2
  Quit

  stopped_${un}:
  Pop $2
  Pop $1
  Pop $0
FunctionEnd
!macroend

!insertmacro DefineStopRunning ""
!insertmacro DefineStopRunning "un."

Function .onInit
  SetRegView 64
  StrCpy $DataDirectory "$LOCALAPPDATA\Rewind\Data"
  StrCpy $ReplaysDirectory "$VIDEOS\Rewind"
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} "$0" "/DATA=" $1
  ${IfNot} ${Errors}
    StrCpy $DataDirectory "$1"
  ${EndIf}
  ClearErrors
  ${GetOptions} "$0" "/REPLAYS=" $1
  ${IfNot} ${Errors}
    StrCpy $ReplaysDirectory "$1"
  ${EndIf}
  ClearErrors
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "$(NeedX64)" /SD IDOK
    SetErrorLevel 1
    Quit
  ${EndIf}
  IfSilent backend

  ; Prevent opening two interactive setup wizards or starting UI during a silent install.
  System::Call 'kernel32::OpenMutexW(i 0x00100000, i 0, w "Local\${PRODUCT}.Setup") p .r0'
  ${If} $0 != 0
    System::Call 'kernel32::CloseHandle(p r0)'
    MessageBox MB_ICONSTOP "$(LockFailed)" /SD IDOK
    SetErrorLevel 1
    Quit
  ${EndIf}
  System::Call 'kernel32::CreateMutexW(p 0, i 0, w "Local\${PRODUCT}.Setup.UI") p .r0 ?e'
  Pop $1
  ${If} $0 == 0
  ${OrIf} $1 == 183
    MessageBox MB_ICONSTOP "$(LockFailed)" /SD IDOK
    SetErrorLevel 1
    Quit
  ${EndIf}

  InitPluginsDir
  ClearErrors
  !include "${BOOTSTRAP_LIST}"
  SetOutPath "$PLUGINSDIR\ui"
  FileOpen $0 "$PLUGINSDIR\ui\setup-defaults.txt" w
  IfErrors uiFailed
  FileWriteUTF16LE /BOM $0 "$INSTDIR$\r$\n$DataDirectory$\r$\n$ReplaysDirectory$\r$\n"
  FileClose $0
  IfErrors uiFailed
  ExecWait '"$PLUGINSDIR\ui\Rewind.exe" --setup "$EXEPATH" "$PLUGINSDIR\ui\setup-defaults.txt"' $0
  IfErrors uiFailed
  ${If} $0 == 2
    Goto uiFailed
  ${EndIf}
  SetErrorLevel $0
  Quit
  uiFailed:
    MessageBox MB_ICONSTOP "$(UiFailed)"
    SetErrorLevel 2
    Quit

  backend:
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} "$0" "/OPTIONS=" $1
  IfErrors lock
  FileOpen $2 "$1" r
  IfErrors invalidOptions
  FileReadUTF16LE $2 $INSTDIR
  FileReadUTF16LE $2 $DataDirectory
  FileReadUTF16LE $2 $ReplaysDirectory
  FileReadUTF16LE $2 $AutoStart
  IfErrors invalidOptions
  ClearErrors
  FileReadUTF16LE $2 $SetupLanguage
  ClearErrors
  FileClose $2
  IfErrors invalidOptions
  ${TrimNewLines} "$INSTDIR" $INSTDIR
  ${TrimNewLines} "$DataDirectory" $DataDirectory
  ${TrimNewLines} "$ReplaysDirectory" $ReplaysDirectory
  ${TrimNewLines} "$AutoStart" $AutoStart
  ${TrimNewLines} "$SetupLanguage" $SetupLanguage
  ${If} $SetupLanguage == "ru"
    StrCpy $LANGUAGE ${LANG_RUSSIAN}
  ${ElseIf} $SetupLanguage == "en"
    StrCpy $LANGUAGE ${LANG_ENGLISH}
  ${EndIf}
  Goto lock
  invalidOptions:
    SetErrorLevel 3
    Quit

  lock:
  System::Call 'kernel32::CreateMutexW(p 0, i 0, w "Local\${PRODUCT}.Setup") p .r0 ?e'
  Pop $1
  ${If} $0 == 0
  ${OrIf} $1 == 183
    MessageBox MB_ICONSTOP "$(LockFailed)" /SD IDOK
    SetErrorLevel 1
    Quit
  ${EndIf}
FunctionEnd

Function NormalizeFolder
  Exch $0
  Push $1
  Push $2
  StrCpy $1 $0 2 1
  ${If} $1 == ":\"
    System::Call 'kernel32::GetFullPathNameW(w r0, i ${NSIS_MAX_STRLEN}, w .r2, p 0) i .r1'
    ${If} $1 > 0
    ${AndIf} $1 < ${NSIS_MAX_STRLEN}
      StrCpy $0 "$2"
      ${Do}
        StrLen $1 $0
        ${If} $1 <= 3
          ${ExitDo}
        ${EndIf}
        StrCpy $2 $0 1 -1
        ${If} $2 != "\"
          ${ExitDo}
        ${EndIf}
        IntOp $1 $1 - 1
        StrCpy $0 $0 $1
      ${Loop}
      StrLen $1 $0
      ${If} $1 <= 3
        StrCpy $0 ""
      ${Else}
        StrCpy $2 $0 3
        System::Call 'kernel32::GetDriveTypeW(w r2) i .r1'
        ${If} $1 != 3
          StrCpy $0 ""
        ${EndIf}
      ${EndIf}
    ${Else}
      StrCpy $0 ""
    ${EndIf}
  ${Else}
    StrCpy $0 ""
  ${EndIf}
  Pop $2
  Pop $1
  Exch $0
FunctionEnd

Function IsEqualOrNested
  Exch $1
  Exch
  Exch $0
  Push $2
  Push $3
  Push $4
  ${If} $0 == $1
    StrCpy $0 1
  ${Else}
    StrCpy $2 "$0\"
    StrLen $3 $2
    StrCpy $4 $1 $3
    ${If} $4 == $2
      StrCpy $0 1
    ${Else}
      StrCpy $2 "$1\"
      StrLen $3 $2
      StrCpy $4 $0 $3
      ${If} $4 == $2
        StrCpy $0 1
      ${Else}
        StrCpy $0 0
      ${EndIf}
    ${EndIf}
  ${EndIf}
  Pop $4
  Pop $3
  Pop $2
  Exch $0
  Exch
  Pop $1
FunctionEnd

Function ValidateFolders
  Push $INSTDIR
  Call NormalizeFolder
  Pop $INSTDIR
  Push $DataDirectory
  Call NormalizeFolder
  Pop $DataDirectory
  Push $ReplaysDirectory
  Call NormalizeFolder
  Pop $ReplaysDirectory

  ClearErrors
  ${If} $INSTDIR == ""
  ${OrIf} $DataDirectory == ""
  ${OrIf} $ReplaysDirectory == ""
    SetErrors
    Return
  ${EndIf}

  Push $INSTDIR
  Push $DataDirectory
  Call IsEqualOrNested
  Pop $0
  ${If} $0 == 1
    SetErrors
    Return
  ${EndIf}

  Push $INSTDIR
  Push $ReplaysDirectory
  Call IsEqualOrNested
  Pop $0
  ${If} $0 == 1
    SetErrors
    Return
  ${EndIf}

  Push $DataDirectory
  Push $ReplaysDirectory
  Call IsEqualOrNested
  Pop $0
  ${If} $0 == 1
    SetErrors
    Return
  ${EndIf}
FunctionEnd

Section "Rewind"
  Call ValidateFolders
  IfErrors invalidPaths

  StrCpy $IsUpgrade "0"
  ReadRegStr $0 HKCU "${REGKEY}" "InstallLocation"
  ${If} $0 != ""
    Push $0
    Call NormalizeFolder
    Pop $0
    ${If} $0 == $INSTDIR
      StrCpy $IsUpgrade "1"
    ${Else}
      Goto occupied
    ${EndIf}
  ${Else}
    StrCpy $2 "0"
    ClearErrors
    FindFirst $0 $1 "$INSTDIR\*"
    ${IfNot} ${Errors}
      ${Do}
        ${If} $1 == ".cache"
          StrCpy $2 "1"
        ${ElseIf} $1 != "."
        ${AndIf} $1 != ".."
        ${AndIf} $1 != "Data"
          FindClose $0
          Goto occupied
        ${EndIf}
        FindNext $0 $1
      ${LoopUntil} ${Errors}
      FindClose $0
    ${EndIf}
    ${If} $2 == "1"
      Delete "$INSTDIR\.cache\video\mpv\*.*"
      RMDir "$INSTDIR\.cache\video\mpv"
      RMDir "$INSTDIR\.cache\video"
      RMDir "$INSTDIR\.cache"
      IfFileExists "$INSTDIR\.cache\*.*" occupied
    ${EndIf}
  ${EndIf}

  ${If} $IsUpgrade == "1"
    Call EnsureRewindStopped
    ${If} $AutoStart == ""
      IfFileExists "$SMSTARTUP\${PRODUCT}.lnk" 0 +2
        StrCpy $AutoStart "1"
      IfFileExists "$SMSTARTUP\${PRODUCT} (Setup).lnk" 0 +2
        StrCpy $AutoStart "1"
    ${EndIf}
    ClearErrors
    !insertmacro RemovePayload
    IfErrors failed
    Delete "$SMSTARTUP\${PRODUCT} (Setup).lnk"
  ${EndIf}

  ClearErrors
  !include "${COPY_LIST}"
  SetOutPath "$INSTDIR"
  FileOpen $0 "$INSTDIR\install-paths.txt" w
  IfErrors failed
  FileWriteUTF16LE /BOM $0 "$DataDirectory$\r$\n$ReplaysDirectory$\r$\n"
  FileClose $0
  IfErrors failed
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  IfErrors failed
  CreateDirectory "$SMPROGRAMS\${PRODUCT}"
  CreateShortCut "$SMPROGRAMS\${PRODUCT}\Rewind.lnk" "$INSTDIR\Rewind.exe"
  Delete "$SMSTARTUP\${PRODUCT} (Setup).lnk"
  ${If} $AutoStart == "1"
    CreateShortCut "$SMSTARTUP\${PRODUCT}.lnk" "$INSTDIR\Rewind.exe" "--background"
  ${ElseIf} $AutoStart == "0"
    Delete "$SMSTARTUP\${PRODUCT}.lnk"
  ${EndIf}
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  ClearErrors
  WriteRegStr HKCU "${REGKEY}" "DisplayName" "${PRODUCT}"
  WriteRegStr HKCU "${REGKEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${REGKEY}" "Publisher" "Rewind contributors"
  WriteRegStr HKCU "${REGKEY}" "DisplayIcon" "$INSTDIR\Rewind.exe"
  WriteRegStr HKCU "${REGKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${REGKEY}" "UninstallString" '$\"$INSTDIR\Uninstall.exe$\"'
  WriteRegStr HKCU "${REGKEY}" "QuietUninstallString" '$\"$INSTDIR\Uninstall.exe$\" /S'
  WriteRegDWORD HKCU "${REGKEY}" "EstimatedSize" "$0"
  WriteRegDWORD HKCU "${REGKEY}" "NoModify" 1
  WriteRegDWORD HKCU "${REGKEY}" "NoRepair" 1
  WriteRegDWORD HKCU "${REGKEY}" "InstallLanguage" $LANGUAGE
  IfErrors failed
  Goto done
  invalidPaths:
    MessageBox MB_ICONSTOP "$(InvalidPaths)" /SD IDOK
    SetErrorLevel 3
    Quit
  occupied:
    MessageBox MB_ICONSTOP "$(Occupied)" /SD IDOK
    SetErrorLevel 1
    Quit
  failed:
    !insertmacro RemovePayload
    !insertmacro RemoveRegistration
    MessageBox MB_ICONSTOP "$(InstallFailed)" /SD IDOK
    SetErrorLevel 2
    Quit
  done:
SectionEnd

Function un.NormalizeTrailingSlash
  Exch $0
  Push $1
  Push $2
  ${Do}
    StrLen $1 $0
    ${If} $1 <= 3
      ${ExitDo}
    ${EndIf}
    StrCpy $2 $0 1 -1
    ${If} $2 != "\"
      ${ExitDo}
    ${EndIf}
    IntOp $1 $1 - 1
    StrCpy $0 $0 $1
  ${Loop}
  Pop $2
  Pop $1
  Exch $0
FunctionEnd

Function un.onInit
  SetRegView 64
  ReadRegDWORD $1 HKCU "${REGKEY}" "InstallLanguage"
  ${If} $1 == ${LANG_ENGLISH}
  ${OrIf} $1 == ${LANG_RUSSIAN}
    StrCpy $LANGUAGE $1
  ${EndIf}
  ReadRegStr $0 HKCU "${REGKEY}" "InstallLocation"
  Push $0
  Call un.NormalizeTrailingSlash
  Pop $0
  ${If} $0 != $INSTDIR
    MessageBox MB_ICONSTOP "$(UninstallPathFailed)" /SD IDOK
    SetErrorLevel 1
    Quit
  ${EndIf}
  Call un.EnsureRewindStopped
FunctionEnd

Section "Uninstall"
  ClearErrors
  !insertmacro RemovePayload
  IfErrors failed
  !insertmacro RemoveRegistration
  Goto done
  failed:
    MessageBox MB_ICONSTOP "$(UninstallFailed)" /SD IDOK
    SetErrorLevel 2
  done:
SectionEnd
