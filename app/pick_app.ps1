param()

Add-Type -AssemblyName System.Windows.Forms
$dialog = New-Object System.Windows.Forms.OpenFileDialog
$dialog.Title = 'Select XStreaming.exe'
$dialog.Filter = 'XStreaming.exe|XStreaming.exe|Programs (*.exe)|*.exe'
$dialog.CheckFileExists = $true
$dialog.Multiselect = $false
$dialog.RestoreDirectory = $true

while ($true) {
    if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { exit 0 }
    if ([IO.Path]::GetFileName($dialog.FileName) -ieq 'XStreaming.exe') {
        [Console]::Out.Write($dialog.FileName)
        exit 0
    }
    [System.Windows.Forms.MessageBox]::Show(
        'Please select XStreaming.exe (the XStreaming app), not xflow.exe or xstreaming-engine.exe.',
        'XFlow for XStreaming') | Out-Null
}
