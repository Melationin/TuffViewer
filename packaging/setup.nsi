Unicode true
RequestExecutionLevel user
ManifestDPIAware true
SetCompressor zlib
!include "MUI2.nsh"
!include "nsDialogs.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"
!include "x64.nsh"

!define Key "Software\Microsoft\Windows\CurrentVersion\Uninstall\TuffViewer"
!define Product "Tuff 投影查看器"
!if ${WITH_OIDN} == 1
  !define Edition "含 OIDN 降噪"
!else
  !define Edition "无 OIDN 降噪"
!endif
Var ResultText
Name "${Product}（${Edition}）"
OutFile "${OUTPUT}"
InstallDir "$LOCALAPPDATA\Programs\TuffViewer"
BrandingText "Tuff Viewer  ${VERSION}   /   ${Edition}   /   Windows x64"
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${Product}"
VIAddVersionKey "CompanyName" "Melationin"
VIAddVersionKey "FileDescription" "Tuff Viewer Setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2026 Melationin"
!define MUI_ICON "..\icons\viewer.ico"
!define MUI_UNICON "..\icons\viewer.ico"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\tuff_viewer.exe"
!define MUI_FINISHPAGE_RUN_NOTCHECKED
!define MUI_FINISHPAGE_RUN_TEXT "启动 Tuff 投影查看器"
!define MUI_FINISHPAGE_TEXT "$ResultText"
!define MUI_DIRECTORYPAGE_TEXT_TOP "请选择当前用户可写入的安装目录。安装需要 Windows x64 和支持 Vulkan 1.3 的显卡驱动。"
!insertmacro MUI_PAGE_DIRECTORY
Page custom Options SaveOptions
Page custom Materials SaveMaterials
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "SimpChinese"

Var Links
Var Thumbs
Var DesktopLink
Var StartLink
Var Mode
Var Jar
Var LocalChoice
Var NetChoice
Var LowChoice
Var FileBox
Var BrowseBtn
Var Installed
Var AssocBox
Var ThumbBox
Var DesktopBox
Var StartBox

Function .onInit
  SetRegView 64
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "需要 Windows x64。" /SD IDOK
    Abort
  ${EndIf}
  ReadRegStr $Installed HKCU "${Key}" "InstallLocation"
  StrCpy $Links 1
  StrCpy $Thumbs 1
  StrCpy $DesktopLink 0
  StrCpy $StartLink 1
  StrCpy $Mode "download"
  StrCpy $Jar ""
  ${If} ${Silent}
    StrCpy $Links 0
    StrCpy $Thumbs 0
    StrCpy $StartLink 0
    StrCpy $Mode "low"
  ${EndIf}
  ${If} $Installed != ""
  ${AndIf} ${FileExists} "$Installed\Uninstall-Tuff.exe"
    StrCpy $INSTDIR $Installed
    ReadRegDWORD $Links HKCU "${Key}" "Links"
    ReadRegDWORD $Thumbs HKCU "${Key}" "Thumbs"
    ReadRegDWORD $DesktopLink HKCU "${Key}" "Desktop"
    ReadRegDWORD $StartLink HKCU "${Key}" "StartMenu"
    ReadRegStr $Mode HKCU "${Key}" "Material"
    ${If} $Mode == "local"
      StrCpy $Jar "$Installed\materials\client.jar"
    ${EndIf}
  ${EndIf}
  ${GetParameters} $R0
  !macro arg name value
    ClearErrors
    ${GetOptions} $R0 "/${name}=" $R1
    ${IfNot} ${Errors}
      StrCpy ${value} $R1
    ${EndIf}
  !macroend
  !insertmacro arg ASSOC $Links
  !insertmacro arg THUMB $Thumbs
  !insertmacro arg DESKTOP $DesktopLink
  !insertmacro arg STARTMENU $StartLink
  !insertmacro arg MATERIAL $Mode
  !insertmacro arg JAR $Jar
  ClearErrors
  InitPluginsDir
  SetOutPath "$PLUGINSDIR"
  File "/oname=MaterialSetup.exe" "${HELPER}"
