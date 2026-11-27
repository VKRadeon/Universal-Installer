# test_uninstall.ps1 - end-to-end check of the step 3 features: the Programs
# and Features entry, the .reg payloads ([Package.N] RegFile and the shared
# [General] RegFile), the shortcuts, RunAfter/FinishLaunch and the uninstall
# flow.
#
# The script stages a self-contained copy of setup.exe in %TEMP%\installer_e2e
# (its own setup.ini - found by the <ExeName>.ini auto-detection -, two packages
# from the same fixture archive and two HKCU .reg payloads), walks the wizard the
# way a user does -
# the clicks are posted as WM_COMMAND /
# BN_CLICKED for IDC_NEXT (1002), exactly what the real "Next" button sends -
# verifies what the installation created and then runs
#
#   "<install dir>\unins000.exe" --uninstall --quiet
#
# to verify that the record, the shortcuts, the registry values, the
# Add/Remove entry and the installation folder are all gone again.
#
# The staging folder has no third_party\ anywhere above it and the wizard is
# started with it as the working directory, so this run also proves that
# setup.exe carries UnRAR64.dll inside its resources: the engine
# extracts it to %TEMP%\InstallerSetup_<pid>_<n> and the wizard removes that
# folder again before it exits.
#
# No administrator rights are needed: the sample installs into
# %LOCALAPPDATA% and the ARP entry lives in HKCU, so the whole run stays
# inside the current user.
#
# Run detached (it takes ~40 s):
#   cmd /c powershell -ExecutionPolicy Bypass -File tools\test_uninstall.ps1 > build\e2e.txt 2>&1
#
# The report is written to build\e2e_uninstall.txt; the exit code is the number
# of failed checks.

param(
    [string]$Root = 'C:\Installer_project'
)

$report = Join-Path $Root 'build\e2e_uninstall.txt'
Set-Content -LiteralPath $report -Value '' -Encoding utf8
$script:failures = 0

function Log([string]$text) {
    Write-Host $text
    Add-Content -LiteralPath $report -Value $text -Encoding utf8
}

function Check([string]$name, [bool]$ok, [string]$detail = '') {
    if ($ok) {
        Log ('PASS  {0}' -f $name)
        return
    }
    $script:failures++
    if ($detail) {
        Log ('FAIL  {0}  [{1}]' -f $name, $detail)
    } else {
        Log ('FAIL  {0}' -f $name)
    }
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class Clicker
{
    private delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")]
    private static extern bool EnumWindows(EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")]
    private static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")]
    private static extern bool IsWindowVisible(IntPtr hWnd);

    public static int Click(uint pid, int control_id)
    {
        int sent = 0;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd))
            {
                PostMessage(hWnd, 0x0111 /* WM_COMMAND */, (IntPtr)control_id, IntPtr.Zero);
                sent++;
            }
            return true;
        }, IntPtr.Zero);
        return sent;
    }
}
'@

$next = 1002

# ---- where everything will appear ----------------------------------------
$stage = Join-Path $env:TEMP 'installer_e2e'
$exe = Join-Path $stage 'setup.exe'
$regFile = Join-Path $stage 'extras.reg'
$sharedRegFile = Join-Path $stage 'shared.reg'
$appDir = Join-Path $env:LOCALAPPDATA 'InstallerStep3E2E\E2E Demo'
$marker = Join-Path $env:TEMP 'si_e2e_runafter.txt'
$finishMarker = Join-Path $env:TEMP 'si_e2e_finish.txt'
$desktopLnk = Join-Path ([Environment]::GetFolderPath('Desktop')) 'E2E Demo.lnk'
$startMenuDir = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\E2E Demo'
$startLnk = Join-Path $startMenuDir 'E2E Demo.lnk'
$arpKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\E2E Demo'
$appKey = 'HKCU:\Software\InstallerStep3E2E'
$sharedKey = 'HKCU:\Software\InstallerStep3E2E_Shared'
$embeddedPrefix = Join-Path $env:TEMP 'InstallerSetup_*'

