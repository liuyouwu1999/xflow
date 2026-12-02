# XFlow (XStreaming enhancement) bootstrap. ASCII-only for PS 5.1 / GBK safety.
# Called by xflow.exe (hidden; XSTREAMING_SILENT=1 -> errors as MessageBox)
# or by xflow.cmd (console; errors echoed, pause handled by the shim).
# All app detection / picker / error-UI logic lives here; cmd is never in the launch chain.
param([string]$App = '')

$ErrorActionPreference = 'Stop'

$root = Split-Path -Path $PSScriptRoot -Parent
$engine = Join-Path $root 'xstreaming-engine.exe'
$node = Join-Path $root 'runtime\node.exe'
$launch = Join-Path $root 'app\launch.mjs'
$psExe = Join-Path $PSHOME 'powershell.exe'
$silent = ($env:XSTREAMING_SILENT -eq '1')

function Fail([string]$message, [int]$code = 2) {
    if ($silent) {
        Add-Type -AssemblyName System.Windows.Forms
        [void][System.Windows.Forms.MessageBox]::Show(
            $message, 'XFlow for XStreaming',
            [System.Windows.Forms.MessageBoxButtons]::OK,
            [System.Windows.Forms.MessageBoxIcon]::Error)
    } else {
        Write-Host ''
        Write-Host "[xs] $message"
    }
    exit $code
}

foreach ($need in @($engine, $node, $launch)) {
    if (-not (Test-Path -LiteralPath $need)) {
        Fail 'The package is incomplete. Extract the whole zip again (need xstreaming-engine.exe, runtime\node.exe, app\launch.mjs).'
    }
}

# Desktop shortcut points at the GUI exe, so double-clicking it never shows a console.
$entry = Join-Path $root 'xflow.exe'
if (Test-Path -LiteralPath $entry) {
    & $psExe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'create_shortcut.ps1') -Target $entry -WorkDir $root -Icon ($entry + ',0') | Out-Null
}

$appPath = $App
if (-not $appPath -and $env:XSTREAMING_APP) { $appPath = $env:XSTREAMING_APP }

# Bundled full package: use it and never ask for another exe.
$bundled = Join-Path $root 'XStreaming\XStreaming.exe'
if (-not $appPath) {
    if (Test-Path -LiteralPath $bundled) {
        $appPath = $bundled
    } elseif (Test-Path -LiteralPath (Join-Path $root 'XStreaming')) {
        Fail 'The full package is incomplete: XStreaming\XStreaming.exe is missing. Extract the whole zip again.'
    }
}

# Remembered path from a previous run (kept across updates).
$appPathFile = Join-Path $root 'app-path.txt'
if (-not $appPath -and (Test-Path -LiteralPath $appPathFile)) {
    $saved = Get-Content -LiteralPath $appPathFile -First 1 -ErrorAction SilentlyContinue
    if ($saved) { $appPath = ([string]$saved).Trim() }
}

# Common install locations.
if (-not $appPath) {
    $pf86 = ${env:ProgramFiles(x86)}
    $candidates = @()
    if ($env:LOCALAPPDATA) { $candidates += (Join-Path $env:LOCALAPPDATA 'Programs\XStreaming\XStreaming.exe') }
    if ($env:ProgramFiles) { $candidates += (Join-Path $env:ProgramFiles 'XStreaming\XStreaming.exe') }
    if ($pf86) { $candidates += (Join-Path $pf86 'XStreaming\XStreaming.exe') }
    foreach ($base in $candidates) {
        if (Test-Path -LiteralPath $base) { $appPath = $base; break }
    }
}

# Stale saved path: drop it and ask again.
if ($appPath -and -not (Test-Path -LiteralPath $appPath)) {
    if (-not $silent) { Write-Host '[xs] The saved XStreaming path no longer exists. Please pick it again.' }
    Remove-Item -LiteralPath $appPathFile -ErrorAction SilentlyContinue
    $appPath = ''
}

# Path of a running XStreaming process (no hard-coded personal path).
if (-not $appPath) {
    $proc = Get-Process -Name 'XStreaming' -ErrorAction SilentlyContinue |
        Where-Object { $_.MainWindowHandle -ne 0 } |
        Select-Object -First 1
    if ($proc -and $proc.Path) { $appPath = $proc.Path }
}

if (-not $appPath) {
    if (-not $silent) { Write-Host '[xs] XStreaming.exe was not auto-detected. Opening a file picker...' }
    $picked = & $psExe -NoProfile -STA -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'pick_app.ps1')
    if ($picked) {
        $appPath = ([string]$picked).Trim()
        Set-Content -LiteralPath $appPathFile -Value $appPath -Encoding UTF8
    }
}

if ($appPath) {
    if (-not (Test-Path -LiteralPath $appPath)) {
        Fail 'The selected XStreaming.exe no longer exists. Delete app-path.txt and pick it again.'
    }
    & $node $launch --app $appPath --engine $engine
} else {
    if (-not (Get-Process -Name 'XStreaming' -ErrorAction SilentlyContinue)) {
        Fail 'XStreaming is not running and no path was given. Start XStreaming first, or run this again and pick XStreaming.exe.'
    }
    & $node $launch --engine $engine
}

$code = $LASTEXITCODE
if ($code -ne 0) {
    $logHint = Join-Path $env:LOCALAPPDATA 'xflow\logs\launcher.log'
    if ($code -eq 3) {
        Fail 'Another launcher is already running. If you just closed the app, it may linger a few seconds - wait a moment and double-click again.' 3
    }
    if ($code -eq 4) {
        Fail 'The debug port failed its ownership check: another program took the port the app was using. Close the other program (or restart XStreaming via this shortcut) and try again.' 4
    }
    $reason = ''
    if (Test-Path -LiteralPath $logHint) {
        $tail = Get-Content -LiteralPath $logHint -Tail 6 -ErrorAction SilentlyContinue
        $reasonLine = $tail | Where-Object { $_.StartsWith('[xs-launcher]') } | Select-Object -Last 1
        if ($reasonLine) {
            $t = ([string]$reasonLine).Trim()
            if ($t.Length -gt 180) { $t = $t.Substring(0, 180) }
            $reason = "`n`n" + $t
        }
    }
    Fail ("Launcher exited with code $code. See the log: $logHint" + $reason) $code
}
exit 0
