# Stops the hub started by start-hub.ps1 or by the logon task (autostart-hub.ps1).
# Only this folder's server is stopped: other hshub processes, such as a publish
# in progress, are left alone.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
# The keeper first, or it starts the server again.
$task = Get-ScheduledTask -TaskName 'hashstash hub' -ErrorAction SilentlyContinue
if ($task -and $task.State -eq 'Running') { Stop-ScheduledTask -TaskName 'hashstash hub' }
Get-CimInstance Win32_Process -Filter "Name='powershell.exe'" |
  Where-Object { $_.CommandLine -like "*$here\run-hub.ps1*" } |
  ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Get-CimInstance Win32_Process -Filter "Name='hshub.exe'" |
  Where-Object { $_.ExecutablePath -like "$here\bin\*" -and $_.CommandLine -match '\sserve\s' } |
  ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
Write-Output "hub stopped"
