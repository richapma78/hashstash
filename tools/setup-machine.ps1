# Sets up this machine to work on hashstash: the settings a clone does not carry.
#
# .hs\config.toml and .mcp.json hold this machine's paths and test commands, so
# they are not stored: a fresh clone has a default config and no .mcp.json. With
# the default config hs verify only warns "no test command for cpp" and runs no
# C++ test, which looks like a pass.
#
#   .\tools\setup-machine.ps1 -Hub http://<hub host>:7420   # clone (or connect to) the hub's project and set up
#   .\tools\setup-machine.ps1                                # set up the clone this folder already holds
#   .\tools\setup-machine.ps1 -Check                         # report only, change nothing
#
# What it does:
#   1. finds hs.exe: -Hs, HS_EXE, .hs\client.json, ..\hashstash-hub\bin, a build of this tree, PATH
#   2. clones the project from the hub when the folder has no store yet; with -Hub, points origin at it
#   3. adds the C++ test commands to [tests] in .hs\config.toml where they are missing
#   4. writes the hashstash server into .mcp.json (other servers in it are kept)
#   5. reports the tools the build and the tests need
# Run it again at any time: it adds what is missing and leaves the rest alone.
# "hs discover" lists the hubs on this network.
param(
  [string]$Path = "",                 # project folder (gets .hs); default: the folder this script's tools\ is in
  [string]$Hub = "",                  # hub address, e.g. http://buildbox:7420
  [string]$Project = "hashstash",     # the project's name on the hub
  [string]$Hs = "",                   # hs.exe to use
  [string]$Deps = "",                 # folder of already fetched dependency sources (<name>-src), to build without downloading
  [string]$Agent = "",                # name to work under: set as HS_AGENT for the MCP server
  [switch]$Check
)
$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $Path) { $Path = $repo }
if (-not (Test-Path -LiteralPath $Path)) {
  if ($Check) { throw "$Path does not exist" }
  New-Item -ItemType Directory -Force $Path | Out-Null
}
$Path = (Resolve-Path -LiteralPath $Path).Path
$missing = 0
# To the console, not the pipeline: functions that return a value report through it too.
function Say([string]$mark, [string]$text) { Write-Host ("{0,-8} {1}" -f $mark, $text) }
function Write-Text([string]$file, [string]$text) { [IO.File]::WriteAllText($file, $text, (New-Object Text.UTF8Encoding $false)) }
function Slashes([string]$p) { return $p -replace '\\', '/' }
# ConvertTo-Json as Windows PowerShell 5.1 writes it, with two-space indentation.
function Format-Json([string]$json) {
  $depth = 0
  $out = foreach ($l in ($json -split "`r?`n")) {
    $line = $l.Trim()
    if ($line -match '^[\}\]]') { $depth-- }
    ('  ' * $depth) + ($line -replace '":\s+', '": ')
    if ($line -match '[\{\[]$') { $depth++ }
  }
  return ($out -join "`n")
}

# ---- 1. hs.exe -----------------------------------------------------------------
function Find-Hs {
  if ($Hs) {
    if (-not (Test-Path -LiteralPath $Hs)) { throw "-Hs $Hs does not exist" }
    return (Resolve-Path -LiteralPath $Hs).Path
  }
  $candidates = @()
  if ($env:HS_EXE) { $candidates += $env:HS_EXE }
  $client = Join-Path $Path '.hs\client.json'
  if (Test-Path -LiteralPath $client) {
    try { $candidates += (Get-Content -Raw -LiteralPath $client | ConvertFrom-Json).executable } catch { }
  }
  $candidates += (Join-Path (Split-Path -Parent $Path) 'hashstash-hub\bin\hs.exe')
  $candidates += (Join-Path $repo 'build\hs.exe')
  foreach ($c in $candidates) {
    if ($c -and (Test-Path -LiteralPath $c)) { return (Resolve-Path -LiteralPath $c).Path }
  }
  $onPath = Get-Command hs.exe -ErrorAction SilentlyContinue
  if ($onPath) { return $onPath.Source }
  return $null
}
$hsExe = Find-Hs
if (-not $hsExe) {
  Say 'MISSING' 'hs.exe. Build it (cmake -B build -G Ninja; cmake --build build), install a hub from the build (tools\install-hub.ps1), or name it with -Hs.'
  exit 1
}
Say 'ok' "hs.exe: $hsExe"
if ($Agent) { $env:HS_AGENT = $Agent }

