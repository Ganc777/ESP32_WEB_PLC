<#
.SYNOPSIS
    Собирает страницу панели в main\web_app.html.gz.

.DESCRIPTION
    Объединяет исходники из web\src в фиксированном порядке и сжимает результат gzip. Прошивка
    встраивает этот файл, поэтому страница расходует флеш-память, а не RAM.

    Порядок важен: это порядок блоков <script> и <style> на
    странице, от оболочки в head до вызова загрузки в конце.

    Результат записывается без BOM и с переводами строк LF.
#>
[CmdletBinding()]
param(
    [switch]$KeepUncompressed
)

$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
$src = Join-Path $project 'web\src'
$outHtml = Join-Path $project 'main\web_app.html'
$outGz = Join-Path $project 'main\web_app.html.gz'

$parts = @(
    '00-head.html'
    '01-style.css'
    '02-shell.html'
    '90-script-open.html'
    '10-core.js'
    '11-system.js'
    '12-bluetooth.js'
    '14-settings.js'
    '15-sim.js'
    '16-gpio.js'
    '17-logic.js'
    '18-notify.js'
    '19-backup.js'
    '13-boot.js'
    '99-tail.html'
)

$sb = [System.Text.StringBuilder]::new()
foreach ($p in $parts) {
    $path = Join-Path $src $p
    if (-not (Test-Path -LiteralPath $path)) { throw "Missing page source: $path" }
    $text = [System.IO.File]::ReadAllText($path)
    $text = $text -replace "`r`n", "`n"
    [void]$sb.Append($text.TrimEnd("`n"))
    [void]$sb.Append("`n")
}

$html = $sb.ToString()
$utf8 = [System.Text.UTF8Encoding]::new($false)
[System.IO.File]::WriteAllText($outHtml, $html, $utf8)

$raw = [System.IO.File]::ReadAllBytes($outHtml)
$ms = [System.IO.MemoryStream]::new()
$gz = [System.IO.Compression.GZipStream]::new($ms, [System.IO.Compression.CompressionLevel]::Optimal, $true)
$gz.Write($raw, 0, $raw.Length)
$gz.Dispose()
# Берём байты до освобождения потока: чтение $ms.Length после этого
# возвращало 0, и отчёт всегда показывал "(0%)".
$gzBytes = $ms.ToArray()
[System.IO.File]::WriteAllBytes($outGz, $gzBytes)
$ms.Dispose()

$ratio = 100.0 * $gzBytes.Length / $raw.Length

if (-not $KeepUncompressed) {
    # Страница встраивается только в gzip-сжатом виде; истиной остаются исходники.
    Remove-Item -LiteralPath $outHtml -Force
}

Write-Host ("dashboard: {0:N1} KB raw -> {1:N1} KB gzip ({2:N0}%)" -f ($raw.Length / 1KB), ($gzBytes.Length / 1KB), $ratio) -ForegroundColor Green
