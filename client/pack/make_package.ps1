# =============================================================================
# 打包脚本：把 build\client.exe 打成可分发到其它电脑的便携包 / 安装包
#
# 用法（PowerShell，在任意目录执行）：
#   powershell -ExecutionPolicy Bypass -File pack\make_package.ps1
#   powershell -ExecutionPolicy Bypass -File pack\make_package.ps1 -Version 1.2.0 -Build -Installer
#
# 参数：
#   -Version    版本号，默认 1.0.0（用于 zip / 安装包文件名）
#   -Build      打包前先跑 build_release.bat 重新编译
#   -Installer  额外用 Inno Setup 6 生成 Setup.exe（未安装则跳过并提示）
#
# 产物：
#   dist\stage\                                      ← 直接拷走就能用的目录
#   dist\VideoMeetingClient-<v>-win64-portable.zip   ← 便携版
#   dist\VideoMeetingClient-<v>-Setup.exe            ← 安装版（需 Inno Setup 6）
#   dist\symbols\client-<v>.map                      ← 内部留存，崩溃 RVA 定位用（不随包分发）
# =============================================================================
param(
    [string]$Version = "1.0.0",
    [switch]$Build,
    [switch]$Installer
)

$ErrorActionPreference = "Stop"

$clientRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$dist       = Join-Path $clientRoot "dist"
$stage      = Join-Path $dist "stage"
$symbols    = Join-Path $dist "symbols"

# dist 目录必须在工程内，避免误删外部路径
if (-not $dist.StartsWith($clientRoot, [StringComparison]::OrdinalIgnoreCase)) {
    throw "dist 路径异常，终止：$dist"
}

function Write-Step([string]$msg) { Write-Host "[打包] $msg" -ForegroundColor Cyan }
function Write-Warn([string]$msg) { Write-Host "[警告] $msg" -ForegroundColor Yellow }
function Write-Ok([string]$msg)   { Write-Host "[通过] $msg" -ForegroundColor Green }

# -----------------------------------------------------------------------------
# 0. 可选：先编译
# -----------------------------------------------------------------------------
if ($Build) {
    $bat = Join-Path $clientRoot "build_release.bat"
    if (-not (Test-Path $bat)) { throw "找不到 build_release.bat：$bat" }
    Write-Step "编译 Release（调用 build_release.bat）..."
    & cmd.exe /c "`"$bat`""
    if ($LASTEXITCODE -ne 0) { throw "编译失败（exit=$LASTEXITCODE）" }
}

# 兼容两种生成器布局：Ninja(build\) / Visual Studio(build\Release\)
$exeCandidates = @(
    (Join-Path $clientRoot "build\Release\client.exe"),
    (Join-Path $clientRoot "build\client.exe")
)
$exe = $exeCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $exe) {
    throw "找不到 client.exe，请先编译：`n  build_release.bat`n  或加 -Build 参数自动编译"
}
Write-Step "使用产物：$exe（$((Get-Item $exe).LastWriteTime)）"

# -----------------------------------------------------------------------------
# 1. 依赖自检：确认没有漏掉的第三方 DLL
#    webrtc / mediasoupclient / ixwebsocket / libc++ / MSVC CRT 都是静态链接，
#    正常情况下导入表里应当只有系统 DLL，本机 System32 找不到的即为漏带依赖。
# -----------------------------------------------------------------------------
function Get-DumpbinPath {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $vs = & $vswhere -latest -products * `
                -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
                -property installationPath 2>$null
        if ($vs) {
            $hit = Get-ChildItem (Join-Path $vs "VC\Tools\MSVC") -Directory -ErrorAction SilentlyContinue |
                   Sort-Object Name -Descending |
                   ForEach-Object { Join-Path $_.FullName "bin\Hostx64\x64\dumpbin.exe" } |
                   Where-Object { Test-Path $_ } |
                   Select-Object -First 1
            if ($hit) { return $hit }
        }
    }
    return $null
}

function Test-ExeDependencies([string]$exePath) {
    $dumpbin = Get-DumpbinPath
    if (-not $dumpbin) {
        Write-Warn "未找到 dumpbin.exe（VS BuildTools 未安装？），跳过导入表检查"
        return $true
    }

    $deps = @()
    foreach ($line in (& $dumpbin /nologo /dependents $exePath)) {
        if ($line -match '^\s+([A-Za-z0-9_\-\.]+\.dll)\s*$') { $deps += $Matches[1] }
    }
    $deps = $deps | Sort-Object -Unique

    $sys32    = Join-Path $env:WINDIR "System32"
    $external = @()
    foreach ($d in $deps) {
        if ($d -match '^(api-ms-|ext-ms-)') { continue }   # API set 虚拟 DLL，不落地成文件
        if (-not (Test-Path (Join-Path $sys32 $d))) { $external += $d }
    }

    Write-Step ("导入表依赖 {0} 个：{1}" -f $deps.Count, ($deps -join ", "))

    $crt = $deps | Where-Object { $_ -match '^(vcruntime|msvcp|ucrtbase|concrt|libc\+\+)' }
    if ($crt) {
        Write-Warn ("检测到动态 CRT 依赖：{0}" -f ($crt -join ", "))
        Write-Warn "目标机需要安装 VC++ 运行库（或把 /MT 静态运行时开关打开后重编）"
    } else {
        Write-Ok "CRT 为静态链接（/MT），目标机无需安装 VC++ 运行库"
    }

    if ($external.Count -gt 0) {
        Write-Warn ("发现非系统 DLL：{0}" -f ($external -join ", "))
        Write-Warn "请手动把这些 DLL 复制进 dist\stage\ 后再分发"
        return $false
    }
    Write-Ok "全部依赖均为 Windows 系统 DLL，单文件即可运行"
    return $true
}

