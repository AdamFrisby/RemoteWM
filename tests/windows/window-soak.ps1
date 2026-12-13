# Run on an isolated controller with one connected Host and a visible desktop shell.
# This changes focus every five seconds. Only use synthetic windows on a test desktop.
param(
    [Parameter(Mandatory=$true)][string]$Endpoint,
    [ValidateRange(10,604800)][int]$Seconds = 28800,
    [string]$Cli = 'remotewm.exe',
    [ValidateRange(0,2147483647)][int]$CoreProcessId = 0,
    [ValidateRange(0,2147483647)][int]$ShellProcessId = 0,
    [string]$OutputPath = (Join-Path $env:TEMP ("window-soak-" + [Guid]::NewGuid().ToString('N') + ".jsonl"))
)
$ErrorActionPreference = 'Stop'
function Get-TestProcess([string]$Name, [int]$ProcessId) {
    $matchesByName = @(Get-Process -Name $Name | Where-Object { !$ProcessId -or $_.Id -eq $ProcessId })
    if ($matchesByName.Count -ne 1) {
        throw "Expected one $Name process. Select the test processes with -CoreProcessId and -ShellProcessId."
    }
    return $matchesByName[0]
}
$core = Get-TestProcess 'remotewm-core' $CoreProcessId
$shell = Get-TestProcess 'remotewm-shell' $ShellProcessId
$windows = @(& $Cli --json window list $Endpoint | ConvertFrom-Json | ForEach-Object { $_ })
if ($LASTEXITCODE) { throw 'Could not list the Host windows.' }
$targets = @(
    ($windows | Where-Object title -like 'RemoteWM-file-drop*' | Select-Object -First 1).window_id
    ($windows | Where-Object title -eq 'RemoteWM-soak-motion' | Select-Object -First 1).window_id
)
if ($targets.Count -ne 2 -or !$targets[0] -or !$targets[1]) { throw 'Start both window fixtures on the Host.' }
$log = New-Item -ItemType File -Path $OutputPath
Write-Host "Recording samples to $($log.FullName)"
$watch = [Diagnostics.Stopwatch]::StartNew()
$index = 0
$previous = -1
$lastProgress = 0
do {
    $focus = $index % 2
    & $Cli window focus $Endpoint $targets[$focus] | Out-Null
    if ($LASTEXITCODE) { throw 'Window focus request failed.' }
    Start-Sleep -Seconds 5
    $metrics = @(& $Cli diagnostics metrics | ConvertFrom-Json | ForEach-Object { $_ })
    if ($LASTEXITCODE -or $metrics.Count -ne 1) { throw 'Expected metrics for exactly one session.' }
    $core.Refresh()
    $shell.Refresh()
    if ($shell.HasExited -or $core.HasExited) { throw 'Controller process exited.' }
    $r = $metrics[0]
    $elapsed = [int]$watch.Elapsed.TotalSeconds
    $sample = [ordered]@{
        timestamp = [DateTime]::UtcNow.ToString('o')
        elapsed = $elapsed
        focus = $focus
        state = $r.state
        frames = $r.frames_relayed
        reconnects = $r.reconnect_count
        coreMiB = [int]($core.WorkingSet64 / 1MB)
        shellMiB = [int]($shell.WorkingSet64 / 1MB)
    }
    Add-Content -LiteralPath $log.FullName -Value ($sample | ConvertTo-Json -Compress) -Encoding ASCII
    if ($r.state -notlike 'connected*') { throw 'Session left the connected state.' }
    if ($r.frames_relayed -gt $previous) { $lastProgress = $elapsed }
    if ($elapsed - $lastProgress -ge 30) { throw 'No frame progress for at least 30 seconds.' }
    $previous = $r.frames_relayed
    $index++
} while ($watch.Elapsed.TotalSeconds -lt $Seconds)
Write-Host "Finished $index samples in $elapsed seconds."
