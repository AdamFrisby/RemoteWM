# Interactive Windows Host test. Run in an isolated desktop. Drag the form to copy a synthetic
# file out, or drop a file on it to show the resulting name and SHA-256 checksum.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$work = Join-Path ([IO.Path]::GetTempPath()) ('RemoteWM-drop-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
$source = Join-Path $work 'return.txt'
[IO.File]::WriteAllText($source, 'RemoteWM copy from Windows')
$form = New-Object Windows.Forms.Form
$form.Text = 'RemoteWM-file-drop'
$form.ClientSize = New-Object Drawing.Size(580,260)
$form.AllowDrop = $true
$form.BackColor = [Drawing.Color]::White
$script:message = 'Drag from this window to copy return.txt, or drop a file here.'
$form.Add_Paint({
    $_.Graphics.DrawString($script:message, $form.Font, [Drawing.Brushes]::Black, 12, 32)
})
$form.Add_DragEnter({
    if ($_.Data.GetDataPresent([Windows.Forms.DataFormats]::FileDrop)) {
        $_.Effect = [Windows.Forms.DragDropEffects]::Copy
    }
})
$form.Add_DragDrop({
    $paths = @($_.Data.GetData([Windows.Forms.DataFormats]::FileDrop))
    if ($paths.Length -ne 1 -or !(Test-Path -LiteralPath $paths[0] -PathType Leaf)) { return }
    $hash = (Get-FileHash -LiteralPath $paths[0] -Algorithm SHA256).Hash
    $script:message = [IO.Path]::GetFileName($paths[0]) + [Environment]::NewLine + $hash
    $form.Text = 'RemoteWM-file-drop ' + $hash
    $form.Invalidate()
})
$form.Add_MouseDown({
    if ($_.Button -eq [Windows.Forms.MouseButtons]::Left) {
        $files = New-Object Collections.Specialized.StringCollection
        [void]$files.Add($source)
        $data = New-Object Windows.Forms.DataObject
        $data.SetFileDropList($files)
        [void]$form.DoDragDrop($data, [Windows.Forms.DragDropEffects]::Copy)
    }
})
try {
    [Windows.Forms.Application]::Run($form)
} finally {
    $form.Dispose()
    Remove-Item -LiteralPath $source
    Remove-Item -LiteralPath $work
}