# ---- 2. the store, and its hub ---------------------------------------------------
$url = ''
if ($Hub) {
  $url = $Hub.TrimEnd('/')
  if ($url -notmatch ('/' + [regex]::Escape($Project) + '$')) { $url = "$url/$Project" }
}
$store = Join-Path $Path '.hs\store.db'
if (-not (Test-Path -LiteralPath $store)) {
  if (-not $url) {
    Say 'MISSING' "a store in $Path. Give -Hub http://<host>:7420 to clone $Project from a hub (hs discover lists the hubs on this network)."
    exit 1
  }
  if ($Check) {
    Say 'would' "clone $url into $Path"
    exit 0
  }
  & $hsExe clone $url $Path
  if ($LASTEXITCODE -ne 0) { throw "hs clone $url failed" }
  Say 'added' "store cloned from $url"
} else {
  Push-Location -LiteralPath $Path
  try {
    $origin = ''
    foreach ($line in (& $hsExe remote)) { if ($line -match '^origin\s+(\S+)') { $origin = $Matches[1].TrimEnd('/') } }
    if ($url -and $origin -ne $url) {
      if ($Check) { Say 'would' "point origin at $url (now: $origin)" }
      else {
        & $hsExe remote add origin $url | Out-Null
        Say 'changed' "origin -> $url (was: $origin)"
      }
    } elseif ($origin) { Say 'ok' "store: $Path, hub $origin" }
    else { Say 'note' "store: $Path has no hub (hs remote add origin http://<host>:7420/$Project)" }
  } finally { Pop-Location }
}

# ---- 3. [tests] in .hs\config.toml -------------------------------------------------
# Adds "key = value" to [section] for every key that has no line of its own there.
function Add-ConfigKeys([string]$file, [string]$section, $pairs) {
  $raw = [IO.File]::ReadAllText($file)
  $eol = "`n"
  if ($raw.Contains("`r`n")) { $eol = "`r`n" }
  $lines = New-Object System.Collections.Generic.List[string]
  foreach ($l in ($raw -split "`r?`n")) { $lines.Add($l) }
  if ($lines.Count -gt 0 -and $lines[$lines.Count - 1] -eq '') { $lines.RemoveAt($lines.Count - 1) }
  $start = -1
  for ($i = 0; $i -lt $lines.Count; $i++) { if ($lines[$i] -match ('^\s*\[' + [regex]::Escape($section) + '\]')) { $start = $i; break } }
  if ($start -lt 0) {
    $lines.Add('')
    $lines.Add("[$section]")
    $start = $lines.Count - 1
  }
  $end = $lines.Count
  for ($i = $start + 1; $i -lt $lines.Count; $i++) { if ($lines[$i] -match '^\s*\[') { $end = $i; break } }
  $added = @()
  foreach ($key in $pairs.Keys) {
    $has = $false
    for ($i = $start + 1; $i -lt $end; $i++) { if ($lines[$i] -match ('^\s*' + [regex]::Escape($key) + '\s*=')) { $has = $true; break } }
    if (-not $has) { $added += $key }
  }
  if ($added.Count -eq 0) { return $added }
  $at = $end
  while ($at -gt $start + 1 -and $lines[$at - 1].Trim() -eq '') { $at-- }
  foreach ($key in $added) {
    $lines.Insert($at, "$key = $($pairs[$key])")
    $at++
  }
  if (-not $Check) { Write-Text $file (($lines -join $eol) + $eol) }
  return $added
}
# Dependency sources already on this machine, so the verify build need not download them.
function Find-Deps {
  foreach ($d in @($Deps, (Join-Path $Path 'build\_deps'), (Join-Path $repo 'build\_deps'))) {
    if ($d -and (Test-Path -LiteralPath (Join-Path $d 'sqlite-src'))) { return (Resolve-Path -LiteralPath $d).Path }
  }
  return $null
}
$config = Join-Path $Path '.hs\config.toml'
if (Test-Path -LiteralPath $config) {
  $flags = ''
  $deps = Find-Deps
  if ($deps) {
    $names = @()
    $declared = Join-Path $repo 'cmake\deps.cmake'
    if (Test-Path -LiteralPath $declared) {
      $names = [regex]::Matches((Get-Content -Raw -LiteralPath $declared), 'FetchContent_Declare\(\s*(\w+)') | ForEach-Object { $_.Groups[1].Value }
    } else {
      $names = Get-ChildItem -LiteralPath $deps -Directory -Filter '*-src' | ForEach-Object { $_.Name -replace '-src$', '' }
    }
    foreach ($n in $names) {
      $src = Join-Path $deps "$n-src"
      if (Test-Path -LiteralPath $src) { $flags += " -DFETCHCONTENT_SOURCE_DIR_$($n.ToUpper())=$(Slashes $src)" }
    }
  }
  $jobs = [Math]::Max(2, [Environment]::ProcessorCount)
  $tests = [ordered]@{
    'cpp_build' = "`"cmake -S . -B ../build -G Ninja -DCMAKE_BUILD_TYPE=Release$flags && cmake --build ../build -j $jobs`""
    'cpp'       = '"..\build\hs_tests.exe {tests}"'
    'cpp_join'  = '","'
  }
  $added = @(Add-ConfigKeys $config 'tests' $tests)
  if ($added.Count -eq 0) { Say 'ok' '.hs\config.toml has the C++ test commands' }
  else {
    $what = '.hs\config.toml [tests]: ' + ($added -join ', ')
    if ($Check) { Say 'would' "add to $what" } else { Say 'added' $what }
    if ($deps) { Say 'note' "the verify build uses the dependency sources in $deps" }
    else { Say 'note' 'the first hs verify downloads the dependency sources (give -Deps <folder> to use ones already fetched)' }
  }
} else {
  Say 'MISSING' "$config"
  $missing++
}

# ---- 4. .mcp.json ------------------------------------------------------------------
$mcpFile = Join-Path $Path '.mcp.json'
$mcp = $null
if (Test-Path -LiteralPath $mcpFile) {
  try { $mcp = Get-Content -Raw -LiteralPath $mcpFile | ConvertFrom-Json } catch { throw "$mcpFile is not valid JSON: fix or remove it, then run this again" }
}
if (-not $mcp) { $mcp = New-Object psobject }
if (-not $mcp.PSObject.Properties['mcpServers']) { $mcp | Add-Member -NotePropertyName mcpServers -NotePropertyValue (New-Object psobject) }
$command = Slashes $hsExe
$entry = $mcp.mcpServers.PSObject.Properties['hashstash']
$same = $entry -and $entry.Value.command -eq $command -and (@($entry.Value.args) -join ' ') -eq 'mcp'
if ($same -and $Agent) { $same = $entry.Value.PSObject.Properties['env'] -and $entry.Value.env.HS_AGENT -eq $Agent }
if ($same) { Say 'ok' ".mcp.json: hashstash -> $command mcp" }
else {
  $server = New-Object psobject
  if ($entry) { $server = $entry.Value }
  $server | Add-Member -Force -NotePropertyName command -NotePropertyValue $command
  $server | Add-Member -Force -NotePropertyName args -NotePropertyValue @('mcp')
  if ($Agent) { $server | Add-Member -Force -NotePropertyName env -NotePropertyValue ([pscustomobject]@{ HS_AGENT = $Agent }) }
  $mcp.mcpServers | Add-Member -Force -NotePropertyName hashstash -NotePropertyValue $server
  if ($Check) { Say 'would' "write .mcp.json: hashstash -> $command mcp" }
  else {
    Write-Text $mcpFile ((Format-Json ($mcp | ConvertTo-Json -Depth 20)) + "`n")
    Say 'added' ".mcp.json: hashstash -> $command mcp (restart the assistant to load it)"
  }
}

