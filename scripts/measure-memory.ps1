param(
  [ValidateRange(1, 12)][int]$Notes = 6,
  [ValidateRange(0, 200)][int]$Items = 50,
  [ValidateRange(0, 512)][int]$TextChars = 0,
  [string]$Root = (Join-Path $env:TEMP "ESN-mem"),
  [string]$Exe = (Join-Path $PSScriptRoot "..\build\dist\ESN.exe"),
  [int]$SettleSeconds = 5,
  [int]$SampleSeconds = 15,
  [switch]$KeepRunning,
  [switch]$ExerciseSave
)

$ErrorActionPreference = "Stop"
if (Get-Process esn -ErrorAction SilentlyContinue) {
  throw "请先退出正在运行的 ESN；测量脚本不会强制结束你的便签进程。"
}
$dataDir = Join-Path $Root "ESN"
New-Item -ItemType Directory -Force -Path $dataDir | Out-Null
Remove-Item (Join-Path $dataDir "data.json*") -Force -ErrorAction SilentlyContinue

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public class Dpi {
  [DllImport("user32.dll")] public static extern uint GetDpiForSystem();
  private delegate bool EnumProc(IntPtr window, IntPtr arg);
  [DllImport("user32.dll")] private static extern bool EnumWindows(EnumProc proc, IntPtr arg);
  [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr window, out uint pid);
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern int GetClassName(IntPtr window, System.Text.StringBuilder name, int count);
  [DllImport("user32.dll")] private static extern bool PostMessage(IntPtr window, uint message, IntPtr wp, IntPtr lp);
  public static bool ExerciseSave(int processId) {
    IntPtr target = IntPtr.Zero;
    EnumWindows((window, arg) => {
      uint pid;
      GetWindowThreadProcessId(window, out pid);
      if (pid != processId) return true;
      var name = new System.Text.StringBuilder(128);
      GetClassName(window, name, 128);
      if (name.ToString() != "ESN.Main") return true;
      target = window;
      return false;
    }, IntPtr.Zero);
    return target != IntPtr.Zero && PostMessage(target, 0x0111, new IntPtr(3010), IntPtr.Zero);
  }
}
"@
$dpi = [Dpi]::GetDpiForSystem()
$noteW = [int](340 * $dpi / 96); $noteH = [int](440 * $dpi / 96)
$maxText = if ($TextChars -gt 0) { "测" * $TextChars } else { $null }

$notesJson = @()
for ($i = 0; $i -lt $Notes; $i++) {
  $itemsJson = @()
  for ($j = 0; $j -lt $Items; $j++) {
    $itemsJson += [ordered]@{
      id = "i_$i`_$j";
      text = if ($maxText) { $maxText } else { "第 $($i+1) 张便签的第 $($j+1) 条待办事项" };
      done = ($j % 3 -eq 0); indent = 0
    }
  }
  $x = 120 + ($i % 4) * 60
  $y = 100 + [math]::Floor($i / 4) * 60
  $notesJson += [ordered]@{
    id = "n_$i"; name = "便签 $($i+1)"; pinned = $false
    rect = @($x, $y, $noteW, $noteH)
    items = $itemsJson
  }
}
$fixture = [ordered]@{
  schema = 1
  settings = [ordered]@{ skin = "paper"; checked = "strike"; autostart = $false }
  notes = $notesJson
} | ConvertTo-Json -Depth 10
[IO.File]::WriteAllText((Join-Path $dataDir "data.json"), $fixture, [Text.UTF8Encoding]::new($false))

$previousDataDir = $env:ESN_DATA_DIR
$p = $null
try {
$env:ESN_DATA_DIR = $dataDir
$p = Start-Process -FilePath $Exe -PassThru
Start-Sleep -Seconds $SettleSeconds
if ($p.HasExited) { throw "process exited with code $($p.ExitCode)" }
if ($ExerciseSave -and -not [Dpi]::ExerciseSave($p.Id)) { throw "未找到测试进程的主窗口" }

$samples = @()
$end = (Get-Date).AddSeconds($SampleSeconds)
while ((Get-Date) -lt $end) {
  $p.Refresh()
  $samples += $p.PrivateMemorySize64
  Start-Sleep -Milliseconds 300
}
$peak = ($samples | Measure-Object -Maximum).Maximum
$avg = ($samples | Measure-Object -Average).Average
$ws = $p.WorkingSet64
$threads = $p.Threads.Count

[pscustomobject]@{
  Notes = $Notes
  ItemsPerNote = $Items
  TextChars = if ($TextChars -gt 0) { $TextChars } else { "default" }
  ExerciseSave = [bool]$ExerciseSave
  PrivatePeakMiB = [math]::Round($peak / 1MB, 2)
  PrivateAvgMiB = [math]::Round($avg / 1MB, 2)
  WorkingSetMiB = [math]::Round($ws / 1MB, 2)
  Threads = $threads
  Budget = "<= 10.00"
  Pass = ($peak / 1MB) -le 10.0
} | Format-List

} finally {
  $env:ESN_DATA_DIR = $previousDataDir
  if ($p -and -not $KeepRunning -and -not $p.HasExited) {
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
  }
}
