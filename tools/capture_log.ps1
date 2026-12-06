# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

<#
.SYNOPSIS
    把设备串口日志实时抓到文件（定位刷屏/拖影问题时用）。

.DESCRIPTION
    设备是 USB-Serial-JTAG，波特率只是摆设（CDC 不看这个值），这里仍按 921600 打开。
    **不要打开 DTR/RTS**：S3 的 USB-JTAG 上这两根线会触发复位/进下载模式。
    脚本不改这两根线的状态。

    日志按原样落盘（ESP-IDF 自己带 `I (12345) tag:` 时间戳），屏幕上也实时回显：
        E ( / failed / error      → 红
        W ( / trace:              → 黄
    结束时打印行数、E/W 统计和关键字命中数，方便直接判断要不要深挖。

.PARAMETER Port
    串口，默认 COM3。

.PARAMETER Baud
    默认 921600（USB-JTAG 下无效，仅占位）。

.PARAMETER Seconds
    抓多少秒后自动停；0 = 一直抓到 Ctrl+C。

.PARAMETER OutFile
    输出文件；默认 <esp32_fleet>\logs\<app>-<yyyyMMdd-HHmmss>.log。

.PARAMETER Send
    打开串口后先发一个字符串。给 components/screen_dump 发 's' 就能把当前这一帧
    dump 进日志，再用 tools/shot.py --from-log 解成 PNG。

.PARAMETER SendDelayMs
    发送前先等多少毫秒（等 app 启动/界面稳定）。

.PARAMETER Quiet
    只写文件，不回显。

.EXAMPLE
    # 先跑脚本，再从 selector 里点选安装 game（这样能抓到启动全过程）
    .\capture_log.ps1 -Seconds 40

.EXAMPLE
    # 一直抓，手动 Ctrl+C
    .\capture_log.ps1

.EXAMPLE
    # 抓完分析
    .\log_summary.ps1 -Path ..\logs\game-20261129-101500.log
#>
param(
    [string]$Port = "COM3",
    [int]$Baud = 921600,
    [int]$Seconds = 0,
    [string]$OutFile = "",
    [string]$Send = "",
    [int]$SendDelayMs = 0,
    [switch]$Quiet
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($OutFile)) {
    $dir = Join-Path $root "logs"
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
    $OutFile = Join-Path $dir ("game-" + (Get-Date -Format "yyyyMMdd-HHmmss") + ".log")
}

$available = [System.IO.Ports.SerialPort]::GetPortNames()
if ($available -notcontains $Port) {
    Write-Host "找不到串口 $Port。当前可用：$($available -join ', ')" -ForegroundColor Red
    exit 1
}

# 注意：这里的枚举值要先落成变量，直接写在 New-Object 的位置参数里会被解析坏
$parity = [System.IO.Ports.Parity]::None
$stopBits = [System.IO.Ports.StopBits]::One
$sp = New-Object System.IO.Ports.SerialPort -ArgumentList @($Port, $Baud, $parity, 8, $stopBits)
$sp.ReadTimeout = 500
# 截图时一帧要吐 580KB base64，默认 4KB 的读缓冲一下就被冲爆
$sp.ReadBufferSize = 65536
$sp.NewLine = "`n"
$sp.DtrEnable = $false
$sp.RtsEnable = $false

try {
    $sp.Open()
} catch {
    Write-Host "打不开 $Port：$($_.Exception.Message)" -ForegroundColor Red
    Write-Host "串口被别的程序占用时也会这样（idf.py monitor / 串口助手先关掉）。" -ForegroundColor DarkGray
    exit 1
}

$sw = [System.IO.StreamWriter]::new($OutFile, $false, (New-Object System.Text.UTF8Encoding $false))
$sw.AutoFlush = $true

$lines = 0
$errors = 0
$warns = 0
$traces = 0
$deadline = if ($Seconds -gt 0) { (Get-Date).AddSeconds($Seconds) } else { [datetime]::MaxValue }

Write-Host "串口   : $Port @ $Baud" -ForegroundColor Cyan
Write-Host "输出   : $OutFile" -ForegroundColor Cyan
Write-Host "时长   : $(if ($Seconds -gt 0) { "$Seconds 秒" } else { 'Ctrl+C 结束' })" -ForegroundColor Cyan

if (-not [string]::IsNullOrEmpty($Send)) {
    if ($SendDelayMs -gt 0) { Start-Sleep -Milliseconds $SendDelayMs }
    # 固件按行解析手势命令（c X Y / d X Y DX DY N），补一个换行；
    # 单独的 "s" 是逐字符识别的，多一个换行也无害
    $payload = if ($Send.EndsWith("`n")) { $Send } else { $Send + "`n" }
    $sp.Write($payload)
    Write-Host "已发送 : $($Send.TrimEnd())" -ForegroundColor Cyan
}

Write-Host ""

try {
    while ((Get-Date) -lt $deadline) {
        try {
            $line = $sp.ReadLine()
        } catch [System.TimeoutException] {
            continue
        }

        $line = $line.TrimEnd("`r")
        $lines++
        $sw.WriteLine($line)

        $isError = ($line -match '\bE \(' -or $line -match 'failed' -or $line -match '\berror\b')
        $isWarn = ($line -match '\bW \(')
        if ($isError) { $errors++ }
        elseif ($isWarn) { $warns++ }
        if ($line -match '\btrace:') { $traces++ }

        if (-not $Quiet) {
            if ($isError) {
                Write-Host $line -ForegroundColor Red
            } elseif ($isWarn -or $line -match '\btrace:') {
                Write-Host $line -ForegroundColor Yellow
            } else {
                Write-Host $line
            }
        }
    }
} finally {
    $sw.Flush()
    $sw.Close()
    if ($sp.IsOpen) { $sp.Close() }
    $sp.Dispose()

    Write-Host ""
    Write-Host ("抓完：{0} 行，E {1} 行，W {2} 行，trace {3} 行" -f $lines, $errors, $warns, $traces) -ForegroundColor Cyan
    Write-Host "文件：$OutFile" -ForegroundColor Cyan
    if ($errors -gt 0) {
        Write-Host "有错误行：先看 .\log_summary.ps1 -Path `"$OutFile`" 里的「关键字命中」段。" -ForegroundColor Yellow
    }
}
