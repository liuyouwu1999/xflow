param(
  [string]$RequestFile,
  [switch]$Recover,
  [switch]$DryRun,
  [switch]$TestFailAtSwap,
  [string]$InstallDir,
  [string]$BackupDir,
  [string]$StatePath,
  [string]$LogPath
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

function Fail([string]$msg) {
  throw $msg
}

function Write-Utf8NoBom([string]$path, [string]$text) {
  $dir = [IO.Path]::GetDirectoryName($path)
  if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
  [IO.File]::WriteAllText($path, $text, (New-Object System.Text.UTF8Encoding($false)))
}

function Get-Sha256([string]$path) {
  $sha = [System.Security.Cryptography.SHA256]::Create()
  $fs = [IO.File]::OpenRead($path)
  try { $bytes = $sha.ComputeHash($fs) } finally { $fs.Dispose(); $sha.Dispose() }
  return [BitConverter]::ToString($bytes).Replace('-', '').ToLowerInvariant()
}

function Redact([string]$text) {
  $t = $text -replace '(?i)[A-Z]:\\[^\s"''<>|]+', '<path>'
  $t = $t -replace '(?i)\\\\[^\s"''<>|]+', '<path>'
  return $t
}

$req = $null
if (-not $Recover) {
  if (-not $RequestFile -or -not (Test-Path -LiteralPath $RequestFile)) { exit 2 }
  $req = Get-Content -Raw -LiteralPath $RequestFile | ConvertFrom-Json
  $installDir = [IO.Path]::GetFullPath([string]$req.installDir)
  $zipPath = [IO.Path]::GetFullPath([string]$req.zipPath)
  $expected = ([string]$req.expectedSha256).ToLowerInvariant()
  $newVersion = [string]$req.version
  $oldVersion = [string]$req.oldVersion
  $statePath = [string]$req.statePath
  $backupRoot = [string]$req.backupDir
  $logPath = [string]$req.logPath
  $launcherCmd = [string]$req.launcherCmd
  $appExe = [string]$req.appExe
  $requestId = [string]$req.requestId
  $dryRun = $DryRun -or ([bool]$req.dryRun)
} else {
  if (-not $InstallDir) { exit 2 }
  $installDir = [IO.Path]::GetFullPath($InstallDir)
  $statePath = $StatePath
  $logPath = $LogPath
  if (-not $logPath) { $logPath = Join-Path $installDir 'update.log' }
  $zipPath = ''
  $expected = ''
  $newVersion = ''
  $oldVersion = ''
  $backupRoot = ''
  $launcherCmd = ''
  $appExe = ''
  $requestId = 'recover'
  $dryRun = $false
}

function Log([string]$msg) {
  $line = ('[{0}] {1}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $msg)
  $prev = ''
  if (Test-Path -LiteralPath $logPath) { $prev = Get-Content -Raw -LiteralPath $logPath }
  Write-Utf8NoBom $logPath ($prev + $line + "`r`n")
}

function Read-State {
  if (Test-Path -LiteralPath $statePath) {
    try { return Get-Content -Raw -LiteralPath $statePath | ConvertFrom-Json } catch { return [pscustomobject]@{} }
  }
  return [pscustomobject]@{}
}

function Write-State([string]$phase, [string]$backupDir, [bool]$clearPending) {
  $obj = Read-State
  if ($clearPending) {
    $obj | Add-Member -NotePropertyName pending -NotePropertyValue $null -Force
    $obj | Add-Member -NotePropertyName download -NotePropertyValue $null -Force
  }
  if ($null -eq $backupDir -or $backupDir -eq '') {
    $obj | Add-Member -NotePropertyName apply -NotePropertyValue $null -Force
  } else {
    $apply = [pscustomobject]@{
      phase = $phase
      requestId = $requestId
      backupDir = $backupDir
    }
    $obj | Add-Member -NotePropertyName apply -NotePropertyValue $apply -Force
  }
  $json = $obj | ConvertTo-Json -Depth 12
  Write-Utf8NoBom $statePath $json
}

function Start-AppAndLauncher {
  # The updater never starts the app itself (the old version hard-coded
  # --remote-debugging-port=9222 here, which broke the dynamic-port scheme).
  # launch.mjs verifies ownership and spawns the app with a dynamic port -
  # port decisions live in exactly one place.
  if (-not ($appExe -and (Test-Path -LiteralPath $appExe))) {
    if (Test-Path -LiteralPath (Join-Path $installDir 'XStreaming\XStreaming.exe')) {
      $appExe = Join-Path $installDir 'XStreaming\XStreaming.exe'
    }
  }
  if (Test-Path -LiteralPath $launcherCmd) {
    Log 'starting launcher'
    if ($appExe -and (Test-Path -LiteralPath $appExe)) {
      Start-Process -FilePath $launcherCmd -ArgumentList ('"' + $appExe + '"') -WorkingDirectory $installDir -WindowStyle Hidden | Out-Null
    } else {
      Start-Process -FilePath $launcherCmd -WorkingDirectory $installDir -WindowStyle Hidden | Out-Null
    }
  } else {
    Log 'launcher missing'
  }
}

function Restore-Backup([string]$backupDir) {
  Log 'restoring backup'
  if (-not (Test-Path -LiteralPath $backupDir)) { Fail 'rollback: backup dir missing' }
  $known = @('xflow.exe', 'xstreaming-engine.exe', 'xflow.cmd', 'VERSION.txt', 'README.md', 'LICENSE',
    'THIRD_PARTY_NOTICES.md', 'app', 'runtime', 'updater', 'docs', 'ai')
  foreach ($name in $known) {
    $p = Join-Path $installDir $name
    if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
  }
  foreach ($name in $known) {
    $src = Join-Path $backupDir $name
    if (-not (Test-Path -LiteralPath $src)) { continue }
    $dst = Join-Path $installDir $name
    Copy-Item -LiteralPath $src -Destination $dst -Recurse -Force
  }
  Log 'backup restored'
}

if ($Recover) {
  try {
    $st = Read-State
    $bd = [string]$BackupDir
    if (-not $bd -and $st.apply) { $bd = [string]$st.apply.backupDir }
    if (-not $bd -or -not (Test-Path -LiteralPath $bd)) {
      if ($st.apply) { Log 'recover: apply state present but backup missing'; exit 1 }
      Log 'recover: nothing to do'
      exit 0
    }
    Log 'recover: restoring backup'
    Restore-Backup $bd
    Write-State 'done' $null $false
    Log 'recover: done'
    exit 0
  } catch {
    try { Log ('recover failed: ' + (Redact $_.Exception.Message)) } catch { }
    exit 1
  }
}

$staging = $null
$backupDir = $null
try {
  Log "update start: $oldVersion -> $newVersion (request $requestId)"
  if (-not (Test-Path -LiteralPath $installDir)) { Fail 'install dir missing' }
  if (-not (Test-Path -LiteralPath $zipPath)) { Fail 'package missing' }

  # Wait for the launcher (it holds runtime/node.exe); the engine is ours and is stopped after 10s.
  $launcherPid = 0
  [void][int]::TryParse([string]$req.launcherPid, [ref]$launcherPid)
  if ($launcherPid -gt 0) {
    $lp = Get-Process -Id $launcherPid -ErrorAction SilentlyContinue
    if ($lp) {
      Log "waiting for launcher pid $launcherPid"
      if (-not $lp.WaitForExit(60000)) { Fail 'launcher did not exit within 60s; update aborted (file locked)' }
    }
  }
  $enginePid = 0
  [void][int]::TryParse([string]$req.enginePid, [ref]$enginePid)
  if ($enginePid -gt 0) {
    $ep = Get-Process -Id $enginePid -ErrorAction SilentlyContinue
    if ($ep) {
      if (-not $ep.WaitForExit(10000)) {
        $ep2 = Get-Process -Id $enginePid -ErrorAction SilentlyContinue
        if ($ep2 -and $ep2.ProcessName -like 'xstreaming-engine*') {
          Log "engine pid $enginePid still alive; stopping engine only"
          Stop-Process -Id $enginePid -Force
        }
      }
    }
  }

  $actual = Get-Sha256 $zipPath
  if ($actual -ne $expected) { Fail "zip SHA-256 mismatch: $actual" }
  Log 'zip hash ok'

  $staging = Join-Path $installDir ('.staging-' + $requestId)
  if (Test-Path -LiteralPath $staging) { Remove-Item -LiteralPath $staging -Recurse -Force }
  New-Item -ItemType Directory -Force -Path $staging | Out-Null

  Add-Type -AssemblyName System.IO.Compression.FileSystem
  $zip = [IO.Compression.ZipFile]::OpenRead($zipPath)
  try {
    $root = [IO.Path]::GetFullPath($staging)
    $prefix = $root.TrimEnd([IO.Path]::DirectorySeparatorChar) + [IO.Path]::DirectorySeparatorChar
    foreach ($e in $zip.Entries) {
      $dest = [IO.Path]::GetFullPath((Join-Path $root $e.FullName))
      if ($dest -ne $root -and -not $dest.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase)) {
        Fail "zip path traversal: $($e.FullName)"
      }
      $attr = [int]($e.ExternalAttributes -shr 16) -band 0xF000
      if ($attr -eq 0xA000) { Fail "zip contains symlink: $($e.FullName)" }
    }
    [IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $staging)
  } finally {
    $zip.Dispose()
  }

  foreach ($need in @('xflow.exe', 'xstreaming-engine.exe', 'xflow.cmd', 'VERSION.txt', 'app\launch.mjs', 'app\start.ps1', 'runtime\node.exe')) {
    if (-not (Test-Path -LiteralPath (Join-Path $staging $need))) { Fail "package missing $need" }
  }
  $stagedVersion = (Get-Content -Raw -LiteralPath (Join-Path $staging 'VERSION.txt')).Trim()
  if ($stagedVersion -ne $newVersion) { Fail "VERSION.txt=$stagedVersion, expected $newVersion" }
  Log 'staging layout ok'

  if ($dryRun) {
    Log 'dry-run: validation passed; no files changed'
    Remove-Item -LiteralPath $staging -Recurse -Force
    $staging = $null
    exit 0
  }

  $backupDir = Join-Path $backupRoot ($oldVersion + '-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
  New-Item -ItemType Directory -Force -Path $backupDir | Out-Null
  # 'ai' = retired AI frame interpolation dir: no longer shipped; listed so old installs back it up
  $known = @('xflow.exe', 'xstreaming-engine.exe', 'xflow.cmd', 'VERSION.txt', 'README.md', 'LICENSE',
    'THIRD_PARTY_NOTICES.md', 'app', 'runtime', 'updater', 'docs', 'ai')
  $items = @()
  foreach ($name in $known) {
    $p = Join-Path $installDir $name
    if (-not (Test-Path -LiteralPath $p)) { continue }
    $dst = Join-Path $backupDir $name
    Copy-Item -LiteralPath $p -Destination $dst -Recurse -Force
    $items += $name
  }
  Write-Utf8NoBom (Join-Path $backupDir 'manifest.json') ((ConvertTo-Json -InputObject ([pscustomobject]@{ items = $items }) -Depth 4))
  Write-State 'backed_up' $backupDir $false
  Log "backup ok: $($items.Count) items"

  if ($TestFailAtSwap) { Fail 'test failure before swap' }

  Write-State 'swapped' $backupDir $false
  foreach ($name in $known) {
    $src = Join-Path $staging $name
    if (-not (Test-Path -LiteralPath $src)) { continue }
    $dst = Join-Path $installDir $name
    if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $dst -Recurse -Force }
    Copy-Item -LiteralPath $src -Destination $dst -Recurse -Force
  }
  Log 'swap done'

  # Retired AI frame interpolation: the package has no ai/. The old install's ai/ went into the
  # backup with $known above, so drop it here; Restore-Backup puts it back on rollback.
  $staleAi = Join-Path $installDir 'ai'
  if ((Test-Path -LiteralPath $staleAi) -and -not (Test-Path -LiteralPath (Join-Path $staging 'ai'))) {
    Remove-Item -LiteralPath $staleAi -Recurse -Force
    Log 'retired: removed ai/'
  }

  $installedVersion = (Get-Content -Raw -LiteralPath (Join-Path $installDir 'VERSION.txt')).Trim()
  if ($installedVersion -ne $newVersion) { Fail "after swap VERSION.txt=$installedVersion, expected $newVersion" }
  if (-not (Test-Path -LiteralPath (Join-Path $installDir 'xstreaming-engine.exe'))) { Fail 'engine missing after swap' }
  if (-not (Test-Path -LiteralPath (Join-Path $installDir 'xflow.exe'))) { Fail 'launcher missing after swap' }

  Write-State 'done' $backupDir $true
  Log 'update complete'
  Remove-Item -LiteralPath $staging -Recurse -Force
  $staging = $null
  Start-AppAndLauncher
  exit 0
} catch {
  $err = $_.Exception.Message
  try { Log ("update failed: " + (Redact $err)) } catch { }
  if ($staging -and (Test-Path -LiteralPath $staging)) {
    try { Remove-Item -LiteralPath $staging -Recurse -Force } catch { }
  }
  if ($backupDir -and (Test-Path -LiteralPath $backupDir)) {
    try {
      Restore-Backup $backupDir
      Write-State 'done' $null $false
      Log 'rollback complete; restarting old version'
      Start-AppAndLauncher
    } catch {
      try { Log ("rollback failed: " + (Redact $_.Exception.Message)) } catch { }
    }
  } else {
    try { Write-State 'done' $null $false } catch { }
    try { Start-AppAndLauncher } catch { try { Log ('restart failed: ' + (Redact $_.Exception.Message)) } catch { } }
  }
  exit 1
}