# ---- 5. tools ------------------------------------------------------------------------
function Need([string]$what, [string[]]$commands, [string]$why, [string]$get) {
  foreach ($c in $commands) {
    $found = Get-Command $c -ErrorAction SilentlyContinue
    if ($found) { Say 'ok' "${what}: $($found.Source)"; return }
  }
  Say 'MISSING' "$what ($why). $get"
  $script:missing++
}
Need 'cmake' @('cmake.exe') 'hs verify builds the C++ tests with it' 'winget install Kitware.CMake'
Need 'ninja' @('ninja.exe') 'the build commands use the Ninja generator' 'winget install Ninja-build.Ninja'
Need 'C++ compiler' @('g++.exe', 'clang++.exe', 'cl.exe') 'C++20, on PATH in the shell hs verify runs in' 'winget install BrechtSanders.WinLibs.POSIX.UCRT, then add its mingw64\bin to PATH'
Need 'python' @('python.exe') 'the Python sample tests' 'winget install Python.Python.3.13'
$python = Get-Command python.exe -ErrorAction SilentlyContinue
if ($python) {
  $ErrorActionPreference = 'Continue'
  & $python.Source -c "import pytest" 2>$null
  $hasPytest = $LASTEXITCODE -eq 0
  $ErrorActionPreference = 'Stop'
  if ($hasPytest) { Say 'ok' 'pytest' } else { Say 'MISSING' 'pytest (hs verify runs Python tests with it). python -m pip install pytest'; $missing++ }
}
Need 'node' @('node.exe', 'node.cmd', 'node') 'only for the VS Code extension and its tests' 'winget install OpenJS.NodeJS.LTS'

Write-Output ''
if ($missing) { Write-Output "$missing thing(s) missing: see MISSING above." }
if ($Check) { Write-Output 'Checked only: nothing was changed.' }
else {
  Write-Output "Next, in ${Path}:  hs pull;  hs verify   (set HS_AGENT to the name you work under first)"
}
if ($missing) { exit 1 }
exit 0
