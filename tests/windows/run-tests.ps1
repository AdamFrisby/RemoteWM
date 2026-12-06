# Runs every unit test binary of a Windows test bundle natively (scripts/winsdk.sh testbundle; ADR 0016) and exits
# non-zero when one fails. Used by the windows-controller workflow on windows-latest and in the Windows VM.
$ErrorActionPreference = 'Continue'
$env:QT_QPA_PLATFORM = 'offscreen'
# Linux desktop integration tests of the shell (XDG autostart, D-Bus global Leader, tar bundles): no Windows equivalent yet.
$shellFilter = '-Onboarding.GlobalLeaderActsLikeThePhysicalLeaderIncludingDoubleLeader:Onboarding.StartAtLoginWritesAndRemovesTheAutostartEntry:ProblemReport.*'
$failed = @()
foreach ($t in Get-ChildItem (Join-Path $PSScriptRoot '*_tests.exe')) {
  $env:GTEST_FILTER = if ($t.Name -eq 'remotewm_shell_tests.exe') { $shellFilter } else { '*' }
  # Qt Quick Test binaries look for their QML at the build machine's source path: point them at the bundle's copy.
  $extra = if ($t.Name -eq 'remotewm_panel_tests.exe') { @('-input', (Join-Path $PSScriptRoot 'panel')) } else { @() }
  $out = & $t.FullName @extra 2>&1 | Out-String
  $code = $LASTEXITCODE
  $summary = ($out -split "`n" | Where-Object { $_ -match '^\[  (PASSED|FAILED)  \]' }) -join ' '
  "{0,-40} exit={1} {2}" -f $t.Name, $code, $summary
  if ($code -ne 0) {
    $failed += $t.Name
    $out -split "`n" | Where-Object { $_ -match 'FAILED|Failure|Expected|Actual|Which is' } | Select-Object -First 40
  }
}
if ($failed.Count -gt 0) { "FAILED: $($failed -join ', ')"; exit 1 }
"all test binaries passed"
