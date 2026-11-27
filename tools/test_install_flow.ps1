# test_install_flow.ps1 - walks the whole wizard with simulated clicks and
# checks that a successful installation ends with exit code 0.
#
# The clicks are posted as WM_COMMAND / BN_CLICKED for IDC_NEXT (1002), which is
# exactly what the real "Далее"/"Next" button sends, so the code path is the same.
#
# The archives the manifest in samples\ names are not part of the repository, so
# the test stages a copy of build\setup.exe in %TEMP%\installer_flow together
# with build\fixtures\test.rar (three files) and a small installer.ini.  It then
# installs into %LOCALAPPDATA%\InstallerFlowE2E\Flow Demo, checks the unpacked
# files and removes everything again through unins000.exe.
#
# Run detached (it takes ~25 s):
#   cmd /c powershell -ExecutionPolicy Bypass -File tools\test_install_flow.ps1 > build\install_flow.txt 2>&1
#
# Exit code 0 means every check passed: welcome -> readme -> destination ->
# components -> installing -> finish -> exit 0 -> uninstall.

param(
    [string]$Root = 'C:\Installer_project'
)

$script:failures = 0

function Check([string]$name, [bool]$ok, [string]$detail = '') {
    if ($ok) {
        Write-Host ('PASS  {0}' -f $name)
        return
    }
    $script:failures++
    if ($detail) {
        Write-Host ('FAIL  {0}  [{1}]' -f $name, $detail)
    } else {
        Write-Host ('FAIL  {0}' -f $name)
    }
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class Clicker
{
    private delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")]
    private static extern bool EnumWindows(EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll")]
    private static extern bool EnumChildWindows(IntPtr parent, EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")]
    private static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll")]
    private static extern bool IsWindowVisible(IntPtr hWnd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetWindowTextW(IntPtr hWnd, StringBuilder text, int count);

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

    /* The wizard window: the first visible top-level window of the process.
       (Not called "Main": Add-Type then treats it as a C# entry point and the
       CS0028 warning fails the compilation.) */
    public static IntPtr WizardWindow(uint pid)
    {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd))
            {
                found = hWnd;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    /* Texts of the visible controls of a window, " / "-separated. */
    public static string ChildTexts(IntPtr parent)
    {
        StringBuilder all = new StringBuilder();
        EnumChildWindows(parent, delegate(IntPtr hWnd, IntPtr lParam)
        {
            if (IsWindowVisible(hWnd))
            {
                StringBuilder text = new StringBuilder(256);
                GetWindowTextW(hWnd, text, text.Capacity);
                if (text.Length > 0) all.Append(text.ToString()).Append(" / ");
            }
            return true;
        }, IntPtr.Zero);
        return all.ToString();
    }

    /* Titles of the visible windows of the process, for a failed run. */
    public static string Titles(uint pid)
    {
        StringBuilder all = new StringBuilder();
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd))
            {
                StringBuilder text = new StringBuilder(256);
                GetWindowTextW(hWnd, text, text.Capacity);
                if (all.Length > 0) all.Append(" | ");
                all.Append(text.ToString());
            }
            return true;
        }, IntPtr.Zero);
        return all.ToString();
    }
}
'@

function Show-Page($proc) {
    $window = [Clicker]::WizardWindow([uint32]$proc.Id)
    if ($window -eq [IntPtr]::Zero) { return 'no window' }
    return ([Clicker]::ChildTexts($window))
}

# ---- the stage: setup.exe + archive + manifest ---------------------------
$next = 1002
$stage = Join-Path $env:TEMP 'installer_flow'
$dest = Join-Path $env:LOCALAPPDATA 'InstallerFlowE2E\Flow Demo'
$arp = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Flow Demo'

foreach ($path in @($stage, $dest)) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Recurse -Force
    }
}
if (Test-Path $arp) {
    Remove-Item -Path $arp -Recurse -Force
}

$archive = Join-Path $Root 'build\fixtures\test.rar'
if (-not (Test-Path -LiteralPath $archive)) {
    Write-Host "fixture missing: $archive (three files: docs\readme.txt, big.bin, Файлы\Привет мир.txt)"
    exit 1
}