$depsOk = Test-ExeDependencies $exe

# -----------------------------------------------------------------------------
# 2. 生成 dist\stage（便携目录）
# -----------------------------------------------------------------------------
Write-Step "清理并生成 $stage"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Path $stage   -Force | Out-Null
New-Item -ItemType Directory -Path $symbols -Force | Out-Null

Copy-Item $exe (Join-Path $stage "client.exe") -Force

# 崩溃定位用的 map 单独放 symbols\，不进分发包（体积大且含符号信息）
$map = [IO.Path]::ChangeExtension($exe, ".map")
if (Test-Path $map) {
    Copy-Item $map (Join-Path $symbols "client-$Version.map") -Force
}

# 分发用说明（UTF-8 BOM，记事本直接可读）
$readme = @'
视频会议客户端 v__VERSION__
========================================

【运行环境】
  * Windows 10 / 11 64 位
  * 无需安装 VC++ 运行库，无需其它第三方 DLL（单文件即可运行）
  * 硬件编解码依赖显卡驱动（Intel / NVIDIA / AMD），无硬件时自动软件编码

【快速开始】
  1) 双击 client.exe 打开大厅
  2) 服务器地址填 wss://<服务器IP>:4443
  3) 房间号、昵称随意填写，点“加入”
     （地址会被记住，下次自动填好）

【命令行用法】
  client.exe --url wss://192.168.1.10:4443 --room demo --name alice
  client.exe --room demo --auto-join                   直接入会，跳过大厅
  client.exe --url ... --pattern                       无摄像头 / 同机多开第二个实例
  client.exe --url ... --screen --screen-fps 15        入会并共享屏幕
  client.exe --url ... --no-hw                         强制软件编解码（排障用）
  client.exe --url ... --stun stun:IP:3478 --turn turn:IP:3478 ^
             --turn-user 用户名 --turn-pass 密码         跨公网走 TURN

  会中按键：m 静音 | v 摄像头开关 | c 屏幕共享 | r ICE 重启 | s 统计 | q 退出

【配置与日志】
  %APPDATA%\video_meeting\ui_config.json    上次填写的服务器/房间/昵称
  %APPDATA%\video_meeting\client_log.txt    运行日志（排查问题请提供此文件）

【常见问题】
  * 加入超时：确认服务器 4443 端口可达、防火墙/安全组已放行
  * 有画面无声音：检查系统默认录音设备与麦克风权限
  * 跨公网只有一方有画面：服务器需配置 announcedIp，并放行 40000-40100
    UDP/TCP；NAT 严格时需配置 STUN/TURN
  * 杀毒软件拦截：程序未做数字签名，提示时选择“仍要运行”
'@

$readme = $readme.Replace("__VERSION__", $Version)
$readmePath = Join-Path $stage "使用说明.txt"
[IO.File]::WriteAllText($readmePath, $readme, (New-Object System.Text.UTF8Encoding($true)))

Write-Ok "stage 目录就绪：$((Get-ChildItem $stage | Measure-Object).Count) 个文件"

# -----------------------------------------------------------------------------
# 3. 打 zip（便携版）
# -----------------------------------------------------------------------------
$zip = Join-Path $dist ("VideoMeetingClient-{0}-win64-portable.zip" -f $Version)
if (Test-Path $zip) { Remove-Item $zip -Force }
Write-Step "生成便携 zip..."
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip -CompressionLevel Optimal
Write-Ok ("便携包：{0}（{1:N1} MB）" -f $zip, ((Get-Item $zip).Length / 1MB))

# -----------------------------------------------------------------------------
# 4. 可选：Inno Setup 安装包
# -----------------------------------------------------------------------------
if ($Installer) {
    $isccCandidates = @(
        (Join-Path $env:LOCALAPPDATA        "Programs\Inno Setup 6\ISCC.exe"),   # winget 用户级安装
        (Join-Path ${env:ProgramFiles(x86)} "Inno Setup 6\ISCC.exe"),
        (Join-Path $env:ProgramFiles        "Inno Setup 6\ISCC.exe")
    )
    $iscc = $isccCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1

    if (-not $iscc) {
        Write-Warn "未安装 Inno Setup 6，跳过 Setup.exe"
        Write-Warn "安装后重跑即可：winget install -e --id JRSoftware.InnoSetup"
    } else {
        # Inno 的 VersionInfoVersion 必须是四段数字，不足补 0
        $parts = @($Version.Split('.') + @("0", "0", "0", "0"))
        $v4    = ($parts[0..3] -join '.')

        Write-Step "生成安装包（ISCC $iscc）..."
        $iss = Join-Path $PSScriptRoot "installer.iss"
        & $iscc "/DMyAppVersion=$Version" "/DMyAppVersion4=$v4" $iss
        if ($LASTEXITCODE -ne 0) { throw "ISCC 编译失败（exit=$LASTEXITCODE）" }

        $setup = Join-Path $dist ("VideoMeetingClient-{0}-Setup.exe" -f $Version)
        if (Test-Path $setup) {
            Write-Ok ("安装包：{0}（{1:N1} MB）" -f $setup, ((Get-Item $setup).Length / 1MB))
        }
    }
}

Write-Host ""
Write-Ok "打包完成，产物在：$dist"
if (-not $depsOk) {
    Write-Warn "注意：存在未打包的第三方 DLL，分发前请补齐（见上方警告）"
}
