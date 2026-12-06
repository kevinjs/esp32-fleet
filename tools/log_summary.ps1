# SPDX-FileCopyrightText: 2026 Calvin
# SPDX-License-Identifier: MIT

<#
.SYNOPSIS
    汇总一份 ESP-IDF 串口日志（配合 capture_log.ps1 用）。

.DESCRIPTION
    不用逐行看日志，直接给结论：
      - 行数、时间跨度、各级别（E/W/I/D）条数；
      - E/W 按 tag 分组计数（哪个模块在报错）；
      - 关键字命中：刷屏失败、内存不足、看门狗、trace 探针结果；
      - trace 探针的走势（covered / miss / white 的最终值）；
      - 尾部若干行。

.PARAMETER Path
    日志文件，capture_log.ps1 生成的 .log。

.PARAMETER Tail
    最后回显多少行，默认 30。

.EXAMPLE
    .\log_summary.ps1 -Path ..\logs\game-20261129-101500.log
#>
param(
    [Parameter(Mandatory = $true)][string]$Path,
    [int]$Tail = 30
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $Path)) {
    Write-Host "文件不存在：$Path" -ForegroundColor Red
    exit 1
}

$lines = Get-Content -LiteralPath $Path
$total = $lines.Count
$rx = '^([EWIDV]) \((\d+)\) ([^:]+): (.*)$'

$levels = @{}
$errByTag = @{}
$warnByTag = @{}
$firstTick = $null
$lastTick = $null

foreach ($line in $lines) {
    $m = [regex]::Match($line, $rx)
    if (-not $m.Success) { continue }

    $lv = $m.Groups[1].Value
    $tick = [int64]$m.Groups[2].Value
    $tag = $m.Groups[3].Value.Trim()

    if ($null -eq $firstTick) { $firstTick = $tick }
    $lastTick = $tick

    if ($levels.ContainsKey($lv)) { $levels[$lv]++ } else { $levels[$lv] = 1 }

    if ($lv -eq 'E') { if ($errByTag.ContainsKey($tag)) { $errByTag[$tag]++ } else { $errByTag[$tag] = 1 } }
    if ($lv -eq 'W') { if ($warnByTag.ContainsKey($tag)) { $warnByTag[$tag]++ } else { $warnByTag[$tag] = 1 } }
}

Write-Host "== 概况 ==" -ForegroundColor Cyan
Write-Host ("文件    : {0}" -f (Resolve-Path -LiteralPath $Path))
Write-Host ("大小    : {0:N1} KB" -f ((Get-Item -LiteralPath $Path).Length / 1KB))
Write-Host ("行数    : {0}" -f $total)
if ($null -ne $firstTick) {
    Write-Host ("覆盖    : {0:N1} s（tick {1} → {2}）" -f (($lastTick - $firstTick) / 1000.0), $firstTick, $lastTick)
}
$lvText = @()
foreach ($k in 'E', 'W', 'I', 'D', 'V') {
    if ($levels.ContainsKey($k)) { $lvText += ("{0} {1}" -f $k, $levels[$k]) }
}
Write-Host ("级别    : {0}" -f ($lvText -join '，'))
Write-Host ""

if ($errByTag.Count -gt 0 -or $warnByTag.Count -gt 0) {
    Write-Host "== E/W 按 tag ==" -ForegroundColor Cyan
    foreach ($k in ($errByTag.Keys | Sort-Object { -$errByTag[$_] })) {
        Write-Host ("E  {0,-24} {1}" -f $k, $errByTag[$k]) -ForegroundColor Red
    }
    foreach ($k in ($warnByTag.Keys | Sort-Object { -$warnByTag[$_] })) {
        Write-Host ("W  {0,-24} {1}" -f $k, $warnByTag[$k]) -ForegroundColor Yellow
    }
    Write-Host ""
}

