# First-boot configuration of the RemoteWM Windows 11 test VM (scripts/winvm.sh create).
# Runs as SYSTEM from the RWS-FirstBoot scheduled task (registered during the specialize pass) at every boot
# until it has completed once. Progress goes to C:\rws-setup\firstboot.log and to COM1, which the host
# captures in <vm dir>/logs/serial.log. Never logs secrets (it never sees passwords: accounts come from
# autounattend.xml, the SSH key is public).
$ErrorActionPreference = 'Continue'
$Root = 'C:\rws-setup'
$LogFile = Join-Path $Root 'firstboot.log'
$DoneFile = Join-Path $Root 'firstboot.done'

$script:Com = $null
try {
    $script:Com = New-Object System.IO.Ports.SerialPort 'COM1', 115200, 'None', 8, 'One'
    $script:Com.Open()
} catch { $script:Com = $null }

function Log([string]$msg) {
    $line = '{0:yyyy-MM-ddTHH:mm:ss} {1}' -f (Get-Date), $msg
    Add-Content -Path $LogFile -Value $line -Encoding ascii
    if ($script:Com) { try { $script:Com.WriteLine("RWS: $line") } catch {} }
}

function Reg([string]$path, [string]$name, $value, [string]$type = 'DWord') {
    try {
        if (-not (Test-Path $path)) { New-Item -Path $path -Force | Out-Null }
        New-ItemProperty -Path $path -Name $name -Value $value -PropertyType $type -Force | Out-Null
    } catch { Log "WARN reg $path\$name : $_" }
}

if (Test-Path $DoneFile) { Log 'already configured'; Log 'RWS-SETUP-DONE'; exit 0 }
Log 'firstboot start'

$cfg = @{}
Get-Content (Join-Path $Root 'accounts.txt') | ForEach-Object {
    if ($_ -match '^\s*(\w+)\s*=\s*(\S+)\s*$') { $cfg[$Matches[1]] = $Matches[2] }
}
$AdminUser = $cfg['admin']; $StdUser = $cfg['user']
Log "accounts: admin=$AdminUser user=$StdUser"

# The task can fire during OOBE, before the unattended accounts exist. Wait for them.
for ($i = 0; $i -lt 360; $i++) {
    if ((Get-LocalUser -Name $StdUser -ErrorAction SilentlyContinue) -and
        (Get-LocalUser -Name $AdminUser -ErrorAction SilentlyContinue)) { break }
    if ($i % 6 -eq 0) { Log 'waiting for accounts (OOBE still running)' }
    Start-Sleep -Seconds 10
}
# Let OOBE finish its own reboot-free tail before we start changing services.
Start-Sleep -Seconds 30

# --- Network: private profile so inbound rules for 'Private' apply too.
try { Get-NetConnectionProfile | Set-NetConnectionProfile -NetworkCategory Private } catch { Log "WARN netprofile: $_" }

# --- Remote Desktop with NLA.
$ts = 'HKLM:\SYSTEM\CurrentControlSet\Control\Terminal Server'
Reg $ts 'fDenyTSConnections' 0
Reg "$ts\WinStations\RDP-Tcp" 'UserAuthentication' 1
try { Enable-NetFirewallRule -Group '@FirewallAPI.dll,-28752' } catch { Log "WARN rdp firewall: $_" }
foreach ($u in @($AdminUser, $StdUser)) {
    try { Add-LocalGroupMember -SID 'S-1-5-32-555' -Member $u -ErrorAction Stop } catch { Log "note: add $u to Remote Desktop Users: $_" }
}
Log 'RDP enabled (NLA), users in Remote Desktop Users'

# --- RemoteApp for unlisted programs (client SKUs honour both the allow-list switch and the policy).
Reg 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Terminal Server\TSAppAllowList' 'fDisabledAllowList' 1
Reg 'HKLM:\SOFTWARE\Policies\Microsoft\Windows NT\Terminal Services' 'fAllowUnlistedRemotePrograms' 1
Log 'RemoteApp: unlisted programs allowed'

# --- No sleep, no display-off, no hibernate/fast startup; power button = shut down (ACPI stop from host).
& powercfg.exe /change standby-timeout-ac 0
& powercfg.exe /change monitor-timeout-ac 0
& powercfg.exe /change hibernate-timeout-ac 0
& powercfg.exe /hibernate off
& powercfg.exe /setacvalueindex SCHEME_CURRENT SUB_BUTTONS PBUTTONACTION 3
& powercfg.exe /setacvalueindex SCHEME_CURRENT SUB_NONE CONSOLELOCK 0
& powercfg.exe /setactive SCHEME_CURRENT
Reg 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System' 'InactivityTimeoutSecs' 0
Reg 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System' 'shutdownwithoutlogon' 1
# Screen saver / lock off for every future profile (none has logged on yet): edit the Default user hive.
& reg.exe load 'HKU\RwsDefault' 'C:\Users\Default\NTUSER.DAT' | Out-Null
Reg 'Registry::HKEY_USERS\RwsDefault\Software\Policies\Microsoft\Windows\Control Panel\Desktop' 'ScreenSaveActive' '0' 'String'
Reg 'Registry::HKEY_USERS\RwsDefault\Software\Policies\Microsoft\Windows\Control Panel\Desktop' 'ScreenSaverIsSecure' '0' 'String'
Reg 'Registry::HKEY_USERS\RwsDefault\Control Panel\Desktop' 'ScreenSaveActive' '0' 'String'
[GC]::Collect(); Start-Sleep -Seconds 1
& reg.exe unload 'HKU\RwsDefault' | Out-Null
# Quicker first logons over RDP.
Reg 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon' 'EnableFirstLogonAnimation' 0
Reg 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\OOBE' 'DisablePrivacyExperience' 1
Log 'power/lock settings applied'

