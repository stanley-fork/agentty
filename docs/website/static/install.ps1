# install.ps1 — xibe installer for Windows (PowerShell)
#
# Usage:
#   irm https://xibe.ai/install.ps1 | iex
#   # with options:
#   & ([scriptblock]::Create((irm https://xibe.ai/install.ps1))) -Prefix "$HOME\bin"
#
# Downloads the matching prebuilt xibe.exe from the latest GitHub release,
# verifies its SHA256 against the GitHub API, installs it, and adds the install
# dir to your user PATH. No build toolchain required.
#
# xibe used to be called agentty. An earlier install in %LOCALAPPDATA%\agentty
# is upgraded in place (its agentty.exe becomes a copy of xibe.exe), and every
# install also gets an agentty.exe beside xibe.exe, so the old command, PATH
# entries and scripts keep working.
#
# This file is served from the website; its source is docs/website/static/ in
# the xibe repo.

[CmdletBinding()]
param(
    [string]$Version = "latest",
    [string]$Prefix  = "$env:LOCALAPPDATA\xibe",
    [switch]$NoVerify
)

$ErrorActionPreference = "Stop"
$Repo = "xibe-ai/xibe"

function Info($m) { Write-Host ":: $m" -ForegroundColor Blue }
function Ok($m)   { Write-Host "$([char]0x2713) $m" -ForegroundColor Green }
function Warn($m) { Write-Host "! $m" -ForegroundColor Yellow }
# throw, not exit: under `irm | iex` this script runs in the caller's own
# session, and `exit` closed their terminal along with the message.
function Die($m)  { Write-Host "x install.ps1: $m" -ForegroundColor Red; throw "install.ps1: $m" }

# --- detect arch -------------------------------------------------------------
if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") {
    Die "no prebuilt Windows ARM64 binary yet. Build from source: https://github.com/$Repo or run xibe via WSL using install.sh"
}
# Releases up to 0.9.77 only publish the agentty-* name.
$assets = @("xibe-windows-x86_64.exe", "agentty-windows-x86_64.exe")

# --- resolve url -------------------------------------------------------------
if ($Version -eq "latest") {
    $base   = "https://github.com/$Repo/releases/latest/download"
    $apiUrl = "https://api.github.com/repos/$Repo/releases/latest"
} else {
    $base   = "https://github.com/$Repo/releases/download/$Version"
    $apiUrl = "https://api.github.com/repos/$Repo/releases/tags/$Version"
}

$bindir = $Prefix
New-Item -ItemType Directory -Force -Path $bindir | Out-Null
$dest = Join-Path $bindir "xibe.exe"
$tmp  = Join-Path ([System.IO.Path]::GetTempPath()) ([System.IO.Path]::GetRandomFileName() + ".exe")

# --- download ----------------------------------------------------------------
$asset = $null
foreach ($candidate in $assets) {
    Info "downloading $candidate"
    try {
        Invoke-WebRequest -Uri "$base/$candidate" -OutFile $tmp -UseBasicParsing
        if ((Test-Path $tmp) -and (Get-Item $tmp).Length -gt 0) { $asset = $candidate; break }
    } catch {
        Remove-Item $tmp -Force -ErrorAction SilentlyContinue
    }
}
if (-not $asset) { Die "download failed: no Windows asset found at $base" }

