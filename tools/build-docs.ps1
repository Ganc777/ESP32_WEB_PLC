<#
.SYNOPSIS
    Собирает автономную демо-страницу docs\index.html.

.DESCRIPTION
    Объединяет исходники из web\src (те же, что у прошивки) с эмулятором
    web\src\05-mock.js. Получается один самодостаточный HTML-файл без
    обращения к серверу: платы нет, все /api/* отвечает локальная симуляция.

    В прошивку 05-mock.js НЕ попадает — его знает только этот скрипт.

    Выход: docs\index.html (UTF-8 без BOM, LF).
#>
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
$src = Join-Path $project 'web\src'
$docs = Join-Path $project 'docs'
$out = Join-Path $docs 'index.html'

if (-not (Test-Path -LiteralPath $docs)) {
    New-Item -ItemType Directory -Path $docs | Out-Null
}

$parts = @(
    '00-head.html'
    '01-style.css'
    '02-shell.html'
    '90-script-open.html'
    '05-logic-demo.js'
    '05-mock.js'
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

$utf8 = [System.Text.UTF8Encoding]::new($false)
$html = $sb.ToString()
# В автономном демо нет HTTP-сервера платы: встраиваем распиновку (data:URL),
# иначе на вкладке «Пины» картинка /assets/pinout-v2.jpg не отображается.
$pinout = Join-Path $project 'main\pinout.jpg'
if (Test-Path -LiteralPath $pinout) {
    $b64 = [Convert]::ToBase64String([System.IO.File]::ReadAllBytes($pinout))
$html = $html.Replace('data-src="/assets/pinout-v2.jpg"', 'data-src="data:image/jpeg;base64,' + $b64 + '"')
}
# В демо нет HTTP-маршрута /assets/donate-qr.png: QR для поддержки в сайдбаре
# тоже встраиваем как data:URL, как и распиновку.
$donateQr = Join-Path $project 'main\donate-qr.png'
if (Test-Path -LiteralPath $donateQr) {
    $b64 = [Convert]::ToBase64String([System.IO.File]::ReadAllBytes($donateQr))
    $html = $html.Replace('src="/assets/donate-qr.png"', 'src="data:image/png;base64,' + $b64 + '"')
}
[System.IO.File]::WriteAllText($out, $html, $utf8)

Write-Host ("docs: {0:N1} KB -> {1}" -f ((Get-Item -LiteralPath $out).Length / 1KB), $out) -ForegroundColor Green