New-Item -ItemType Directory -Path $stage -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $Root 'build\setup.exe') -Destination $stage
Copy-Item -LiteralPath $archive -Destination $stage
Copy-Item -LiteralPath (Join-Path $Root 'samples\readme_en.txt') `
    -Destination (Join-Path $stage 'readme.txt')

# FinishLaunchChecked=0 keeps the "launch" box off, so Finish only closes the
# wizard; the shortcuts are off as well - the test must not touch the desktop.
$ini = @"
[General]
AppName=Flow Demo
AppVersion=1.0
DefaultInstallDir=$dest
MainExecutable=app\docs\readme.txt
CreateDesktopShortcut=0
CreateStartMenuShortcut=0
FinishLaunchChecked=0
Language=en

[Wizard]
ShowSplash=0
ShowWelcome=1
ShowReadme=1
ReadmeFile=readme.txt
ShowComponents=1
ShowFinish=1

[Package.0]
Name=Main files
Archive=test.rar
SubDir=app
Required=1
"@
Set-Content -LiteralPath (Join-Path $stage 'installer.ini') -Value $ini -Encoding utf8

# ---- walk the wizard -----------------------------------------------------
$proc = Start-Process -FilePath (Join-Path $stage 'setup.exe') -PassThru `
    -WorkingDirectory $stage
Start-Sleep -Milliseconds 2000

# Welcome -> Readme -> Destination -> Components -> Installing
foreach ($step in 1..4) {
    if ($proc.HasExited) { break }
    $sent = [Clicker]::Click([uint32]$proc.Id, $next)
    Write-Host "step $step : next sent to $sent window(s)"
    Start-Sleep -Milliseconds 800
}

# The installing page unpacks the archive on a worker thread; the wizard moves
# to the finish page by itself (no click must be able to skip that step).
$finish = $false
for ($i = 0; $i -lt 80; $i++) {
    if ($proc.HasExited) { break }
    $page = Show-Page $proc
    if ($page -match 'Finish' -or $page -match 'Завершение') {
        $finish = $true
        break
    }
    Start-Sleep -Milliseconds 250
}
Write-Host ('page after installing: ' + (Show-Page $proc))
Check 'finish: the wizard reaches the finish page' $finish

# Finish -> Next closes the wizard with exit code 0
$sent = [Clicker]::Click([uint32]$proc.Id, $next)
Write-Host "finish : next sent to $sent window(s)"
$code = -1
if ($proc.WaitForExit(10000)) {
    $code = $proc.ExitCode
} else {
    Write-Host "finish : timed out, killing"
    Write-Host "windows: $([Clicker]::Titles([uint32]$proc.Id))"
    $proc.Kill()
    $proc.WaitForExit()
}
Write-Host "exitcode: $code"
Check 'install: the wizard exits with 0' ($code -eq 0) "exit=$code"

$files = @(Get-ChildItem -LiteralPath (Join-Path $dest 'app') -Recurse -File `
    -ErrorAction SilentlyContinue)
Check 'install: the archive was unpacked' ($files.Count -eq 3) `
    "files=$($files.Count)"
Check 'install: unins000.exe and uninstall.dat were written' `
    ((Test-Path -LiteralPath (Join-Path $dest 'unins000.exe')) -and
     (Test-Path -LiteralPath (Join-Path $dest 'uninstall.dat')))

# ---- uninstall and clean up ---------------------------------------------
$unins = Join-Path $dest 'unins000.exe'
$ucode = 'n/a'
if (Test-Path -LiteralPath $unins) {
    $uproc = Start-Process -FilePath $unins -ArgumentList '--uninstall', '--quiet' `
        -PassThru -Wait
    $ucode = $uproc.ExitCode
}
Check 'uninstall: unins000.exe --uninstall --quiet exits 0' ($ucode -eq 0) `
    "exit=$ucode"
$gone = $false
for ($i = 0; $i -lt 60; $i++) {
    if (-not (Test-Path -LiteralPath $dest)) { $gone = $true; break }
    Start-Sleep -Milliseconds 250
}
Check 'uninstall: the installation folder is removed' $gone $dest

foreach ($path in @($stage, $dest)) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Recurse -Force -ErrorAction SilentlyContinue
    }
}
if (Test-Path $arp) {
    Remove-Item -Path $arp -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host ("checks failed: {0}" -f $script:failures)
if ($script:failures -gt 0) { exit 1 }
Write-Host 'result: PASS'
exit 0
