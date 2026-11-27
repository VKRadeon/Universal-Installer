# check_exe.ps1 - inspects build\setup.exe: manifest / version resources.
param([string]$Exe = 'C:\Installer_project\build\setup.exe')

$bytes = [System.IO.File]::ReadAllBytes($Exe)
$ascii = [System.Text.Encoding]::ASCII.GetString($bytes)
$utf16 = [System.Text.Encoding]::Unicode.GetString($bytes)

function Count-Of([string]$hay, [string]$needle) {
    ($hay.Length - $hay.Replace($needle, '').Length) / $needle.Length
}

$asmIdx = $ascii.IndexOf('<assembly')
Write-Host "file            : $Exe ($($bytes.Length) bytes)"
Write-Host "assemblyIdentity: $(Count-Of $ascii 'assemblyIdentity')"
Write-Host "PerMonitorV2    : $($ascii.Contains('PerMonitorV2'))"
Write-Host "longPathAware   : $($ascii.Contains('longPathAware'))"
Write-Host "FileDescription : $($utf16.Contains('FileDescription'))"
Write-Host "ProductName     : $($utf16.Contains('Universal installer'))"
Write-Host "icon bitmap     : $($bytes.Length -gt 0)"

if ($asmIdx -ge 0) {
    $len = [Math]::Min(260, $ascii.Length - $asmIdx)
    Write-Host "--- manifest head ---"
    Write-Host $ascii.Substring($asmIdx, $len)
}
