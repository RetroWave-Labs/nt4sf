; SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
; SPDX-License-Identifier: MIT

; English, 32-bit installer for the NT 4 shared folders driver.
Unicode false
SetCompressor zlib
RequestExecutionLevel admin
!include MUI2.nsh
!include TextFunc.nsh

!define PRODUCT "NT4 Shared Folders"
!searchparse /file "build/version.h" '#define NT4SF_RELEASE "' VERSION '"'
!searchparse /file "build/version.h" '#define NT4SF_FILE_VERSION "' FILE_VERSION '"'
!define ARP "Software\Microsoft\Windows\CurrentVersion\Uninstall\Nt4SfDrive"
!define SERVICEKEY "SYSTEM\CurrentControlSet\Services"
Name "${PRODUCT}"
OutFile "build/nt4sf.exe"
InstallDir "$PROGRAMFILES\${PRODUCT}"
ShowInstDetails show
ShowUninstDetails show
AllowSkipFiles off
VIProductVersion "${FILE_VERSION}"
VIAddVersionKey /LANG=1033 "ProductName" "${PRODUCT}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${VERSION}"
VIAddVersionKey /LANG=1033 "FileVersion" "${FILE_VERSION}"
VIAddVersionKey /LANG=1033 "FileDescription" "Shared folders setup for Windows NT 4.0"
VIAddVersionKey /LANG=1033 "LegalCopyright" "Copyright (C) 2026 Gianluigi Tiesi <sherpya@gmail.com>"

!define MUI_WELCOMEPAGE_TEXT "Setup mounts the folders marked Auto-mount in the VirtualBox VM settings at Windows startup. Set a preferred drive letter in the Mount point field, or leave it blank for automatic assignment.$\r$\n$\r$\nInstall the VirtualBox Guest Additions first. Close files and Explorer windows on shared drives. If you used NT4MOUNT, exit its command prompt. Setup can update an existing NT4BOOT installation."
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_TEXT "You can eject the CD. The setup details list the mounted drives. Windows reads the Auto-mount settings again at startup.$\r$\n$\r$\nTo remove the driver, use Add/Remove Programs in Control Panel."
!insertmacro MUI_PAGE_FINISH
!define MUI_UNCONFIRMPAGE_TEXT_TOP "Close files and Explorer windows using shared drives before continuing. Setup will unmount them and remove ${PRODUCT}. Files in the shared folder will remain on the host."
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Var MutexHandle
Var FreshDirectory
Var UpgradeTools
Var FreshRegistration
Var Failure

!macro Fail TEXT
    DetailPrint "${TEXT}"
    MessageBox MB_OK|MB_ICONSTOP "${TEXT}" /SD IDOK
    SetErrorLevel 1
    Abort
!macroend

!macro LockSetup
    ; Keep the handle until process exit, including while the helper runs.
    System::Call 'kernel32::CreateMutexA(p 0, i 0, t "Nt4SfPackageSetup") p.r0 ?e'
    Pop $1
    StrCpy $MutexHandle $0
    ${If} $0 == 0
    ${OrIf} $1 == 183
        !insertmacro Fail "Another setup operation is running, or Windows could not acquire the setup lock."
    ${EndIf}
!macroend

; Identify the package independently of its release tag.
!macro CheckRegistration BAD
    ReadRegStr $0 HKLM "${ARP}" "InstallLocation"
    StrCmp $0 $INSTDIR 0 ${BAD}
    ReadRegStr $0 HKLM "${ARP}" "UninstallString"
    StrCmp $0 '"$INSTDIR\UNINST.EXE"' 0 ${BAD}
    ReadRegStr $0 HKLM "${ARP}" "DisplayName"
    StrCmp $0 "${PRODUCT}" 0 ${BAD}
    ReadRegStr $0 HKLM "${ARP}" "DisplayVersion"
    StrCmp $0 "" ${BAD}
!macroend