# --- verify ------------------------------------------------------------------
if ($NoVerify) {
    Warn "skipping SHA256 verification (-NoVerify)"
} else {
    try {
        $rel = Invoke-RestMethod -Uri $apiUrl -UseBasicParsing
        $a   = $rel.assets | Where-Object { $_.name -eq $asset } | Select-Object -First 1
        $expected = $null
        if ($a -and $a.digest) { $expected = ($a.digest -replace '^sha256:', '') }
    } catch { $expected = $null }

    # The API is rate limited per address. The release's own SHA256SUMS
    # needs no API call, so a busy office network still gets a check.
    if (-not $expected) {
        try {
            $sums = (Invoke-WebRequest -Uri "$base/SHA256SUMS" -UseBasicParsing).Content
            if ($sums -is [byte[]]) { $sums = [System.Text.Encoding]::UTF8.GetString($sums) }
            foreach ($line in ($sums -split "`n")) {
                $parts = $line.Trim() -split '\s+'
                if ($parts.Count -ge 2 -and $parts[1].TrimStart('*') -eq $asset) { $expected = $parts[0]; break }
            }
        } catch { $expected = $null }
    }

    $actual = (Get-FileHash -Algorithm SHA256 -Path $tmp).Hash.ToLower()
    if (-not $expected) {
        # A download that cannot be checked is not installed.
        Remove-Item $tmp -Force -ErrorAction SilentlyContinue
        Die "no published checksum for '$asset' - nothing installed. Re-run with -NoVerify to install it unchecked."
    } elseif ($expected.ToLower() -eq $actual) {
        Ok "checksum verified"
    } else {
        Remove-Item $tmp -Force -ErrorAction SilentlyContinue
        Die "checksum mismatch for ${asset}: expected $expected, got $actual"
    }
}

function VersionOf($exe) {
    try {
        $line = & $exe --version 2>$null | Select-String '^(xibe|agentty) ' | Select-Object -First 1
        if ($line) { return $line.ToString().Split(' ')[1] }
    } catch {}
    return $null
}

# --- detect prior install ----------------------------------------------------
$legacyDir = Join-Path $env:LOCALAPPDATA "agentty"
$legacyExe = Join-Path $legacyDir "agentty.exe"
$prior = $null
if (Test-Path $dest)          { $prior = VersionOf $dest }
elseif (Test-Path $legacyExe) { $prior = VersionOf $legacyExe }

# Windows will not overwrite an xibe.exe that is running, but it will rename
# one: move the old file aside so an update works with xibe still open.
$old = "$dest.old"
Remove-Item $old -Force -ErrorAction SilentlyContinue
if (Test-Path $dest) {
    try { Move-Item -Force -Path $dest -Destination $old } catch {}
}
Move-Item -Force -Path $tmp -Destination $dest
Remove-Item $old -Force -ErrorAction SilentlyContinue
# The old command name, beside the new one (a copy: symlinks need admin).
Copy-Item -Force -Path $dest -Destination (Join-Path $bindir "agentty.exe")
# An install from before the rename sits on PATH under its own directory;
# upgrade it in place so that entry runs xibe too.
if ((Test-Path $legacyExe) -and ($legacyDir -ne $bindir)) {
    try {
        Copy-Item -Force -Path $dest -Destination $legacyExe
        Copy-Item -Force -Path $dest -Destination (Join-Path $legacyDir "xibe.exe")
        Ok "upgraded the earlier agentty install in $legacyDir"
    } catch { Warn "could not upgrade $legacyExe ($($_.Exception.Message))" }
}

$new = VersionOf $dest
if ($prior -and $new -and $prior -ne $new) {
    Ok "updated $dest  $prior -> $new"
} elseif ($prior -and $prior -eq $new) {
    Ok "reinstalled $dest ($new)"
} else {
    Ok "installed $dest$(if ($new) { " ($new)" })"
}

# --- PATH (user scope) -------------------------------------------------------
$userPath = [Environment]::GetEnvironmentVariable("Path", "User")
if ($userPath -notlike "*$bindir*") {
    [Environment]::SetEnvironmentVariable("Path", "$userPath;$bindir", "User")
    $env:Path = "$env:Path;$bindir"
    Ok "added $bindir to your user PATH (restart your terminal to pick it up)"
}

# --- self-test ---------------------------------------------------------------
try {
    & $dest --version | Out-Null
    Ok "xibe is ready"
} catch {
    Warn "installed, but 'xibe --version' did not run cleanly. Open an issue: https://github.com/$Repo/issues"
}

Ok "run:  xibe"