# ---- clean up after a previous run ---------------------------------------
foreach ($path in @($stage, $appDir)) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Recurse -Force
    }
}
foreach ($path in @($marker, $finishMarker, $desktopLnk, $startLnk)) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Force
    }
}
foreach ($name in @($arpKey, $appKey, $sharedKey)) {
    if (Test-Path $name) {
        Remove-Item -Path $name -Recurse -Force
    }
}
# Leftovers of an interrupted earlier run would break the cleanup check below.
Get-ChildItem -Path $embeddedPrefix -Directory -ErrorAction SilentlyContinue |
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue

# ---- fixtures ------------------------------------------------------------
# build\fixtures is produced once by hand (see README) and is not committed.
$fixtures = @((Join-Path $Root 'build\fixtures\test.rar'))
$missing = @($fixtures | Where-Object { -not (Test-Path -LiteralPath $_) })
if ($missing.Count -gt 0) {
    foreach ($file in $missing) {
        Log ('FAIL  fixture missing: {0}' -f $file)
    }
    Log 'Put test.rar into build\fixtures\ and run the test again.'
    exit 1
}

# ---- stage a self-contained installer ------------------------------------
New-Item -ItemType Directory -Path $stage -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $Root 'build\setup.exe') -Destination $stage
Copy-Item -LiteralPath (Join-Path $Root 'build\fixtures\test.rar') -Destination $stage
Copy-Item -LiteralPath (Join-Path $Root 'samples\readme_en.txt') `
    -Destination (Join-Path $stage 'readme.txt')

$ini = @'
[General]
AppName=E2E Demo
AppVersion=1.2.3
Publisher=Step3 Test
DefaultInstallDir=%LOCALAPPDATA%\InstallerStep3E2E\E2E Demo
MainExecutable=app\docs\readme.txt
CreateDesktopShortcut=1
CreateStartMenuShortcut=1
RegFile=shared.reg
RunAfter=%SystemRoot%\System32\cmd.exe
RunAfterArgs=/c echo run-after-ok>"%TEMP%\si_e2e_runafter.txt"
RunAfterWait=1
FinishLaunchExe=%SystemRoot%\System32\cmd.exe
FinishLaunchArgs=/c echo finish-ok>"%TEMP%\si_e2e_finish.txt"
FinishLaunchName=Open the log
FinishLaunchChecked=1
Language=en

[Wizard]
ShowSplash=0
ShowWelcome=1
ShowReadme=1
ReadmeFile=readme.txt
ShowComponents=1
ShowFinish=1

[Package.0]
Name=Base files
Archive=test.rar
SubDir=app
Required=1

[Package.1]
Name=Extra files
Archive=test.rar
SubDir=extra
RegFile=extras.reg
Required=1
'@
# The manifest is named after the executable, so the run also proves the
# "<ExeName>.ini" auto-detection in installer_manifest_path() (ui_app/main.c).
Set-Content -LiteralPath (Join-Path $stage 'setup.ini') -Value $ini `
    -Encoding utf8

# The payload is written the way regedit exports it: UTF-16LE with a BOM.
$regText = @"
Windows Registry Editor Version 5.00

[HKEY_CURRENT_USER\Software\InstallerStep3E2E]
"Marker"="step3"
"Number"=dword:0000002a

[HKEY_CURRENT_USER\Software\InstallerStep3E2E\Child]
"Nested"=dword:00000001
"@
$utf16 = New-Object System.Text.UnicodeEncoding($false, $true)
[System.IO.File]::WriteAllText($regFile, `
    ($regText -replace "`r?`n", "`r`n"), $utf16)

# Shared payload from [General] RegFile: applied even if no package is chosen.
$sharedRegText = @"
Windows Registry Editor Version 5.00

[HKEY_CURRENT_USER\Software\InstallerStep3E2E_Shared]
"Marker"="shared"
"@
[System.IO.File]::WriteAllText($sharedRegFile, `
    ($sharedRegText -replace "`r?`n", "`r`n"), $utf16)


