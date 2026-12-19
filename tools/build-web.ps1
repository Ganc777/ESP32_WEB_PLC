<#
.SYNOPSIS
    Builds the dashboard page into main\web_app.html.gz.

.DESCRIPTION
    Joins the sources in web\src in a fixed order and gzips the result. The
    firmware embeds that file, so the page costs flash instead of RAM.

    Order matters: it is the order of the <script> and <style> blocks in the
    page, from the head shell to the boot call at the end.

    The output is written with no BOM and with LF line ends.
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
# Take the bytes before disposing the stream: reading $ms.Length afterwards
# returned 0 and the report always said "(0%)".
$gzBytes = $ms.ToArray()
[System.IO.File]::WriteAllBytes($outGz, $gzBytes)
$ms.Dispose()

$ratio = 100.0 * $gzBytes.Length / $raw.Length

if (-not $KeepUncompressed) {
    # The page is embedded gzipped only; keep the sources as the truth.
    Remove-Item -LiteralPath $outHtml -Force
}

Write-Host ("dashboard: {0:N1} KB raw -> {1:N1} KB gzip ({2:N0}%)" -f ($raw.Length / 1KB), ($gzBytes.Length / 1KB), $ratio) -ForegroundColor Green