Function .onInit
    ReadRegStr $0 HKLM "Software\Microsoft\Windows NT\CurrentVersion" "CurrentVersion"
    ReadEnvStr $1 "PROCESSOR_ARCHITECTURE"
    ${If} $0 != "4.0"
    ${OrIf} $1 != "x86"
        !insertmacro Fail "This driver requires the x86 edition of Windows NT 4.0."
    ${EndIf}
    !insertmacro LockSetup
    ReadRegDWORD $0 HKLM "${SERVICEKEY}\VBoxGuest" "Type"
    ${If} $0 != 1
        !insertmacro Fail "Install the VirtualBox Guest Additions for Windows NT 4.0 and restart Windows before running Setup."
    ${EndIf}
    StrCpy $INSTDIR "$PROGRAMFILES\${PRODUCT}"
FunctionEnd

; Replace an owned executable by same-directory rename. A sharing violation
; leaves the previous file available and Setup can retry the migration.
!macro UpdateTool FILE
    ClearErrors
    GetTempFileName $2 "$INSTDIR"
    IfErrors finishUpgradeFailed
    System::Call 'kernel32::CopyFileA(t "$PLUGINSDIR\${FILE}", t r2, i 0) i.r0'
    ${If} $0 != 0
        System::Call 'kernel32::MoveFileExA(t r2, t "$INSTDIR\${FILE}", i 9) i.r0'
    ${EndIf}
    ${If} $0 == 0
        Delete "$2"
        Goto finishUpgradeFailed
    ${EndIf}
!macroend

Section "Shared folders driver"
    InitPluginsDir
    SetOutPath "$PLUGINSDIR"
    File /oname=NT4BOOT.EXE "build/nt4boot.exe"
    File /oname=NT4DRIVE.SYS "build/nt4drive.sys"
    File /oname=NT4CHECK.EXE "build/nt4check.exe"
    ClearErrors
    WriteUninstaller "$PLUGINSDIR\UNINST.EXE"
    IfErrors prepareFailed

    ; Claim the registry key before touching the destination. An existing
    ; registration can be repaired only if it belongs to this package.
    System::Call 'advapi32::RegCreateKeyExA(p 0x80000002, t "${ARP}", i 0, p 0, i 0, i 0x2001f, p 0, *p .r1, *i .r2) i.r0'
    StrCmp $0 0 0 accessFailed
    System::Call 'advapi32::RegCloseKey(p r1)'
    StrCmp $2 1 newPackage
    !insertmacro CheckRegistration foreignPackage
    StrCpy $UpgradeTools 1
    IfFileExists "$INSTDIR\." copyTools
    Goto createDirectory

newPackage:
    StrCpy $FreshRegistration 1
createDirectory:
    System::Call 'kernel32::CreateDirectoryA(t "$INSTDIR", p 0) i.r0'
    StrCmp $0 0 directoryFailed
    StrCpy $FreshDirectory 1
copyTools:
    ClearErrors
    IfFileExists "$INSTDIR\UNINST.EXE" +2
    CopyFiles /SILENT /FILESONLY "$PLUGINSDIR\UNINST.EXE" "$INSTDIR"
    IfErrors copyFailed
    IfFileExists "$INSTDIR\NT4CHECK.EXE" +2
    CopyFiles /SILENT /FILESONLY "$PLUGINSDIR\NT4CHECK.EXE" "$INSTDIR"
    IfErrors copyFailed

    ${If} $FreshRegistration == 1
        ClearErrors
        WriteRegStr HKLM "${ARP}" "UninstallString" '"$INSTDIR\UNINST.EXE"'
        WriteRegStr HKLM "${ARP}" "InstallLocation" "$INSTDIR"
        WriteRegStr HKLM "${ARP}" "DisplayVersion" "${VERSION}"
        WriteRegStr HKLM "${ARP}" "DisplayName" "${PRODUCT}"
        IfErrors registrationFailed
    ${EndIf}
mount:
    DetailPrint "Installing or updating the shared folder driver..."
    nsExec::ExecToStack '"$PLUGINSDIR\NT4BOOT.EXE" install'
    Pop $0
    Pop $1
    ${TrimNewLines} "$1" $Failure
    ${If} $Failure == ""
        StrCpy $Failure "NT4BOOT.EXE returned '$0' without diagnostic output."
    ${EndIf}
    DetailPrint "$Failure"
    StrCmp $0 0 driverReady
    MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "$Failure$\r$\n$\r$\nIf Windows could not stop the installed driver, close files and Explorer windows on shared drives and switch command prompts to a local drive.$\r$\n$\r$\nChoose Retry to try again, or Cancel to end Setup." /SD IDCANCEL IDRETRY mount
    Goto rollback