# ---- command line contract -----------------------------------------------
$cli = Start-Process -FilePath $exe -PassThru -Wait -WorkingDirectory $stage `
    -ArgumentList '--uninstall', (Join-Path $stage 'missing.dat'), '--quiet'
Check 'cli: --uninstall with a missing record exits 2' `
    ($cli.ExitCode -eq 2) "exit=$($cli.ExitCode)"

$cli = Start-Process -FilePath $exe -PassThru -Wait -WorkingDirectory $stage `
    -ArgumentList '--apply-reg', $regFile, '--apply-base', $stage
Check 'cli: --apply-reg exits 0' ($cli.ExitCode -eq 0) `
    "exit=$($cli.ExitCode)"
Check 'cli: --apply-reg skips the user part in the admin pass' `
    (-not (Test-Path 'HKCU:\Software\InstallerStep3E2E'))

# ---- run the wizard: welcome -> readme -> destination -> components ------
$proc = Start-Process -FilePath $exe -PassThru -WorkingDirectory $stage
Start-Sleep -Milliseconds 2500
foreach ($step in 1..4) {
    $sent = [Clicker]::Click([uint32]$proc.Id, $next)
    Log ('next {0}: sent to {1} window(s)' -f $step, $sent)
    Start-Sleep -Milliseconds 700
}

# The archives are small; the margin also covers RunAfterWait=1.
Start-Sleep -Milliseconds 8000

# Finish page -> Next closes the wizard
$sent = [Clicker]::Click([uint32]$proc.Id, $next)
Log ('finish: next sent to {0} window(s)' -f $sent)
if (-not $proc.WaitForExit(15000)) {
    Log 'finish: still running, clicking once more'
    [void][Clicker]::Click([uint32]$proc.Id, $next)
    if (-not $proc.WaitForExit(5000)) {
        $proc.Kill()
        $proc.WaitForExit()
    }
}
Check 'install: wizard exits with 0' ($proc.ExitCode -eq 0) `
    "exit=$($proc.ExitCode)"

# ---- what the installation created --------------------------------------
Check 'install: application folder' (Test-Path -LiteralPath $appDir) $appDir
Check 'install: unins000.exe' `
    (Test-Path -LiteralPath (Join-Path $appDir 'unins000.exe'))
Check 'install: uninstall.dat' `
    (Test-Path -LiteralPath (Join-Path $appDir 'uninstall.dat'))
