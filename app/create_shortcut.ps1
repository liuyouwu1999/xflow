param(
    [Parameter(Mandatory = $true)][string]$Target,
    [Parameter(Mandatory = $true)][string]$WorkDir,
    [string]$Icon = ''
)

$desktop = [Environment]::GetFolderPath('Desktop')
if (-not $desktop) { exit 0 }
$lnk = Join-Path $desktop 'XFlow.lnk'
$shell = New-Object -ComObject WScript.Shell
if (Test-Path -LiteralPath $lnk) {
    $existing = $shell.CreateShortcut($lnk)
    if ($existing.TargetPath -ieq $Target -and $existing.WorkingDirectory -ieq $WorkDir) { exit 0 }
}

$sc = $shell.CreateShortcut($lnk)
$sc.TargetPath = $Target
$sc.WorkingDirectory = $WorkDir
if ($Icon) { $sc.IconLocation = $Icon }
$sc.Description = 'XFlow for XStreaming'
$sc.Save()
exit 0
