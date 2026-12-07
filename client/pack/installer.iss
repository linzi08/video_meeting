; =============================================================================
; Inno Setup 6 脚本：Video Meeting Client 安装包
;
; 由 pack\make_package.ps1 -Installer 自动调用：
;   ISCC.exe /DMyAppVersion=1.0.0 /DMyAppVersion4=1.0.0.0 installer.iss
;
; 也可手动编译（先跑一次 make_package.ps1 准备 dist\stage）：
;   ISCC.exe installer.iss
;
; 说明：
;   * 程序已静态链接 CRT 与全部第三方库，不需要 VC++ 运行库，不需要额外 DLL
;   * 安装到 Program Files，快捷方式进开始菜单（桌面快捷方式可选）
;   * 配置与日志写在 %APPDATA%\video_meeting，卸载时不删除（重装保留）
; =============================================================================

#ifndef MyAppVersion
  #define MyAppVersion "1.0.0"
#endif
#ifndef MyAppVersion4
  #define MyAppVersion4 "1.0.0.0"
#endif

#define MyAppName        "Video Meeting Client"
#define MyAppExeName     "client.exe"
#define MyAppPublisher   "video_meeting"
#define StageDir         "..\dist\stage"

[Setup]
; AppId 一经发布不要改，否则新版本会被当成另一个软件（无法覆盖升级）
AppId={{7C4A1D62-9B3E-4F58-8D21-E56A0B93C741}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
VersionInfoVersion={#MyAppVersion4}
VersionInfoProductName={#MyAppName}
VersionInfoProductVersion={#MyAppVersion4}
VersionInfoDescription={#MyAppName} Setup

DefaultDirName={autopf}\VideoMeetingClient
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
UninstallDisplayName={#MyAppName}
UninstallDisplayIcon={app}\{#MyAppExeName}

OutputDir=..\dist
OutputBaseFilename=VideoMeetingClient-{#MyAppVersion}-Setup
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern

; 仅 64 位 Windows 10/11（x64compatible 需 Inno Setup 6.3+）
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0

; 默认装到 Program Files（需要管理员）；允许用户切换为当前用户安装
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=dialog

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
; 整个 stage 目录（client.exe + 使用说明.txt）
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#MyAppName}";          Filename: "{app}\{#MyAppExeName}"
Name: "{group}\{cm:UninstallProgram,{#MyAppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}";    Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
; 注意：.iss 不支持行尾续行，每条指令必须写在一行内
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent
