; FaceGaze Bridge 安装包（Inno Setup 6）
;
; 构建前提：已经用 cmake --install 生成 dist/（含 runtime/vrcft）。
; 推荐用 packaging/build_installer.ps1 调用，自动带入版本与目录。
;
; 用户级安装（PrivilegesRequired=lowest）：装到 %LOCALAPPDATA%\Programs，
; 不需要管理员。卸载时会移除 HKCU 卸载项、开始菜单/桌面快捷方式、
; SteamVR app 注册，以及 %LOCALAPPDATA%\FaceGazeBridge 下的配置/模块/日志。

#ifndef AppVersion
  #define AppVersion "0.0.0"
#endif
#ifndef DistDir
  #define DistDir "..\dist"
#endif
#ifndef OutputDir
  #define OutputDir "..\dist-installer"
#endif

[Setup]
AppId={{7B2F3C64-9E0A-4C1B-A0D8-4F6D2B7E5A91}
AppName=FaceGaze Bridge
AppVersion={#AppVersion}
AppVerName=FaceGaze Bridge {#AppVersion}
AppPublisher=Aqamoe
AppPublisherURL=https://github.com/Aqamoe
AppSupportURL=https://github.com/Aqamoe/FaceGaze-Bridge/issues
AppCopyright=Copyright (C) 2026 Aqamoe (光水)
DefaultDirName={localappdata}\Programs\FaceGazeBridge
DefaultGroupName=FaceGaze Bridge
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
OutputDir={#OutputDir}
OutputBaseFilename=FaceGazeBridge-Setup-{#AppVersion}
SetupIconFile=icon.ico
UninstallDisplayIcon={app}\FaceGaze Bridge.exe
UninstallDisplayName=FaceGaze Bridge
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=yes
; SteamVR (vrserver.exe) 会持续加载眼追驱动 DLL，不让 RestartManager 扫描它；
; 覆盖逻辑改由 [Code] 中的 MoveLockedDriverAside 原地改名处理。
CloseApplicationsFilterExcludes=driver_fgb_eye.dll
RestartApplications=no
MinVersion=10.0.17763

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#DistDir}\*"; DestDir: "{app}"; Excludes: "runtime\openvr-driver\bin\win64\driver_fgb_eye.dll"; Flags: ignoreversion recursesubdirs createallsubdirs
; SteamVR 运行中可能锁住驱动 DLL：不用 restartreplace（需管理员写 HKLM 且会被
; RestartManager 拦住导致整包回滚），改为 BeforeInstall 原地改名、AfterInstall 清理。
Source: "{#DistDir}\runtime\openvr-driver\bin\win64\driver_fgb_eye.dll"; DestDir: "{app}\runtime\openvr-driver\bin\win64"; Flags: ignoreversion; BeforeInstall: MoveLockedDriverAside; AfterInstall: CleanupStaleDriverFiles

[Icons]
Name: "{autoprograms}\FaceGaze Bridge"; Filename: "{app}\FaceGaze Bridge.exe"
Name: "{autodesktop}\FaceGaze Bridge"; Filename: "{app}\FaceGaze Bridge.exe"; Tasks: desktopicon

[Run]
; 自动更新（引擎用 /RELAUNCH=1 调起，ADR-0036）：静默安装完把新版本拉起来。
; 单独一条而不是给下面那条去掉 skipifsilent：交互式安装的"启动"复选框在静默模式下没有
; 意义，CI 里的 /VERYSILENT 也不该顺手弹一个窗口。
Filename: "{app}\FaceGaze Bridge.exe"; Flags: nowait; Check: UpdateRelaunch
Filename: "{app}\FaceGaze Bridge.exe"; Description: "{cm:LaunchProgram,FaceGaze Bridge}"; Flags: nowait postinstall skipifsilent; Check: not UpdateRelaunch

[UninstallRun]
; 先解掉 SteamVR 启动项与眼追驱动；SteamVR 没运行时启动项移除会失败，但不阻塞卸载
Filename: "{app}\fgb-cli.exe"; Parameters: "steamvr remove"; Flags: runhidden waituntilterminated; RunOnceId: "RemoveSteamVR"
Filename: "{app}\fgb-cli.exe"; Parameters: "steamvr remove-driver"; Flags: runhidden waituntilterminated; RunOnceId: "RemoveSteamVREyeDriver"

[UninstallDelete]
Type: files; Name: "{app}\runtime\openvr-driver\bin\win64\driver_fgb_eye.dll.old*"
Type: files; Name: "{app}\runtime\openvr-driver\bin\win64\is-*.tmp"

[Code]
const
  ShellWindowClass = 'FgbUiWindow';

// 自动更新走 /SILENT /RELAUNCH=1：装完必须把程序重新拉起来，
// 否则用户看到的是"更新安装完成后什么都没发生"（ADR-0036）。
function UpdateRelaunch: Boolean;
begin
  Result := ExpandConstant('{param:RELAUNCH|0}') = '1';
end;

// 自动更新时安装器是引擎拉起的。引擎退出后，外壳还要拆 WebView2 才真正结束；
// 这之前 RestartManager 会把 FaceGaze Bridge / fgb-cli / fgb-host-native 判成
// "无法关闭"，/SUPPRESSMSGBOXES 下按 Abort 处理，用户看到的就是装到一半
// "Rolling back changes..."，版本没有变（ADR-0036 §9）。
//
// 这里在 Inno 调 RestartManager 之前等旧外壳消失。判断用窗口类而不是命名互斥体：
// 这次更新的起点是 1.2.1，它还没有互斥体，只等互斥体会直接放行、照样回滚。
// 窗口没了再等 1 秒，让进程退出和 Job 收尾（模块宿主）完成。
procedure WaitForPreviousShell;
var
  i: Integer;
begin
  if not UpdateRelaunch then
    Exit;
  for i := 1 to 75 do
  begin
    if FindWindowByClassName(ShellWindowClass) = 0 then
      Break;
    Sleep(200);
  end;
  Sleep(1000);
end;

// 模块宿主与 VRSS provider 是独立进程，不保证和外壳同一时刻消失；RestartManager
// 又关不掉没有窗口的后台进程（实测宿主比外壳晚 1~2 秒退出，正好卡在关闭阶段）。
// 更新路径下引擎已经退出、文件马上要被替换，直接结束这些助手进程；否则它们
// 会一直持有 {app}\fgb-host-native.exe 之类的文件，让 Setup 回滚。
procedure StopUpdateHelpers;
var
  code: Integer;
begin
  if not UpdateRelaunch then
    Exit;
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM fgb-host-native.exe', '',
       SW_HIDE, ewWaitUntilTerminated, code);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM fgb-vrss-provider.exe', '',
       SW_HIDE, ewWaitUntilTerminated, code);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM fgb-cli.exe', '',
       SW_HIDE, ewWaitUntilTerminated, code);
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM VRCFaceTracking.ModuleProcess.exe', '',
       SW_HIDE, ewWaitUntilTerminated, code);
  Sleep(500);
end;

procedure CleanupStaleDriverFiles;
var
  Dir: String;
  FindRec: TFindRec;
begin
  Dir := ExpandConstant('{app}\runtime\openvr-driver\bin\win64');
  if FindFirst(Dir + '\driver_fgb_eye.dll.old*', FindRec) then
  begin
    try
      repeat
        if (FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) = 0 then
          DeleteFile(Dir + '\' + FindRec.Name);
      until not FindNext(FindRec);
    finally
      FindClose(FindRec);
    end;
  end;
  if FindFirst(Dir + '\is-*.tmp', FindRec) then
  begin
    try
      repeat
        if (FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) = 0 then
          DeleteFile(Dir + '\' + FindRec.Name);
      until not FindNext(FindRec);
    finally
      FindClose(FindRec);
    end;
  end;
end;

// Windows 允许在不重启、无管理员权限的情况下把已被 vrserver.exe 加载的 DLL
// 原地改名，随后即可把新版本写入原路径，重启 SteamVR 后自动生效。
procedure MoveLockedDriverAside;
var
  DllPath, BackupPath: String;
  i: Integer;
begin
  CleanupStaleDriverFiles;
  DllPath := ExpandConstant('{app}\runtime\openvr-driver\bin\win64\driver_fgb_eye.dll');
  if not FileExists(DllPath) then
    Exit;
  BackupPath := DllPath + '.old';
  if FileExists(BackupPath) and (not DeleteFile(BackupPath)) then
  begin
    for i := 1 to 32 do
    begin
      BackupPath := DllPath + '.old.' + IntToStr(i);
      if (not FileExists(BackupPath)) or DeleteFile(BackupPath) then
        Break;
    end;
    if FileExists(BackupPath) then
      BackupPath := DllPath + '.old.' + GetDateTimeString('yyyymmddhhnnss', '', '');
  end;
  if not RenameFile(DllPath, BackupPath) then
    Log('Rename driver_fgb_eye.dll to backup failed: ' + BackupPath)
  else
    Log('Moved previous driver_fgb_eye.dll to ' + BackupPath);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
  WaitForPreviousShell;
  StopUpdateHelpers;
end;

// 用户数据（校准/预设/模块/日志/崩溃转储）不自动删除：
//  - 卸载后重装可以继续用；
//  - 静默卸载（/VERYSILENT）不会误删自动化环境里的数据。
// 交互式卸载会询问一次。
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  DataDir: String;
begin
  if CurUninstallStep = usPostUninstall then
  begin
    DataDir := ExpandConstant('{localappdata}\FaceGazeBridge');
    if DirExists(DataDir) and (not UninstallSilent) then
    begin
      if MsgBox('是否同时删除校准、输出预设、模块和日志？' + #13#10 + DataDir,
                mbConfirmation, MB_YESNO) = IDYES then
        DelTree(DataDir, True, True, True);
    end;
  end;
end;