FunctionEnd

Function Options
  !insertmacro MUI_HEADER_TEXT "系统集成" "仅对当前 Windows 用户生效，以下选项可独立设置。"
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateCheckbox} 0 3u 100% 13u "关联投影文件（.litematic、.schem、.nbt）"
  Pop $AssocBox
  ${NSD_SetState} $AssocBox $Links
  ${NSD_CreateLabel} 12u 20u 95% 22u "双击进入极简预览。已有其他默认程序时请在“打开方式”中切换。"
  Pop $0
  ${NSD_CreateCheckbox} 0 49u 100% 13u "在资源管理器中显示投影缩略图"
  Pop $ThumbBox
  ${NSD_SetState} $ThumbBox $Thumbs
  ${NSD_CreateLabel} 12u 66u 95% 24u "自动生成使用 4 个线程和 16 spp，原文件上限 10 MiB，解压后上限 50 MiB。"
  Pop $0
  ${NSD_CreateCheckbox} 0 97u 100% 13u "添加开始菜单快捷方式"
  Pop $StartBox
  ${NSD_SetState} $StartBox $StartLink
  ${NSD_CreateCheckbox} 0 119u 100% 13u "创建桌面快捷方式"
  Pop $DesktopBox
  ${NSD_SetState} $DesktopBox $DesktopLink
  nsDialogs::Show
FunctionEnd

Function SaveOptions
  ${NSD_GetState} $AssocBox $Links
  ${NSD_GetState} $ThumbBox $Thumbs
  ${NSD_GetState} $StartBox $StartLink
  ${NSD_GetState} $DesktopBox $DesktopLink
FunctionEnd

Function UpdateChoice
  Pop $0
  ${NSD_GetState} $LocalChoice $0
  EnableWindow $FileBox $0
  EnableWindow $BrowseBtn $0
FunctionEnd

Function Browse
  Pop $0
  nsDialogs::SelectFileDialog open "" "Minecraft Java 客户端 (*.jar)|*.jar"
  Pop $0
  ${If} $0 != ""
  ${AndIf} $0 != "error"
    ${NSD_SetText} $FileBox "$0"
  ${EndIf}
FunctionEnd

Function Materials
  !insertmacro MUI_HEADER_TEXT "选择材质" "查看器和资源管理器缩略图会使用同一套材质。"
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateRadioButton} 0 0 100% 14u "使用本地 Minecraft Java 客户端 JAR"
  Pop $LocalChoice
  ${NSD_CreateFileRequest} 12u 18u 75% 14u "$Jar"
  Pop $FileBox
  ${NSD_CreateBrowseButton} 81% 17u 19% 16u "浏览…"
  Pop $BrowseBtn
  ${NSD_OnClick} $BrowseBtn Browse
  ${NSD_CreateLabel} 12u 36u 95% 14u "安装程序会复制所选文件，原文件保持不变。"
  Pop $0
  ${NSD_CreateRadioButton} 0 55u 100% 14u "从 Mojang 下载最新正式版客户端"
  Pop $NetChoice
  ${NSD_CreateLabel} 12u 73u 95% 25u "仅安装时连接 Mojang 并校验下载内容。下载失败将自动使用内置 4 × 4 材质。"
  Pop $0
  ${NSD_CreateRadioButton} 0 103u 100% 14u "使用内置 4 × 4 低分辨率材质"
  Pop $LowChoice
  ${NSD_CreateLabel} 12u 121u 95% 22u "无需联网。方块和物品使用简化贴图，流体只显示静态画面。"
  Pop $0
  ${If} $Mode == "local"
    ${NSD_Check} $LocalChoice
  ${ElseIf} $Mode == "download"
    ${NSD_Check} $NetChoice
  ${Else}
    ${NSD_Check} $LowChoice
  ${EndIf}
  ${NSD_OnClick} $LocalChoice UpdateChoice
  ${NSD_OnClick} $NetChoice UpdateChoice
  ${NSD_OnClick} $LowChoice UpdateChoice
  Push 0
  Call UpdateChoice
  nsDialogs::Show