# --- Windows Update: notify only, never reboot on its own.
$au = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate\AU'
Reg $au 'NoAutoRebootWithLoggedOnUsers' 1
Reg $au 'AUOptions' 2
Reg 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate' 'SetActiveHours' 1
Reg 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate' 'ActiveHoursStart' 0
Reg 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate' 'ActiveHoursEnd' 23
Log 'Windows Update: notify only, no auto reboot'

# --- Audio (an ich9-intel-hda codec is attached, RDP audio redirection uses the service too).
foreach ($svc in 'AudioEndpointBuilder', 'Audiosrv') {
    try { Set-Service $svc -StartupType Automatic; Start-Service $svc } catch { Log "WARN audio $svc : $_" }
}
Log 'audio service enabled'

# --- OpenSSH Server: Windows capability first, Win32-OpenSSH MSI as fallback.
function Test-Sshd { [bool](Get-Service sshd -ErrorAction SilentlyContinue) }
if (-not (Test-Sshd)) {
    Log 'installing OpenSSH.Server capability (Windows Update / FoD)'
    $job = Start-Job { Add-WindowsCapability -Online -Name 'OpenSSH.Server~~~~0.0.1.0' }
    if (Wait-Job $job -Timeout 1800) { Log ("capability result: " + ((Receive-Job $job -ErrorAction SilentlyContinue | Out-String).Trim() -replace '\s+', ' ')) }
    else { Log 'capability install timed out'; Stop-Job $job }
}
if (-not (Test-Sshd)) {
    Log 'falling back to Win32-OpenSSH MSI'
    try {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $msi = Get-ChildItem $Root -Filter 'OpenSSH-Win64*.msi' -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $msi) {
            $rel = Invoke-RestMethod -UseBasicParsing 'https://api.github.com/repos/PowerShell/Win32-OpenSSH/releases/latest'
            $asset = $rel.assets | Where-Object { $_.name -match '^OpenSSH-Win64-v.*\.msi$' } | Select-Object -First 1
            $dst = Join-Path $Root $asset.name
            Invoke-WebRequest -UseBasicParsing $asset.browser_download_url -OutFile $dst
            $msi = Get-Item $dst
        }
        $p = Start-Process msiexec.exe -ArgumentList '/i', "`"$($msi.FullName)`"", '/qn', '/norestart' -Wait -PassThru
        Log "msiexec exit $($p.ExitCode)"
    } catch { Log "ERROR OpenSSH MSI: $_" }
}
if (Test-Sshd) {
    Set-Service sshd -StartupType Automatic
    Start-Service sshd; Start-Sleep -Seconds 3; Stop-Service sshd   # first start generates host keys + sshd_config
    $sshDir = 'C:\ProgramData\ssh'
    $conf = Join-Path $sshDir 'sshd_config'
    $body = Get-Content $conf | Where-Object { $_ -notmatch '^\s*(PasswordAuthentication|PubkeyAuthentication|KbdInteractiveAuthentication)\b' }
    $head = @('# RWS test VM: key-only logins', 'PubkeyAuthentication yes', 'PasswordAuthentication no', 'KbdInteractiveAuthentication no', '')
    Set-Content -Path $conf -Value ($head + $body) -Encoding ascii
    $ak = Join-Path $sshDir 'administrators_authorized_keys'
    Copy-Item (Join-Path $Root 'admin_authorized_keys') $ak -Force
    # sshd ignores this file unless only Administrators and SYSTEM can access it.
    & icacls.exe $ak /inheritance:r /grant '*S-1-5-32-544:F' /grant '*S-1-5-18:F' | Out-Null
    Reg 'HKLM:\SOFTWARE\OpenSSH' 'DefaultShell' 'C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe' 'String'
    if (-not (Get-NetFirewallRule -Name 'RWS-OpenSSH-In' -ErrorAction SilentlyContinue)) {
        New-NetFirewallRule -Name 'RWS-OpenSSH-In' -DisplayName 'OpenSSH Server (RWS test VM)' -Direction Inbound -Protocol TCP -LocalPort 22 -Action Allow -Profile Any | Out-Null
    }
    Start-Service sshd
    Log "sshd: $((Get-Service sshd).Status), key-only, default shell PowerShell"
} else {
    Log 'ERROR sshd not installed; will retry at next boot'
    exit 1
}

# --- Ports reserved for remotewm-host (companion 7443 / agent 7444) are opened by that stream, not here.

# --- Remove the copies of the answer file Windows keeps (they contain the account passwords).
foreach ($f in 'C:\Windows\Panther\unattend.xml', 'C:\Windows\Panther\Unattend\unattend.xml', 'C:\Windows\Panther\autounattend.xml') {
    if (Test-Path $f) { Remove-Item $f -Force -ErrorAction SilentlyContinue; Log "removed $f" }
}

Set-Content -Path $DoneFile -Value (Get-Date -Format o) -Encoding ascii
& schtasks.exe /change /tn RWS-FirstBoot /disable | Out-Null
Log 'RWS-SETUP-DONE'
if ($script:Com) { $script:Com.Close() }
