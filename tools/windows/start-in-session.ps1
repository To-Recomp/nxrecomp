# Starts run.ps1 once, now, in the logged-in user's desktop session (an SSH session has no desktop: a game started from it has no window).
# Used by run.sh (--desktop: the user's desktop session; otherwise a session of its own, which outlives the SSH connection that started it).
#
#   powershell -ExecutionPolicy Bypass -File start-in-session.ps1 [-Label NAME] [-Script run.ps1] [-ArgsFile args.txt] [-Minutes N] [-GameEnv LIST] [-NoDesktop] [-TaskName NAME]
#
# Registers a one-shot scheduled task that runs as the current user, and starts it. By default only while that user is logged on, in that user's
# desktop session (windows are visible). With -NoDesktop it runs whether or not the user is logged on, in a non-interactive session (no window
# on screen, no password stored); a program started from an SSH session would be ended when the connection closes.
param([string]$Label = 'run', [string]$Script = 'run.ps1', [string]$ArgsFile = 'args.txt', [double]$Minutes = 0, [string]$GameEnv = '', [switch]$NoDesktop, [string]$TaskName = 'NxrtRun')
$ErrorActionPreference = 'Stop'
$file = Join-Path $PSScriptRoot $Script
if (-not (Test-Path $file)) { throw "$file is missing" }
$arg = '-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "{0}" -Label {1} -ArgsFile "{2}" -Minutes {3}' -f $file, $Label, $ArgsFile, $Minutes
if ($GameEnv -ne '') { $arg += ' -GameEnv "{0}"' -f $GameEnv }   # an empty value would be dropped from a command line and swallow the next parameter
$action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $arg -WorkingDirectory $PSScriptRoot
$principal = New-ScheduledTaskPrincipal -UserId $env:USERNAME -LogonType $(if ($NoDesktop) { 'S4U' } else { 'Interactive' })
# Priority 4 is Normal (the default, 7, is below normal); no time limit.
$settings = New-ScheduledTaskSettingsSet -Priority 4 -ExecutionTimeLimit ([TimeSpan]::Zero) -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
Register-ScheduledTask -TaskName $TaskName -Action $action -Principal $principal -Settings $settings -Force | Out-Null
Start-ScheduledTask -TaskName $TaskName
Start-Sleep -Seconds 3
(Get-ScheduledTask -TaskName $TaskName).State