FunctionEnd

Function SaveMaterials
  ${NSD_GetText} $FileBox $Jar
  ${NSD_GetState} $LocalChoice $0
  ${NSD_GetState} $NetChoice $1
  ${If} $0 == 1
    StrCpy $Mode "local"
    nsExec::Exec '"$PLUGINSDIR\MaterialSetup.exe" --check "$Jar"'
    Pop $0
    ${If} $0 != 0
      MessageBox MB_ICONEXCLAMATION "请选择含有原版方块材质和模型的 Minecraft Java 客户端 JAR。"
      Abort
    ${EndIf}
  ${ElseIf} $1 == 1
    StrCpy $Mode "download"
  ${Else}
    StrCpy $Mode "low"
  ${EndIf}
FunctionEnd

Section "Tuff"
  SetRegView 64
  SetShellVarContext current
  ${If} $Installed != ""
  ${AndIf} $Installed != $INSTDIR
  ${AndIf} ${FileExists} "$Installed\Uninstall-Tuff.exe"
    MessageBox MB_ICONSTOP "请先卸载旧版本，再更改安装目录。" /SD IDOK
    Abort
  ${EndIf}
  ${IfNot} ${FileExists} "$INSTDIR\Uninstall-Tuff.exe"
    FindFirst $1 $0 "$INSTDIR\*.*"
    ${DoWhile} $0 != ""
      ${If} $0 != "."
      ${AndIf} $0 != ".."
        FindClose $1
        MessageBox MB_ICONSTOP "请选择一个空目录，以免覆盖已有文件。" /SD IDOK
        Abort
      ${EndIf}
      FindNext $1 $0
    ${Loop}
    FindClose $1
  ${EndIf}
  ${If} $Mode == "local"
    nsExec::Exec '"$PLUGINSDIR\MaterialSetup.exe" --check "$Jar"'
    Pop $0
    ${If} $0 != 0
      Abort "无效的客户端 JAR"
    ${EndIf}
  ${EndIf}

  SetOutPath "$INSTDIR"
  File /r "${PAYLOAD}\*"
  !if ${WITH_OIDN} == 0
    ${If} $Installed == $INSTDIR
    ${AndIf} ${FileExists} "$INSTDIR\Uninstall-Tuff.exe"
      !include "${REMOVE_OIDN}"
      RMDir "$INSTDIR\oidn"
    ${EndIf}
  !endif
  WriteUninstaller "$INSTDIR\Uninstall-Tuff.exe"
  WriteRegStr HKCU "${Key}" "DisplayName" "${Product}（${Edition}）"
  WriteRegDWORD HKCU "${Key}" "WithOIDN" ${WITH_OIDN}
  WriteRegStr HKCU "${Key}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${Key}" "Publisher" "Melationin"
  WriteRegStr HKCU "${Key}" "DisplayIcon" "$INSTDIR\tuff_viewer.exe,0"
  WriteRegStr HKCU "${Key}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${Key}" "UninstallString" '"$INSTDIR\Uninstall-Tuff.exe"'
  WriteRegStr HKCU "${Key}" "QuietUninstallString" '"$INSTDIR\Uninstall-Tuff.exe" /S'
  WriteRegDWORD HKCU "${Key}" "NoModify" 1
  WriteRegDWORD HKCU "${Key}" "NoRepair" 1

  CreateDirectory "$INSTDIR\materials"
  StrCpy $ResultText "安装完成。打开投影即可开始预览。"
  StrCpy $0 0
  ${If} $Mode == "local"
    DetailPrint "正在导入本地 JAR…"
    nsExec::ExecToLog '"$PLUGINSDIR\MaterialSetup.exe" "$Jar" "$INSTDIR\materials"'
    Pop $0
  ${ElseIf} $Mode == "download"
    DetailPrint "正在从 Mojang 下载并校验最新正式版客户端…"
    nsExec::ExecToLog '"$PLUGINSDIR\MaterialSetup.exe" --download "$INSTDIR\materials"'
    Pop $0
  ${Else}
    StrCpy $Mode "low"
  ${EndIf}
  ${If} $0 != 0
    StrCpy $Mode "low"
    StrCpy $ResultText "安装完成。客户端获取或校验失败，已切换到内置 4 × 4 材质。可重新运行安装包更换材质。"
    DetailPrint "$ResultText"
  ${EndIf}
  ${If} $Mode == "low"
    FileOpen $0 "$INSTDIR\materials\use-4x4" w
    FileClose $0
    Delete "$INSTDIR\materials\client.jar"
  ${Else}
    Delete "$INSTDIR\materials\use-4x4"
  ${EndIf}
  WriteRegStr HKCU "${Key}" "Material" "$Mode"
  WriteRegDWORD HKCU "${Key}" "Links" $Links
  WriteRegDWORD HKCU "${Key}" "Thumbs" $Thumbs
  ReadRegDWORD $0 HKCU "${Key}" "Desktop"
  ${If} $DesktopLink == 1
    CreateShortcut "$DESKTOP\${Product}.lnk" "$INSTDIR\tuff_viewer.exe"
  ${ElseIf} $0 == 1
    Delete "$DESKTOP\${Product}.lnk"
  ${EndIf}
  ReadRegDWORD $0 HKCU "${Key}" "StartMenu"
  ${If} $StartLink == 1
    CreateShortcut "$SMPROGRAMS\${Product}.lnk" "$INSTDIR\tuff_viewer.exe"
  ${ElseIf} $0 == 1
    Delete "$SMPROGRAMS\${Product}.lnk"
  ${EndIf}
  WriteRegDWORD HKCU "${Key}" "Desktop" $DesktopLink
  WriteRegDWORD HKCU "${Key}" "StartMenu" $StartLink
  nsExec::ExecToLog '"$INSTDIR\TuffThumb.exe" --configure $Links $Thumbs'
  Pop $0
  ${If} $0 != 0
    StrCpy $ResultText "$ResultText$\r$\n系统集成未完成。请检查 Vulkan 驱动并重新运行安装包。"
    DetailPrint "$ResultText"
    SetErrorLevel 2
  ${EndIf}
