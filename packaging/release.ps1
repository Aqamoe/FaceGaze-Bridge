# 一键发布：构建 → 单测 → dist → VRCFT 运行时 → 安装包 → SDK 包 → 校验和
# （可选 draft release）。
#
# 安装包跟 Git Tag（SemVer 2.0.0）走，SDK 包跟 sdk/fgb_sdk_version.h 的
# SDK 版本走；SDK 没更新时它不随软件发版变化（ADR-0048）。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File packaging\release.ps1
#   powershell -ExecutionPolicy Bypass -File packaging\release.ps1 -Publish
#   powershell -ExecutionPolicy Bypass -File packaging\release.ps1 -RuntimeZip D:\tmp\vrcft-runtime.zip
#
# 前提：VS 2022（含 C++ 工具链与 Redist）、Inno Setup 6、Python 3。
# 运行时默认从本机已安装的 VRCFT 抽取（tools/build_vrcft_runtime.py）；CI 没有
# VRCFT，用 -RuntimeZip 提供压缩包（根目录直接是 runtime 文件）。
# -Publish 需要 gh 已登录，会创建/更新 **draft** release，不会自动公开。
param(
    [string]$Version = "",
    [string]$SdkVersion = "",
    [string]$BuildDir = "build/windows-vs2022",
    [string]$DistDir = "dist",
    [string]$OutputDir = "dist-installer",
    [string]$RuntimeSource = "",
    [string]$RuntimeZip = "",
    [string]$NotesFile = "",
    [switch]$SkipTests,
    [switch]$SkipRuntime,
    [switch]$Publish
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$explicitVersion = [bool]$Version
if (-not $Version) {
    $Version = & (Join-Path $PSScriptRoot "get_version.ps1")
} else {
    $Version = $Version.Trim() -replace '^[vV]', ''
}
$tag = "v$Version"

# SDK 版本来自 sdk/fgb_sdk_version.h，与软件版本各自独立（ADR-0048）。
# 这里只读版本；宏之间的一致性由 pack_sdk.ps1 校验。
if (-not $SdkVersion) {
    $sdkHeader = Join-Path $root "sdk/fgb_sdk_version.h"
    if (-not (Test-Path $sdkHeader)) { throw "找不到 $sdkHeader" }
    $sdkText = Get-Content $sdkHeader -Raw
    if ($sdkText -match '#define\s+FGB_SDK_VERSION\s+"([0-9]+\.[0-9]+\.[0-9]+)"') {
        $SdkVersion = $Matches[1]
    } else {
        throw "无法从 sdk/fgb_sdk_version.h 读取 SDK 版本"
    }
}

if ($Publish) {
    $dirty = & git status --porcelain
    if ($dirty) {
        throw "工作区不干净，先提交再 -Publish：`n$dirty"
    }
    if (-not (Get-Command gh -ErrorAction SilentlyContinue)) {
        throw "找不到 gh；安装 GitHub CLI 并 gh auth login"
    }
}

Write-Host "FaceGaze Bridge $Version（SDK $SdkVersion）"
Write-Host "  build  : $BuildDir"
Write-Host "  dist   : $DistDir"
Write-Host "  output : $OutputDir"

# 发布产物必须可复现：每次都从空的 dist 开始（runtime 会重新生成/解压）。
if (Test-Path $DistDir) { Remove-Item -Recurse -Force $DistDir }

$cmakeArgs = @("-S", ".", "-B", $BuildDir, "-G", "Visual Studio 17 2022", "-A", "x64", "-DFGB_WARNINGS_AS_ERRORS=ON")
if ($explicitVersion) {
    $cmakeArgs += "-DFGB_VERSION_OVERRIDE=$Version"
}
& cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "CMake 配置失败" }

& cmake --build $BuildDir --config Release --parallel
if ($LASTEXITCODE -ne 0) { throw "构建失败" }

if (-not $SkipTests) {
    & ctest --test-dir $BuildDir -C Release --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw "单测失败" }
}

& cmake --install $BuildDir --config Release --prefix $DistDir
if ($LASTEXITCODE -ne 0) { throw "cmake --install 失败" }

$runtimeDest = Join-Path $DistDir "runtime/vrcft"
# 已有上一版打出来的运行时压缩包时默认复用它：从本机安装的 VRCFT 抽取会把
# 系统的当前版本带进发布包，而系统升级过一次就出过事（VRCFT 6.0 把大包改成
# 分片发，当时宿主未支持重组，导致所有模块初始化超时）。要换运行时版本时显式给
# -RuntimeZip 或 -RuntimeSource。
$pinnedZip = Join-Path $OutputDir "vrcft-runtime.zip"
if (-not $RuntimeZip -and -not $RuntimeSource -and -not $SkipRuntime -and (Test-Path $pinnedZip)) {
    $RuntimeZip = $pinnedZip
    Write-Host "运行时：复用已有压缩包 $pinnedZip（不跟随本机 VRCFT 版本）"
}
if ($RuntimeZip) {
    New-Item -ItemType Directory -Force -Path $runtimeDest | Out-Null
    Expand-Archive -Path $RuntimeZip -DestinationPath $runtimeDest -Force
    if (-not (Test-Path (Join-Path $runtimeDest "VRCFaceTracking.ModuleProcess.exe"))) {
        throw "运行时压缩包根目录必须直接包含 VRCFaceTracking.ModuleProcess.exe：$RuntimeZip"
    }
    Write-Host "运行时：已解压 $RuntimeZip"
} elseif (-not $SkipRuntime) {
    $pyArgs = @("tools/build_vrcft_runtime.py", "--dest", $runtimeDest)
    if ($RuntimeSource) { $pyArgs += @("--source", $RuntimeSource) }
    & python @pyArgs
    if ($LASTEXITCODE -ne 0) { throw "VRCFT 运行时抽取失败" }
}