Check 'install: files of package 0' `
    (Test-Path -LiteralPath (Join-Path $appDir 'app\docs\readme.txt'))
$extra = Join-Path $appDir 'extra'
Check 'install: files of package 1' `
    ((Test-Path -LiteralPath $extra) -and `
     (@(Get-ChildItem -LiteralPath $extra -Recurse -File).Count -gt 0))

Check 'install: desktop shortcut' (Test-Path -LiteralPath $desktopLnk) $desktopLnk
Check 'install: start menu shortcut' (Test-Path -LiteralPath $startLnk) $startLnk

$arp = $null
if (Test-Path $arpKey) { $arp = Get-ItemProperty -Path $arpKey }
Check 'install: ARP DisplayName' `
    ($null -ne $arp -and $arp.DisplayName -eq 'E2E Demo')
Check 'install: ARP DisplayVersion' `
    ($null -ne $arp -and $arp.DisplayVersion -eq '1.2.3')
Check 'install: ARP Publisher' `
    ($null -ne $arp -and $arp.Publisher -eq 'Step3 Test')
Check 'install: ARP UninstallString' `
    ($null -ne $arp -and $arp.UninstallString -like '*--uninstall*')
Check 'install: ARP QuietUninstallString' `
    ($null -ne $arp -and $arp.QuietUninstallString -like '*--quiet*')
Check 'install: ARP InstallLocation' `
    ($null -ne $arp -and $arp.InstallLocation -eq $appDir)

$appValues = $null
if (Test-Path $appKey) { $appValues = Get-ItemProperty -Path $appKey }
Check 'install: .reg value applied' `
    ($null -ne $appValues -and $appValues.Marker -eq 'step3')
Check 'install: .reg subkey applied' `
    (Test-Path 'HKCU:\Software\InstallerStep3E2E\Child')
$sharedValues = $null
if (Test-Path $sharedKey) { $sharedValues = Get-ItemProperty -Path $sharedKey }
Check 'install: shared [General] .reg applied' `
    ($null -ne $sharedValues -and $sharedValues.Marker -eq 'shared')
Check 'install: RunAfter was started' (Test-Path -LiteralPath $marker) $marker

# The Finish page start is asynchronous (no wait), give the shell a moment.
$finishOk = $false
for ($i = 0; $i -lt 40; $i++) {
    if ((Test-Path -LiteralPath $finishMarker) -and
        ((Get-Content -LiteralPath $finishMarker -Raw) -match 'finish-ok')) {
        $finishOk = $true
        break
    }
    Start-Sleep -Milliseconds 250
}
Check 'install: FinishLaunch ran on the Finish button' $finishOk $finishMarker


# ---- uninstall -----------------------------------------------------------
$unins = Join-Path $appDir 'unins000.exe'
$uproc = $null
if (Test-Path -LiteralPath $unins) {
    $uproc = Start-Process -FilePath $unins `
        -ArgumentList '--uninstall', '--quiet' -PassThru -Wait
}
$ucode = if ($null -ne $uproc) { $uproc.ExitCode } else { 'n/a' }
Check 'uninstall: unins000.exe --uninstall --quiet exits 0' `
    ($ucode -eq 0) "exit=$ucode"

# A running image cannot delete itself: the uninstaller starts a detached, hidden
# cmd.exe that waits ~3 s, deletes unins000.exe and then the folder that is empty
# by then (si_uninstall_schedule_cleanup).  The check therefore has to wait for
# that helper.
$folderGoneAfterMs = -1
for ($i = 0; $i -lt 60; $i++) {
    if (-not (Test-Path -LiteralPath $appDir)) {
        $folderGoneAfterMs = $i * 250
        break
    }
    Start-Sleep -Milliseconds 250
}
Log ('note: deferred cleanup finished after {0} ms' -f $folderGoneAfterMs)
Check 'uninstall: application folder removed' `
    (-not (Test-Path -LiteralPath $appDir)) $appDir
if (Test-Path -LiteralPath $appDir) {
    $left = @(Get-ChildItem -LiteralPath $appDir -Recurse -Force)
    Log ('leftovers: ' + (($left | ForEach-Object { $_.FullName }) -join ' | '))
}
Check 'uninstall: desktop shortcut removed' `
    (-not (Test-Path -LiteralPath $desktopLnk)) $desktopLnk
Check 'uninstall: start menu shortcut removed' `
    (-not (Test-Path -LiteralPath $startLnk)) $startLnk
Check 'uninstall: start menu folder removed' `
    (-not (Test-Path -LiteralPath $startMenuDir)) $startMenuDir
Check 'uninstall: ARP entry removed' (-not (Test-Path $arpKey)) $arpKey
Check 'uninstall: .reg values removed' (-not (Test-Path $appKey)) $appKey
Check 'uninstall: shared [General] .reg values removed' `
    (-not (Test-Path $sharedKey)) $sharedKey
Check 'install: embedded DLLs cleaned up' `
    (@(Get-ChildItem -Path $embeddedPrefix -Directory `
        -ErrorAction SilentlyContinue).Count -eq 0) 'leftover %TEMP%\InstallerSetup_*'

# ---- wrap up -------------------------------------------------------------
if (Test-Path -LiteralPath $stage) {
    Log ('note: the staged copy is kept in {0} for inspection' -f $stage)
}
Log ('checks failed: {0}' -f $script:failures)
exit $script:failures