SectionEnd

Section "Uninstall"
  SetRegView 64
  SetShellVarContext current
  ReadRegStr $0 HKCU "${Key}" "InstallLocation"
  ${If} $0 != $INSTDIR
    Abort "安装目录不匹配。"
  ${EndIf}
  nsExec::ExecToLog '"$INSTDIR\TuffThumb.exe" --uninstall'
  Pop $0
  ${If} $0 != 0
    MessageBox MB_ICONSTOP "无法移除系统集成，请先修复安装。" /SD IDOK
    Abort
  ${EndIf}
  ReadRegDWORD $0 HKCU "${Key}" "Desktop"
  ${If} $0 == 1
    Delete "$DESKTOP\${Product}.lnk"
  ${EndIf}
  ReadRegDWORD $0 HKCU "${Key}" "StartMenu"
  ${If} $0 == 1
    Delete "$SMPROGRAMS\${Product}.lnk"
  ${EndIf}
  DeleteRegKey HKCU "${Key}"
  Delete "$INSTDIR\materials\client.jar"
  Delete "$INSTDIR\materials\use-4x4"
  RMDir "$INSTDIR\materials"
  !include "${REMOVE_LIST}"
  Delete "$INSTDIR\Uninstall-Tuff.exe"
  RMDir "$INSTDIR"
SectionEnd