& (Join-Path $PSScriptRoot "build_installer.ps1") `
    -Version $Version -DistDir $DistDir -OutputDir $OutputDir

$setup = Join-Path $OutputDir "FaceGazeBridge-Setup-$Version.exe"
if (-not (Test-Path $setup)) { throw "找不到安装包：$setup" }

& (Join-Path $PSScriptRoot "pack_sdk.ps1") `
    -SdkVersion $SdkVersion -DistDir $DistDir -OutputDir $OutputDir
$sdkZip = Join-Path $OutputDir "FaceGazeBridge-SDK-$SdkVersion.zip"
if (-not (Test-Path $sdkZip)) { throw "找不到 SDK 包：$sdkZip" }

# CI 没有 VRCFT 安装目录，把运行时压缩包作为 release 资产带出去，后续 tag
# 构建就能直接复用（release.yml 会优先下载它）。
$runtimeZipOut = Join-Path $OutputDir "vrcft-runtime.zip"
$archives = @($setup, $sdkZip)
if ((-not $SkipRuntime) -and (Test-Path $runtimeDest) -and ((Get-ChildItem -Path $runtimeDest -Force | Measure-Object).Count -gt 0)) {
    Compress-Archive -Path (Join-Path $runtimeDest "*") -DestinationPath $runtimeZipOut -Force
    $archives += $runtimeZipOut
}

$sumFile = Join-Path $OutputDir "SHA256SUMS.txt"
$lines = @()
foreach ($file in $archives) {
    $hash = (Get-FileHash $file -Algorithm SHA256).Hash.ToLower()
    $lines += "$hash  $([System.IO.Path]::GetFileName($file))"
}
Set-Content -Path $sumFile -Value $lines -Encoding ascii

Write-Host ""
Write-Host "安装包：$setup（$([math]::Round((Get-Item $setup).Length / 1MB, 1)) MB）"
if (Test-Path $runtimeZipOut) {
    Write-Host "运行时：$runtimeZipOut"
}
Write-Host "SDK：$sdkZip"
Write-Host "校验和：$sumFile"

if ($Publish) {
    $notesPath = Join-Path $OutputDir "release-notes-$Version.md"
    if ($NotesFile) {
        Copy-Item $NotesFile $notesPath -Force
    } else {
        # 发布说明写"自上一版以来的变更"，每次贴同一段固定文字等于没写。
        # tag 还没建时按 HEAD 算，方便先出包后打 tag。
        $end = "HEAD"
        & git rev-parse -q --verify "refs/tags/$tag" | Out-Null
        if ($LASTEXITCODE -eq 0) { $end = $tag }
        $prev = & git describe --tags --abbrev=0 "$end^" 2>$null
        if ($LASTEXITCODE -ne 0 -or -not $prev) { $prev = $null }
        if ($prev) {
            $header  = "## 自 $prev 以来的变更"
            $changes = @(& git log "$prev..$end" --no-merges --pretty=format:"- %s")
            Write-Host "变更范围：$prev..$end（$($changes.Count) 条）"
        } else {
            $header  = "## 本版变更"
            $changes = @(& git log -20 --no-merges --pretty=format:"- %s")
        }
        if (-not $changes -or $changes.Count -eq 0) { $changes = @("- 见提交记录") }
        $lines = @("FaceGaze Bridge $Version", "", $header, "") + $changes + @(
            "",
            "## 安装说明",
            "",
            "- 用户级安装（不需要管理员），内置 VRCFT 模块宿主运行时与 VC++ 运行库",
            "- FaceGazeBridge-SDK-$SdkVersion.zip 是原生模块开发包（ABI 头、文档、示例；SDK 版本与软件版本独立）",
            "- 安装包未签名，首次运行可能被 SmartScreen 拦截；请用 SHA256SUMS.txt 核对文件",
            "- 模块、校准、输出设置保存在 %LOCALAPPDATA%\FaceGazeBridge"
        )
        [System.IO.File]::WriteAllText($notesPath, (($lines -join "`n") + "`n"),
            (New-Object System.Text.UTF8Encoding($false)))
    }

    $assets = @($archives) + @($sumFile)
    & gh release view $tag --json tagName 2>$null | Out-Null
    if ($LASTEXITCODE -eq 0) {
        Write-Host "更新已有 release $tag（draft 状态不变）"
        & gh release upload $tag @assets --clobber
        if ($LASTEXITCODE -ne 0) { throw "gh release upload 失败" }
        & gh release edit $tag --notes-file $notesPath
    } else {
        $createArgs = @($tag) + $assets + @("--draft", "--title", "FaceGaze Bridge $Version", "--notes-file", $notesPath)
        if ($Version -match '-') {
            $createArgs += "--prerelease"
        }
        & gh release create @createArgs
        if ($LASTEXITCODE -ne 0) { throw "gh release create 失败" }
    }
    Write-Host "Release：https://github.com/Aqamoe/FaceGaze-Bridge/releases/tag/$tag"
}
