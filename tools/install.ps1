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
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

if ([Environment]::Is64BitOperatingSystem -eq $false) {
  throw "Dyn prebuilt Windows SDK requires 64-bit Windows (x86_64)."
}

$InstallDir = $InstallDir.TrimEnd('\', '/')
if ($InstallDir -eq "") {
  throw "InstallDir cannot be empty."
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
    if ($Repo -notmatch '^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$' -or $Repo.Contains("..")) {
      throw "Invalid repository: $Repo"
    }
    if ($Version -eq "") {
      $Releases = Invoke-RestMethod -UseBasicParsing -Uri "https://api.github.com/repos/$Repo/releases?per_page=1"
      if (-not $Releases -or -not $Releases[0].tag_name) {
        throw "Could not determine latest Dyn release from GitHub."
      }
      $Version = $Releases[0].tag_name
    }
    $Version = $Version.TrimStart("v")
    if ($Version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+([+-][0-9A-Za-z.-]+)?$') {
      throw "Invalid version: $Version"
    }
    $Tag = "v$Version"
    $ArchiveName = "dyn-$Version-windows-x86_64.zip"
    $BaseUrl = "https://github.com/$Repo/releases/download/$Tag"
    $ArchivePath = Join-Path $WorkDir $ArchiveName
    $ChecksumsPath = Join-Path $WorkDir "SHA256SUMS"

    Write-Host "Downloading Dyn $Version ($ArchiveName)..."
    Invoke-WebRequest -UseBasicParsing -Uri "$BaseUrl/$ArchiveName" -OutFile $ArchivePath
    Invoke-WebRequest -UseBasicParsing -Uri "$BaseUrl/SHA256SUMS" -OutFile $ChecksumsPath
  }

  if ($ChecksumsPath -ne "") {
    $Expected = ""
    foreach ($Line in Get-Content $ChecksumsPath) {
      $Parts = $Line.Trim() -split '\s+'
      if ($Parts.Length -ge 2) {
        $FileName = $Parts[1].TrimStart('*')
        if ($FileName -eq $ArchiveName -or $FileName -eq "public/$ArchiveName") {
          $Expected = $Parts[0].ToLowerInvariant()
          break
        }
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
  New-Item -ItemType Directory -Path $Stage | Out-Null
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  $StageFull = [System.IO.Path]::GetFullPath($Stage)
  if (-not $StageFull.EndsWith([System.IO.Path]::DirectorySeparatorChar)) {
    $StageFull += [System.IO.Path]::DirectorySeparatorChar
  }
  $Zip = [System.IO.Compression.ZipFile]::OpenRead($ArchivePath)
  try {
    foreach ($Entry in $Zip.Entries) {
      $EntryName = $Entry.FullName
      if ($EntryName.StartsWith("/") -or $EntryName.StartsWith("\") -or $EntryName.Contains(":")) {
        throw "Refusing unsafe archive entry: $EntryName"
      }
      $DestPath = [System.IO.Path]::GetFullPath((Join-Path $StageFull $EntryName))
      if (-not $DestPath.StartsWith($StageFull, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing archive entry outside destination: $EntryName"
      }
    }
  } finally {
    $Zip.Dispose()
  }
  Expand-Archive -Path $ArchivePath -DestinationPath $Stage -Force
  $SdkRoot = Join-Path $Stage "dyn-sdk"
  if (-not (Test-Path (Join-Path $SdkRoot "bin\dyn.exe"))) {
    throw "Archive does not contain dyn-sdk\bin\dyn.exe"
  }

  $Parent = Split-Path -Parent $InstallDir
  if ($Parent -and -not (Test-Path $Parent)) {
    New-Item -ItemType Directory -Path $Parent -Force | Out-Null
  }
  $BackupDir = ""
  if (Test-Path $InstallDir) {
    $BackupBase = if ($Parent) { $Parent } else { "." }
    $BackupDir = Join-Path $BackupBase (".dyn-install-backup-" + [Guid]::NewGuid().ToString("N"))
    Move-Item -Path $InstallDir -Destination $BackupDir
  }
  try {
    try {
      Move-Item -Path $SdkRoot -Destination $InstallDir
    } catch {
      if (Test-Path $InstallDir) { Remove-Item -Recurse -Force $InstallDir }
      Copy-Item -Path $SdkRoot -Destination $InstallDir -Recurse -Force
    }
  } catch {
    if (Test-Path $InstallDir) { Remove-Item -Recurse -Force $InstallDir -ErrorAction SilentlyContinue }
    if ($BackupDir -ne "" -and (Test-Path $BackupDir)) {
      Move-Item -Path $BackupDir -Destination $InstallDir -ErrorAction SilentlyContinue
    }
    throw
  }
  if ($BackupDir -ne "" -and (Test-Path $BackupDir)) {
    Remove-Item -Recurse -Force $BackupDir -ErrorAction SilentlyContinue
  }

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
