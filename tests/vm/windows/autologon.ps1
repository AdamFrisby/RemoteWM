# Toggle console auto-logon on the RemoteWM Windows test VM (scripts/winvm.sh autologon on|off [user]).
# Runs over SSH as rwsadmin. Input arrives on stdin, never on the command line:
#   line 1: on | off
#   line 2: account name
#   line 3: password (only for "on")
$ErrorActionPreference = 'Stop'
$mode = [Console]::In.ReadLine()
$user = [Console]::In.ReadLine()
$wl = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
if ($mode -eq 'on') {
    $pw = [Console]::In.ReadLine()
    if (-not $pw) { throw 'no password on stdin' }
    Set-ItemProperty $wl -Name AutoAdminLogon -Value '1' -Type String
    Set-ItemProperty $wl -Name DefaultUserName -Value $user -Type String
    Set-ItemProperty $wl -Name DefaultDomainName -Value $env:COMPUTERNAME -Type String
    Set-ItemProperty $wl -Name DefaultPassword -Value $pw -Type String
    Remove-ItemProperty $wl -Name AutoLogonCount -ErrorAction SilentlyContinue
    # Windows Hello "passwordless" mode hides password auto-logon on Windows 11.
    $pl = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\PasswordLess\Device'
    if (-not (Test-Path $pl)) { New-Item $pl -Force | Out-Null }
    Set-ItemProperty $pl -Name DevicePasswordLessBuildVersion -Value 0 -Type DWord
    Write-Output "autologon on for $user"
} elseif ($mode -eq 'off') {
    Set-ItemProperty $wl -Name AutoAdminLogon -Value '0' -Type String
    Remove-ItemProperty $wl -Name DefaultPassword -ErrorAction SilentlyContinue
    Write-Output 'autologon off'
} else {
    throw "mode must be on or off, got '$mode'"
}
