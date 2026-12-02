param([switch]$Clean, [switch]$Test, [switch]$BenchmarkSave)

$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vcvars = $null

if (Test-Path $vswhere) {
  $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  if ($vsPath) { $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat" }
}
if (-not $vcvars -or -not (Test-Path $vcvars)) {
  $fallback = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
  $fallback2 = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
  if (Test-Path $fallback) { $vcvars = $fallback }
  elseif (Test-Path $fallback2) { $vcvars = $fallback2 }
}
if (-not $vcvars) { throw "找不到 vcvars64.bat，请安装 Visual Studio 2022 Build Tools" }

$build = Join-Path $root "build"
if ($Clean -and (Test-Path -LiteralPath $build)) {
  $expected = [IO.Path]::GetFullPath((Join-Path $root "build"))
  $actual = (Resolve-Path -LiteralPath $build).Path
  if ($actual -ne $expected -or ((Get-Item -LiteralPath $build).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw "拒绝清理非预期构建目录：$actual"
  }
  $linked = Get-ChildItem -LiteralPath $build -Recurse -Force | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint } | Select-Object -First 1
  if ($linked) { throw "构建目录包含链接，未清理：$($linked.FullName)" }
  $data = Get-ChildItem -LiteralPath $build -Recurse -File -Force | Where-Object { $_.Name -like "data.json*" } | Select-Object -First 1
  if ($data) { throw "构建目录包含便签数据，未清理：$($data.FullName)" }
  $running = Get-Process -Name ESN -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($actual + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase) }
  if ($running) { throw "构建目录内的 ESN 正在运行，请先退出或改用 dist\ESN\ESN.exe" }
  Remove-Item -LiteralPath $actual -Recurse -Force
}
$gen = if (Test-Path (Join-Path $build "CMakeCache.txt")) { "" } else { "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release" }
$testOption = if ($Test -or $BenchmarkSave) { "-DBUILD_TESTING=ON" } else { "" }

$cmd = @(
  "chcp 65001 >nul",
  "set VSLANG=1033",
  "call `"$vcvars`" >nul",
  "cd /d `"$root`"",
  "cmake -S . -B build $($gen -join ' ') $testOption",
  "cmake --build build"
) -join " && "

cmd /c $cmd
if ($LASTEXITCODE -ne 0) { throw "构建失败（exit $LASTEXITCODE）" }

if ($Test) {
  & ctest --test-dir $build --output-on-failure -C Release
  if ($LASTEXITCODE -ne 0) { throw "回归测试失败（exit $LASTEXITCODE）" }
  & (Join-Path $root "tests/package_tests.ps1")
}
if ($BenchmarkSave) {
  & (Join-Path $build "dist\esn_tests.exe") --benchmark-save
  if ($LASTEXITCODE -ne 0) { throw "保存耗时测量失败（exit $LASTEXITCODE）" }
}

$exe = Join-Path $build "dist\ESN.exe"
Write-Host ""
Write-Host "OK: $exe" -ForegroundColor Green
if (Test-Path $exe) {
  $size = [math]::Round((Get-Item $exe).Length / 1KB, 0)
  Write-Host "    大小: $size KB"
}
