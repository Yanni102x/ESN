param([switch]$SkipBuild, [switch]$SkipInstaller)

$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$cmake = Get-Content -LiteralPath (Join-Path $root "CMakeLists.txt") -Raw
if ($cmake -notmatch 'project\(ESN VERSION ([0-9]+\.[0-9]+\.[0-9]+)') {
  throw "无法从 CMakeLists.txt 读取版本号"
}
$version = $Matches[1]
Write-Host "ESN $version" -ForegroundColor Cyan

if (-not $SkipBuild) { & (Join-Path $PSScriptRoot "build.ps1") }
$exe = Join-Path $root "build/dist/ESN.exe"
if (-not (Test-Path -LiteralPath $exe)) { throw "找不到 $exe" }

$outDir = Join-Path $root "dist"
$runtime = Join-Path $outDir "ESN"
$runtimeExe = Join-Path $runtime "ESN.exe"
foreach ($directory in @($outDir, $runtime)) {
  if (Test-Path -LiteralPath $directory) {
    if ((Get-Item -LiteralPath $directory).Attributes -band [IO.FileAttributes]::ReparsePoint) {
      throw "输出目录不能是链接：$directory"
    }
  } else { New-Item -ItemType Directory -Path $directory | Out-Null }
}
$running = Get-Process -Name ESN -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $runtimeExe }
if ($running) { throw "ESN 正在运行，请先退出再打包，避免覆盖运行中的程序。" }

# 固定日常运行目录，普通模式始终读取 LocalAppData/ESN；只更新程序文件。
# 绝不删除目录，也不改已有的 portable 标记或 data，以免清掉用户数据。
Copy-Item -LiteralPath $exe -Destination $runtimeExe -Force
Copy-Item -LiteralPath (Join-Path $root "LICENSE") -Destination (Join-Path $runtime "LICENSE.txt") -Force
Copy-Item -LiteralPath (Join-Path $root "README.md") -Destination (Join-Path $runtime "README.md") -Force

$stage = Join-Path ([IO.Path]::GetTempPath()) ("ESN-package-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $stage | Out-Null
$artifacts = @()
try {
  $portable = Join-Path $stage "portable"
  New-Item -ItemType Directory -Path $portable | Out-Null
  foreach ($name in @("ESN.exe", "LICENSE.txt", "README.md")) {
    Copy-Item -LiteralPath (Join-Path $runtime $name) -Destination (Join-Path $portable $name)
  }
  Set-Content -LiteralPath (Join-Path $portable "ESN.portable") -Value "portable" -Encoding ASCII
  $zipName = "ESN-$version-x64-portable.zip"
  $stagedZip = Join-Path $stage $zipName
  # 独立暂存区只含四个发布文件，压缩包永远不会夹带真实 data。
  Compress-Archive -Path (Join-Path $portable "*") -DestinationPath $stagedZip
  Move-Item -LiteralPath $stagedZip -Destination (Join-Path $outDir $zipName) -Force
  $artifacts += $zipName
  Write-Host "portable: dist/$zipName" -ForegroundColor Green

  $iscc = $null
  if (-not $SkipInstaller) {
    foreach ($candidate in @(
        "$env:LOCALAPPDATA/Programs/Inno Setup 6/ISCC.exe",
        "${env:ProgramFiles(x86)}/Inno Setup 6/ISCC.exe",
        "$env:ProgramFiles/Inno Setup 6/ISCC.exe",
        (Get-Command iscc.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source))) {
      if ($candidate -and (Test-Path -LiteralPath $candidate)) { $iscc = $candidate; break }
    }
  }
  if ($iscc) {
    & $iscc "/DAppVersion=$version" "/O$stage" (Join-Path $root "installer/ESN.iss") | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Inno Setup 打包失败" }
    $setupName = "ESN-$version-x64-setup.exe"
    Move-Item -LiteralPath (Join-Path $stage $setupName) -Destination (Join-Path $outDir $setupName) -Force
    $artifacts += $setupName
    Write-Host "installer: dist/$setupName" -ForegroundColor Green
  } else {
    Write-Host "跳过安装包，仅保留本次生成的最新发布文件。" -ForegroundColor Yellow
  }

  $lines = foreach ($name in $artifacts) {
    $hash = (Get-FileHash -LiteralPath (Join-Path $outDir $name) -Algorithm SHA256).Hash.ToLower()
    "$hash  $name"
  }
  Set-Content -LiteralPath (Join-Path $outDir "SHA256SUMS.txt") -Value ($lines -join "`n") -Encoding ASCII

  # 只清理可识别的旧发布产物；旧便携目录若含数据则保留，先迁移再清理。
  foreach ($entry in Get-ChildItem -LiteralPath $outDir -Force) {
    if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { continue }
    if (-not $entry.PSIsContainer -and
        $entry.Name -match '^ESN-[0-9]+\.[0-9]+\.[0-9]+-x64-(portable\.zip|setup\.exe)$' -and
        $entry.Name -notin $artifacts) {
      Remove-Item -LiteralPath $entry.FullName -Force
    } elseif ($entry.PSIsContainer -and $entry.Name -match '^ESN-[0-9]+\.[0-9]+\.[0-9]+-x64-portable$') {
      $children = @(Get-ChildItem -LiteralPath $entry.FullName -Recurse -Force)
      $data = @($children | Where-Object { $_.Name -eq "data" -or $_.Name -like "data.json*" -or ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) })
      $unknown = @($children | Where-Object { $_.PSIsContainer -or $_.Name -notin @("ESN.exe", "ESN.portable", "README.md", "LICENSE.txt") })
      if ($data.Count -or $unknown.Count) {
        Write-Warning "保留含数据或其他文件的旧便携目录：$($entry.FullName)"
      } else { Remove-Item -LiteralPath $entry.FullName -Recurse -Force }
    }
  }
} finally {
  # 仅删除本次新建的暂存目录。
  $expectedParent = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\', '/')
  if ((Split-Path $stage -Parent).TrimEnd('\', '/') -eq $expectedParent -and
      (Split-Path $stage -Leaf) -match '^ESN-package-[0-9a-f]{32}$') {
    Remove-Item -LiteralPath $stage -Recurse -Force
  }
}

Write-Host "运行：$runtimeExe" -ForegroundColor Green
Get-ChildItem -LiteralPath $outDir -File | Select-Object Name, @{n = "MB"; e = { [math]::Round($_.Length / 1MB, 2) } } | Format-Table -AutoSize
