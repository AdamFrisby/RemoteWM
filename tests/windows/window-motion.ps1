# Run on a disposable Host in the same interactive session as file-drop-fixture.ps1.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$form = New-Object Windows.Forms.Form
$form.Text = 'RemoteWM-soak-motion'
$form.ClientSize = New-Object Drawing.Size(430,110)
$clock = New-Object Windows.Forms.Label
$clock.Font = New-Object Drawing.Font('Consolas',24)
$clock.AutoSize = $true
$clock.Location = New-Object Drawing.Point(20,24)
$form.Controls.Add($clock)
$ticker = New-Object Windows.Forms.Timer
$ticker.Interval = 1000
$ticker.Add_Tick({$clock.Text = [DateTime]::UtcNow.ToString("HH:mm:ss 'UTC'")})
$ticker.Start()
try {
    [Windows.Forms.Application]::Run($form)
} finally {
    $ticker.Dispose()
    $form.Dispose()
}
