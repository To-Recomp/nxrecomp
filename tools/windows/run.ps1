# Runs nx-game.exe once on Windows and keeps every log (the Windows counterpart of running nx-run by hand). Folder layout (made by deploy.sh):
#   nx-game.exe  SDL2.dll  game\exefs  game\romfs  save\ (the game's save data)  args.txt (the command line)  logs\
#
#   powershell -ExecutionPolicy Bypass -File run.ps1 [-Label NAME] [-ArgsFile args.txt] [-Minutes N] [-GameEnv 'NAME=VALUE;NAME=VALUE']
#
#   -Label NAME     a word in the log folder's name
#   -ArgsFile FILE  one line with the arguments of nx-game.exe; the text {RUN} is replaced by the log folder of this run (logs\<time>-<label>),
#                   so --screenshot 100 {RUN}\shots\g%d.png keeps the pictures with the logs
#   -GameEnv LIST       environment variables for the game (NXRT_NVN_STATS=1 prints the frame rate every 30 s)
#   -Minutes N      end the game by force after N minutes (0: no limit); close.txt says so
#
# logs\<run>\: game.log (stdout), game.err.log (stderr), machine.txt (Windows, CPU, memory, GPU and driver), samples.csv (every 10 s: seconds,
# working set MB, private MB, threads, handles: a leak or a freeze shows there), exit-code.txt, shots\.
param([string]$Label = 'run', [string]$ArgsFile = 'args.txt', [double]$Minutes = 0, [string]$GameEnv = '')
$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot
if (-not (Test-Path nx-game.exe)) { throw 'nx-game.exe is missing' }
$run = Join-Path logs ("{0}-{1}" -f (Get-Date -Format 'yyyyMMdd-HHmmss'), $Label)
New-Item -ItemType Directory -Force -Path $run, "$run\shots", save | Out-Null
$os = Get-CimInstance Win32_OperatingSystem
$cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
@(
  "date: $(Get-Date -Format o)", "label: $Label", "minutes: $Minutes", "env: $GameEnv",
  "os: $($os.Caption) $($os.Version) build $($os.BuildNumber)",
  "cpu: $($cpu.Name) ($($cpu.NumberOfLogicalProcessors) threads)",
  "memory_gb: $([math]::Round($os.TotalVisibleMemorySize / 1MB, 1)) free_gb: $([math]::Round($os.FreePhysicalMemory / 1MB, 1))",
  (Get-CimInstance Win32_VideoController | ForEach-Object { "gpu: $($_.Name) driver $($_.DriverVersion)" }),
  "session: $([System.Diagnostics.Process]::GetCurrentProcess().SessionId)",
  "sha256 nx-game.exe: $((Get-FileHash nx-game.exe -Algorithm SHA256).Hash.ToLower())"
) | Set-Content -Encoding utf8 "$run\machine.txt"

foreach ($o in ($GameEnv -split ';' | Where-Object { $_ -match '^\s*\w+=' })) { $k, $v = $o.Split('=', 2); [Environment]::SetEnvironmentVariable($k.Trim(), $v.Trim(), 'Process') }
$argLine = (Get-Content -Raw -LiteralPath $ArgsFile).Trim().Replace('{RUN}', ($run -replace '\\', '/'))
$argLine | Set-Content -Encoding ascii "$run\args.txt"
$p = Start-Process -FilePath (Join-Path $PSScriptRoot 'nx-game.exe') -ArgumentList $argLine -WorkingDirectory $PSScriptRoot `
  -RedirectStandardOutput "$run\game.log" -RedirectStandardError "$run\game.err.log" -PassThru -WindowStyle Hidden
$null = $p.Handle   # keeps the handle open: without it ExitCode is empty once the process is gone
$started = Get-Date
"seconds,working_set_mb,private_mb,threads,handles" | Set-Content -Encoding ascii "$run\samples.csv"
while (-not $p.WaitForExit(10000)) {
  $p.Refresh()
  try { "{0},{1},{2},{3},{4}" -f [int]((Get-Date) - $started).TotalSeconds, [int]($p.WorkingSet64 / 1MB), [int]($p.PrivateMemorySize64 / 1MB), $p.Threads.Count, $p.HandleCount | Add-Content -Encoding ascii "$run\samples.csv" } catch { }
  if ($Minutes -gt 0 -and ((Get-Date) - $started).TotalMinutes -ge $Minutes) {
    "$(Get-Date -Format o) still running after $Minutes min: ended by force" | Add-Content -Encoding ascii "$run\close.txt"
    Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
    $p.WaitForExit(5000) | Out-Null
    break
  }
}
"$($p.ExitCode)" | Set-Content -Encoding ascii "$run\exit-code.txt"
"$(Get-Date -Format o) seconds: $([int]((Get-Date) - $started).TotalSeconds)" | Add-Content -Encoding ascii "$run\exit-code.txt"
Write-Host "finished, exit code $($p.ExitCode), logs in $run"
