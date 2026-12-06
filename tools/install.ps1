# Install a prebuilt Dyn SDK on Windows x64.
# Verifies the downloaded archive's SHA-256 checksum before installing.
#
# Usage:
#   & ([scriptblock]::Create((irm https://raw.githubusercontent.com/17robots/dyn/main/tools/install.ps1)))
#   .\install.ps1 -Version 0.1.0-preview.65 -InstallDir "$env:LOCALAPPDATA\dyn"
param(
  [string]$Version = "",
  [string]$InstallDir = (Join-Path $env:LOCALAPPDATA "dyn"),
  [string]$Repo = "17robots/dyn",
  [string]$Archive = "",
  [string]$Checksums = ""
)

$ErrorActionPreference = "Stop"

if ([Environment]::Is64BitOperatingSystem -eq $false) {
  throw "Dyn prebuilt Windows SDK requires 64-bit Windows (x86_64)."
}

$WorkDir = Join-Path ([System.IO.Path]::GetTempPath()) ("dyn-install-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $WorkDir | Out-Null

try {
  $ArchivePath = ""
  $ArchiveName = ""
  $ChecksumsPath = ""

  if ($Archive -ne "") {
    if (-not (Test-Path $Archive)) { throw "Archive not found: $Archive" }
    $ArchivePath = (Resolve-Path $Archive).Path
    $ArchiveName = Split-Path -Leaf $ArchivePath
    if ($Checksums -ne "") { $ChecksumsPath = (Resolve-Path $Checksums).Path }
  } else {
    if ($Version -eq "") {
      $Releases = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases?per_page=1"
      if (-not $Releases -or -not $Releases[0].tag_name) {
        throw "Could not determine latest Dyn release from GitHub."
      }
      $Version = $Releases[0].tag_name
    }
    $Version = $Version.TrimStart("v")
    $Tag = "v$Version"
    $ArchiveName = "dyn-$Version-windows-x86_64.zip"
    $BaseUrl = "https://github.com/$Repo/releases/download/$Tag"
    $ArchivePath = Join-Path $WorkDir $ArchiveName
    $ChecksumsPath = Join-Path $WorkDir "SHA256SUMS"

    Write-Host "Downloading Dyn $Version ($ArchiveName)..."
    Invoke-WebRequest -Uri "$BaseUrl/$ArchiveName" -OutFile $ArchivePath
    Invoke-WebRequest -Uri "$BaseUrl/SHA256SUMS" -OutFile $ChecksumsPath
  }

  if ($ChecksumsPath -ne "") {
    $Expected = ""
    foreach ($Line in Get-Content $ChecksumsPath) {
      $Parts = $Line -split '\s+'
      if ($Parts.Length -ge 2 -and ($Parts[1] -eq $ArchiveName -or $Parts[1] -eq "public/$ArchiveName")) {
        $Expected = $Parts[0].ToLowerInvariant()
        break
      }
    }
    if ($Expected -eq "") {
      throw "$ArchiveName not listed in $ChecksumsPath"
    }
    $Actual = (Get-FileHash -Algorithm SHA256 -Path $ArchivePath).Hash.ToLowerInvariant()
    if ($Actual -ne $Expected) {
      throw "SHA-256 mismatch for $ArchiveName (expected $Expected, got $Actual)"
    }
    Write-Host "Verified SHA-256 ($Actual)"
  }

  $Stage = Join-Path $WorkDir "stage"
  Expand-Archive -Path $ArchivePath -DestinationPath $Stage -Force
  $SdkRoot = Join-Path $Stage "dyn-sdk"
  if (-not (Test-Path (Join-Path $SdkRoot "bin\dyn.exe"))) {
    throw "Archive does not contain dyn-sdk\bin\dyn.exe"
  }

  $Parent = Split-Path -Parent $InstallDir
  if ($Parent -and -not (Test-Path $Parent)) {
    New-Item -ItemType Directory -Path $Parent -Force | Out-Null
  }
  if (Test-Path $InstallDir) {
    Remove-Item -Recurse -Force $InstallDir
  }
  Move-Item -Path $SdkRoot -Destination $InstallDir

  $BinDir = Join-Path $InstallDir "bin"
  $InstalledVersion = & (Join-Path $BinDir "dyn.exe") version
  Write-Host "Installed $InstalledVersion to $InstallDir"

  $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
  if ($UserPath -notlike "*$BinDir*") {
    Write-Host ""
    Write-Host "Add Dyn to your PATH:"
    Write-Host "  `$env:Path = `"$BinDir;`$env:Path`""
  } else {
    Write-Host "Run: dyn version"
  }
} finally {
  Remove-Item -Recurse -Force $WorkDir -ErrorAction SilentlyContinue
}
