# Brings the latest macOS and Linux builds into a hub's "clients" folder, so the
# hub hands them out (Help > Downloads, /install.sh, hs version --check).
#
#   .\tools\fetch-clients.ps1                                  # -> C:\Projects\hashstash-hub\bin\clients
#   .\tools\fetch-clients.ps1 -Clients D:\hshub\bin\clients -Repo you/hashstash
#
# The builds are made by the "build" workflow of the published source on GitHub
# (.github/workflows/build.yml). Needs the GitHub command line (gh), signed in.
# The hub notices the new files by itself: no restart.
param(
  [string]$Clients = "C:\Projects\hashstash-hub\bin\clients",
  [string]$Repo = "",
  [string]$Branch = "main",
  [string]$Run = ""
)
$ErrorActionPreference = "Stop"
if (-not (Get-Command gh -ErrorAction SilentlyContinue)) { throw "the GitHub command line (gh) is needed: https://cli.github.com" }
$repoArgs = @()
if ($Repo) { $repoArgs = @("--repo", $Repo) }
if (-not $Run) {
  $Run = gh run list @repoArgs --workflow build.yml --branch $Branch --status success --limit 1 --json databaseId --jq ".[0].databaseId"
  if (-not $Run) { throw "no successful run of the build workflow on $Branch yet" }
}
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("hashstash-clients-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force $tmp | Out-Null
try {
  gh run download $Run @repoArgs --dir $tmp
  if ($LASTEXITCODE -ne 0) { throw "gh run download failed for run $Run" }
  New-Item -ItemType Directory -Force $Clients | Out-Null
  $files = Get-ChildItem $tmp -Recurse -File
  foreach ($f in $files) { Copy-Item $f.FullName (Join-Path $Clients $f.Name) -Force }
  Write-Output "Run $Run -> $Clients"
  $files | Sort-Object Name | ForEach-Object { Write-Output ("  {0}  ({1:N0} bytes)" -f $_.Name, $_.Length) }
} finally {
  Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
