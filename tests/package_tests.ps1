$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$fixture = Join-Path ([IO.Path]::GetTempPath()) ("ESN-package-test-" + [guid]::NewGuid().ToString("N"))

function Assert-True([bool]$value, [string]$message) {
  if (-not $value) { throw $message }
}

New-Item -ItemType Directory -Path $fixture | Out-Null
try {
  foreach ($directory in @("scripts", "build/dist", "dist/ESN/data",
      "dist/ESN-0.1.0-x64-portable", "dist/ESN-0.2.0-x64-portable/data")) {
    New-Item -ItemType Directory -Path (Join-Path $fixture $directory) -Force | Out-Null
  }
  Copy-Item -LiteralPath (Join-Path $root "scripts/package.ps1") -Destination (Join-Path $fixture "scripts/package.ps1")
  Set-Content -LiteralPath (Join-Path $fixture "CMakeLists.txt") -Value "project(ESN VERSION 1.2.3)"
  foreach ($name in @("LICENSE", "README.md", "build/dist/ESN.exe")) {
    Set-Content -LiteralPath (Join-Path $fixture $name) -Value "fixture-v1"
  }
  $data = Join-Path $fixture "dist/ESN/data/data.json"
  $legacyData = Join-Path $fixture "dist/ESN-0.2.0-x64-portable/data/data.json"
  Set-Content -LiteralPath $data -Value '{"notes":["private current data"]}'
  Set-Content -LiteralPath $legacyData -Value '{"notes":["private legacy data"]}'
  $before = (Get-FileHash -LiteralPath $data).Hash
  $legacyBefore = (Get-FileHash -LiteralPath $legacyData).Hash
  foreach ($name in @("ESN-0.1.0-x64-portable.zip", "ESN-0.1.0-x64-setup.exe", "ESN-1.2.3-x64-setup.exe", "keep.txt")) {
    Set-Content -LiteralPath (Join-Path $fixture "dist/$name") -Value "old"
  }

  & (Join-Path $fixture "scripts/package.ps1") -SkipBuild -SkipInstaller
  Assert-True ((Get-FileHash -LiteralPath $data).Hash -eq $before) "packaging overwrote current user data"
  Assert-True ((Get-FileHash -LiteralPath $legacyData).Hash -eq $legacyBefore) "packaging deleted legacy user data"
  Assert-True (-not (Test-Path -LiteralPath (Join-Path $fixture "dist/ESN-0.1.0-x64-portable"))) "stale empty portable directory remains"
  Assert-True (Test-Path -LiteralPath (Join-Path $fixture "dist/keep.txt")) "packaging deleted an unrelated file"
  $generated = @(Get-ChildItem -LiteralPath (Join-Path $fixture "dist") -File | Where-Object { $_.Extension -in ".zip", ".exe" })
  Assert-True ($generated.Count -eq 1 -and $generated[0].Name -eq "ESN-1.2.3-x64-portable.zip") "stale release files remain"
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  $archive = [IO.Compression.ZipFile]::OpenRead($generated[0].FullName)
  try {
    $entries = @($archive.Entries | ForEach-Object FullName | Sort-Object)
    Assert-True (($entries -join ',') -eq 'ESN.exe,ESN.portable,LICENSE.txt,README.md') "archive contains private data or missing release files"
  } finally { $archive.Dispose() }
  Set-Content -LiteralPath (Join-Path $fixture "build/dist/ESN.exe") -Value "fixture-v2"
  Set-Content -LiteralPath (Join-Path $fixture "dist/ESN/ESN.portable") -Value "portable"
  & (Join-Path $fixture "scripts/package.ps1") -SkipBuild -SkipInstaller
  Assert-True ((Get-Content -LiteralPath (Join-Path $fixture "dist/ESN/ESN.exe") -Raw).Trim() -eq "fixture-v2") "latest runtime was not updated"
  Assert-True ((Get-FileHash -LiteralPath $data).Hash -eq $before -and (Test-Path -LiteralPath (Join-Path $fixture "dist/ESN/ESN.portable"))) "repeat packaging changed existing portable mode or data"
  $checksum = (Get-Content -LiteralPath (Join-Path $fixture "dist/SHA256SUMS.txt") -Raw).Trim()
  $expectedHash = (Get-FileHash -LiteralPath $generated[0].FullName -Algorithm SHA256).Hash.ToLower()
  Assert-True ($checksum -eq "$expectedHash  ESN-1.2.3-x64-portable.zip") "checksums refer to stale releases"
  Write-Host "PASS packaging: preserves data, excludes private files, prunes old releases, replaces latest output" -ForegroundColor Green
} finally {
  $expectedParent = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd([IO.Path]::DirectorySeparatorChar)
  if ((Split-Path $fixture -Parent).TrimEnd([IO.Path]::DirectorySeparatorChar) -eq $expectedParent -and
      (Split-Path $fixture -Leaf) -match '^ESN-package-test-[0-9a-f]{32}$') {
    Remove-Item -LiteralPath $fixture -Recurse -Force
  }
}