# ---- 关键字 ----
$patterns = [ordered]@{
    '刷屏失败'   = 'Draw bitmap failed|send command failed|send color data failed|Blit failed'
    '内存不足'   = 'no mem|ESP_ERR_NO_MEM|Failed to allocate'
    '超时/看门狗' = 'timeout|Timeout|watchdog|WDT'
    'FS/分区'    = 'SPIFFS|spiffs|partition|mount'
    'trace 探针' = '\btrace:'
}

Write-Host "== 关键字命中 ==" -ForegroundColor Cyan
foreach ($name in $patterns.Keys) {
    $hits = $lines | Select-String -Pattern $patterns[$name] -CaseSensitive:$false
    $cnt = @($hits).Count
    $color = if ($cnt -gt 0) { 'Yellow' } else { 'DarkGray' }
    Write-Host ("{0,-12} {1}" -f $name, $cnt) -ForegroundColor $color
    if ($cnt -gt 0 -and $cnt -le 5) {
        foreach ($h in $hits) { Write-Host ("    " + $h.Line.Trim()) -ForegroundColor DarkGray }
    }
}
Write-Host ""

# ---- trace 探针走势 ----
$traceLines = $lines | Select-String -Pattern 'trace:' | ForEach-Object { $_.Line }
$statLines = @($traceLines | Where-Object { $_ -match 'covered=' })
if (@($traceLines).Count -gt 0) {
    Write-Host "== trace 探针 ==" -ForegroundColor Cyan
    Write-Host ("最后一行: {0}" -f $traceLines[-1].Trim())
    if ($statLines.Count -eq 0) {
        Write-Host "还没有 covered= 汇总行（探针刚装或没跑起来）。" -ForegroundColor Yellow
    }
}
if ($statLines.Count -gt 0) {
    $m = [regex]::Match($statLines[-1], 'covered=(\d+) miss=(\d+) white=(\d+) reject=(\d+)')
    if ($m.Success) {
        $covered = [int]$m.Groups[1].Value
        $miss = [int]$m.Groups[2].Value
        $white = [int]$m.Groups[3].Value
        $reject = [int]$m.Groups[4].Value
        Write-Host ""
        Write-Host ("  covered {0}  旧位置被完整刷过" -f $covered)
        Write-Host ("  miss    {0}  300ms 内没有任何 flush 覆盖旧位置" -f $miss)
        Write-Host ("  white   {0}  刷过但落下去的像素还是白球（画出来就已经是残留）" -f $white)
        Write-Host ("  reject  {0}  位移太小/被新球盖住，样本作废" -f $reject)
        Write-Host ""
        if ($miss -gt 0) {
            Write-Host "  结论：旧位置没进 flush 列表 → 标脏/合并的问题。" -ForegroundColor Yellow
        } elseif ($white -gt 0) {
            Write-Host "  结论：旧位置刷过了，但刷进去的像素里球还在 → 渲染时机/对象位置的问题。" -ForegroundColor Yellow
        } elseif ($covered -gt 0) {
            Write-Host "  结论：旧位置都被完整刷过、像素也不是球 → 问题在面板侧（时序/窗口/驱动）。" -ForegroundColor Yellow
        }
    }
    $notFlushed = $lines | Select-String -Pattern '没被任何 flush 覆盖'
    if (@($notFlushed).Count -gt 0) {
        Write-Host ""
        Write-Host ("没被覆盖的样本（前 5 条）：") -ForegroundColor Yellow
        @($notFlushed)[0..([Math]::Min(4, @($notFlushed).Count - 1))] | ForEach-Object {
            Write-Host ("    " + $_.Line.Trim()) -ForegroundColor DarkGray
        }
    }
    Write-Host ""
}

Write-Host ("== 最后 {0} 行 ==" -f $Tail) -ForegroundColor Cyan
$start = [Math]::Max(0, $total - $Tail)
$lines[$start..($total - 1)] | ForEach-Object { Write-Host $_ }
