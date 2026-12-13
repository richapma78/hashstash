# Starts this folder's hub whenever you log in to Windows, with no window.
#
#   .\autostart-hub.ps1            # set up (or update) the "hashstash hub" logon task
#   .\autostart-hub.ps1 -Remove    # take it away again
#
# The task runs as you (so the hub can use your saved GitHub login to publish) and
# needs no administrator rights. It runs run-hub.ps1 inside a headless console, so
# no command prompt flashes up, and run-hub.ps1 starts the hub again if it stops.
# start-hub.ps1 / stop-hub.ps1 start and stop it through the task once it is set up.
param([switch]$Remove)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$taskName = 'hashstash hub'
if ($Remove) {
  & (Join-Path $here 'stop-hub.ps1') | Out-Null
  Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
  Write-Output "logon task '$taskName' removed; the hub is stopped (start it by hand with start-hub.ps1)"
  exit 0
}
foreach ($file in 'run-hub.ps1', 'start-hub.ps1', 'stop-hub.ps1', 'bin\hshub.exe') {
  if (-not (Test-Path (Join-Path $here $file))) { throw "$file not found in ${here}: run tools\install-hub.ps1 first" }
}
$me = [Security.Principal.WindowsIdentity]::GetCurrent().Name
# conhost --headless gives PowerShell a console that is never shown.
$action = New-ScheduledTaskAction -Execute (Join-Path $env:SystemRoot 'System32\conhost.exe') -WorkingDirectory $here `
  -Argument ('--headless powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "{0}"' -f (Join-Path $here 'run-hub.ps1'))
$trigger = New-ScheduledTaskTrigger -AtLogOn -User $me
$principal = New-ScheduledTaskPrincipal -UserId $me -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew `
  -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable `
  -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1)
Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings `
  -Description "Keeps the hashstash hub in $here serving (run-hub.ps1). Set up by autostart-hub.ps1." -Force | Out-Null
Write-Output "logon task '$taskName' set up: the hub in $here starts, with no window, whenever $me logs in"