directoryFailed:
    StrCpy $Failure "Could not create $INSTDIR. Setup requires a new directory or its own existing installation."
    Goto reportFailure
copyFailed:
    StrCpy $Failure "Could not copy the installed tools to $INSTDIR."
    Goto reportFailure
registrationFailed:
    StrCpy $Failure "Could not register the uninstaller in Add/Remove Programs."
reportFailure:
    DetailPrint "$Failure"
    MessageBox MB_OK|MB_ICONSTOP "$Failure" /SD IDOK
rollback:
    ; NT4BOOT handles its own rollback. A service installed with NT4BOOT can predate Setup.
    ${If} $FreshRegistration == 1
        DeleteRegKey HKLM "${ARP}"
        ${If} $FreshDirectory == 1
            Delete "$INSTDIR\NT4CHECK.EXE"
            Delete "$INSTDIR\UNINST.EXE"
            RMDir "$INSTDIR"
        ${EndIf}
    ${EndIf}
    SetErrorLevel 1
    Abort "$Failure"
foreignPackage:
    !insertmacro Fail "The Add/Remove Programs entry belongs to a different installation. Remove that installation first."
accessFailed:
    !insertmacro Fail "Could not register the package. Run Setup as an administrator."
prepareFailed:
    !insertmacro Fail "Could not prepare the uninstaller in the temporary directory."
driverReady:
    ; Keep the previous tools and registration until the driver upgrade succeeds.
    ${If} $UpgradeTools == 1
        !insertmacro UpdateTool "NT4CHECK.EXE"
        !insertmacro UpdateTool "UNINST.EXE"
        ClearErrors
        WriteRegStr HKLM "${ARP}" "DisplayVersion" "${VERSION}"
        IfErrors finishUpgradeFailed
    ${EndIf}
    SetOutPath "$INSTDIR"
    File /oname=VBOXSRC.ZIP "build/vboxsrc.zip"
    SetErrorLevel 0
    Goto done
finishUpgradeFailed:
    !insertmacro Fail "The driver is running. Close the installed test tool and rerun Setup to finish updating the tools and registration."
done:
SectionEnd

Function un.onInit
    !insertmacro LockSetup
    ; The uninstaller runs from a temporary copy. Use the fixed product path.
    StrCpy $INSTDIR "$PROGRAMFILES\${PRODUCT}"
    !insertmacro CheckRegistration bad
    StrCmpS $0 "${VERSION}" 0 bad
    Return
bad:
    !insertmacro Fail "The package registration does not match this uninstaller."
FunctionEnd

Section "Uninstall"
    InitPluginsDir
    SetOutPath "$PLUGINSDIR"
    File /oname=NT4BOOT.EXE "build/nt4boot.exe"
    DetailPrint "Stopping the driver and removing its service..."
    nsExec::ExecToLog '"$PLUGINSDIR\NT4BOOT.EXE" remove'
    Pop $0
    ${If} $0 != 0
        !insertmacro Fail "Could not remove the driver. Close files and Explorer windows using shared drives, then retry. See the details below."
    ${EndIf}
    ClearErrors
    IfFileExists "$INSTDIR\NT4CHECK.EXE" 0 +2
    Delete "$INSTDIR\NT4CHECK.EXE"
    IfErrors cleanupFailed
    IfFileExists "$INSTDIR\VBOXSRC.ZIP" 0 +2
    Delete "$INSTDIR\VBOXSRC.ZIP"
    IfErrors cleanupFailed
    DeleteRegKey HKLM "${ARP}"
    IfErrors cleanupFailed
    Delete "$INSTDIR\UNINST.EXE"
    IfErrors fileInUse
    ; Leave any files the user placed here in their directory.
    RMDir "$INSTDIR"
    SetErrorLevel 0
    Goto done
cleanupFailed:
    !insertmacro Fail "Could not finish removing the installed tools or registration. Close any running test tool and retry."
fileInUse:
    !insertmacro Fail "The driver and its registration were removed. Close any process using $INSTDIR\UNINST.EXE and delete that file."
done:
SectionEnd
