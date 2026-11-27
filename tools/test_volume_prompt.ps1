# test_volume_prompt.ps1 - end-to-end check of the "insert the next disk"
# dialog of the wizard (step 5, multi-volume packages).
#
# Stage A stages setup.exe with a 4-volume RAR set of which only .part1.rar and
# .part2.rar are present, walks the wizard to the installing page and expects the
# task dialog «Не найден следующий том архива».  It then
#   1. presses "Обзор…" and closes the folder picker again (the prompt must
#      come back, the wizard must not continue with a missing volume),
#   2. presses "Повторить" while the volume is still missing (the dialog must
#      ask again),
#   3. copies .part3.rar/.part4.rar next to the archive - "the disk was
#      inserted" - and presses "Повторить" again: the installation must finish
#      with exit code 0 and the files of the set must be unpacked.
# Stage B does the same with "Отмена": the wizard must report the cancellation
# (I18N_INSTALL_FAILED with the engine text), stay on the page and write nothing.
#
# The buttons are pressed the way comctl32 does it - TDM_CLICK_BUTTON (0x0466)
# posted to the task dialog with the button id of wizard.c
# (1201 = Retry, 1202 = Browse, 2 = Cancel) -, the wizard page button is the
# WM_COMMAND / BN_CLICKED for IDC_NEXT (1002) that the real button sends.
#
# Run detached (it takes ~40 s):
#   cmd /c powershell -ExecutionPolicy Bypass -File tools\test_volume_prompt.ps1 > build\volume_out.txt 2>&1
#
# The report is written to build\volume_prompt.txt; the exit code is the number
# of failed checks.  Needs build\fixtures\multi.part1.rar-.part4.rar (see README).

param(
    [string]$Root = 'C:\Installer_project'
)

$report = Join-Path $Root 'build\volume_prompt.txt'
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
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class Dlg
{
    private delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")]
    private static extern bool EnumWindows(EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")]
    private static extern bool IsWindowVisible(IntPtr hWnd);
    [DllImport("user32.dll")]
    private static extern IntPtr GetWindow(IntPtr hWnd, uint cmd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetClassName(IntPtr hWnd, StringBuilder text, int count);
    [DllImport("user32.dll")]
    private static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wparam, IntPtr lparam);
    [DllImport("user32.dll")]
    private static extern bool EnumChildWindows(IntPtr parent, EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetWindowTextLengthW(IntPtr hWnd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetWindowTextW(IntPtr hWnd, StringBuilder text, int count);

    private const uint GW_OWNER = 4;

    /* Visible top-level windows of the process: "handle|class|top|owned". */
    public static string[] Snapshot(uint pid)
    {
        List<string> list = new List<string>();
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd))
            {
                StringBuilder cls = new StringBuilder(64);
                GetClassName(hWnd, cls, cls.Capacity);
                bool owned = GetWindow(hWnd, GW_OWNER) != IntPtr.Zero;
                list.Add(hWnd.ToInt64().ToString() + "|" + cls + "|" +
                         (owned ? "owned" : "top"));
            }
            return true;
        }, IntPtr.Zero);
        return list.ToArray();
    }

    /* The wizard window itself: visible, top-level, no owner. */
    public static IntPtr WizardWindow(uint pid)
    {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd) &&
                GetWindow(hWnd, GW_OWNER) == IntPtr.Zero)
            {
                found = hWnd;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    /* The dialog the wizard is waiting for (task dialog, message box, picker). */
    public static IntPtr OwnedDialog(uint pid)
    {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd) &&
                GetWindow(hWnd, GW_OWNER) != IntPtr.Zero)
            {
                found = hWnd;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    /* Window class: "#32770" is a task dialog or a message box. */
    public static string ClassName(IntPtr window)
    {
        StringBuilder cls = new StringBuilder(64);
        GetClassName(window, cls, cls.Capacity);
        return cls.ToString();
    }

    /* Visible texts of the visible child controls: which page is up and what it
       says.  The page controls of the wizard that are not shown are skipped. */
    public static string[] ChildTexts(IntPtr window)
    {
        List<string> list = new List<string>();
        EnumChildWindows(window, delegate(IntPtr hWnd, IntPtr lParam)
        {
            if (!IsWindowVisible(hWnd))
            {
                return true;
            }
            int length = GetWindowTextLengthW(hWnd);
            if (length > 0)
            {
                StringBuilder text = new StringBuilder(length + 1);
                GetWindowTextW(hWnd, text, text.Capacity);
                string value = text.ToString().Trim();
                if (value.Length > 0 && !list.Contains(value))
                {
                    list.Add(value);
                }
            }
            return true;
        }, IntPtr.Zero);
        return list.ToArray();
    }

    /* TDM_CLICK_BUTTON: what a real click on a task dialog button sends. */
    public static void ClickButton(IntPtr dialog, int button_id)
    {
        PostMessage(dialog, 0x0466, (IntPtr)button_id, IntPtr.Zero);
    }

    /* WM_COMMAND / BN_CLICKED: the wizard page buttons and message boxes. */
    public static void Command(IntPtr window, int control_id)
    {
        PostMessage(window, 0x0111, (IntPtr)control_id, IntPtr.Zero);
    }

    public static void Close(IntPtr window)
    {
        PostMessage(window, 0x0010 /* WM_CLOSE */, IntPtr.Zero, IntPtr.Zero);
    }
}
'@

# Button ids the wizard passes to TDM_CLICK_BUTTON (ui_app/wizard.c).
$volumeRetry = 1201
$volumeBrowse = 1202
$idCancel = 2
$idOk = 1
$idYes = 6
$next = 1002
$wizardCancel = 1003

function Wait-Dialog([int]$procId, [int]$timeoutMs, [long[]]$exclude = @()) {
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($watch.ElapsedMilliseconds -lt $timeoutMs) {
        $found = [Dlg]::OwnedDialog([uint32]$procId)
        if ($found -ne [IntPtr]::Zero -and
            ($exclude -notcontains $found.ToInt64())) {
            return $found
        }
        Start-Sleep -Milliseconds 100
    }
    return [IntPtr]::Zero
}

function Wait-DialogGone([int]$procId, [IntPtr]$handle, [int]$timeoutMs) {
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    $wanted = $handle.ToInt64().ToString()
    while ($watch.ElapsedMilliseconds -lt $timeoutMs) {
        $alive = $false
        foreach ($entry in [Dlg]::Snapshot([uint32]$procId)) {
            if ($entry.Split('|')[0] -eq $wanted) { $alive = $true; break }
        }
        if (-not $alive) { return $true }
        Start-Sleep -Milliseconds 100
    }
    return $false
}

function Show-Windows([int]$procId) {
    $list = [Dlg]::Snapshot([uint32]$procId)
    if ($list.Count -eq 0) { return 'no visible window' }
    return ($list -join ', ')
}

function Show-Page([int]$procId) {
    $window = [Dlg]::WizardWindow([uint32]$procId)
    if ($window -eq [IntPtr]::Zero) { return 'no wizard window' }
    return ([Dlg]::ChildTexts($window) -join ' / ')
}

# Starts the wizard of one stage folder and walks it to the installing page,
# i.e. to the point where the unpacked size of the set is read.  A click is only
# posted while no dialog is up: the task dialog runs its own message loop, so a
# queued WM_COMMAND would be re-entered inside the prompt.
function Start-Wizard([string]$folder) {
    $proc = Start-Process -FilePath (Join-Path $folder 'setup.exe') `
        -PassThru -WorkingDirectory $folder
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    $clicks = 0
    while ($clicks -lt 4 -and $watch.ElapsedMilliseconds -lt 20000) {
        Start-Sleep -Milliseconds 350
        if ((Get-Process -Id $proc.Id -ErrorAction SilentlyContinue) -eq $null) {
            break
        }
        if ([Dlg]::OwnedDialog([uint32]$proc.Id) -ne [IntPtr]::Zero) {
            break   # a prompt is up: its buttons are pressed by the caller
        }
        $window = [Dlg]::WizardWindow([uint32]$proc.Id)
        if ($window -eq [IntPtr]::Zero) {
            continue
        }
        [Dlg]::Command($window, $next)
        $clicks++
    }
    return $proc
}

# Closes the wizard once the installing page is done and returns its exit code.
function Wait-WizardExit($proc) {
    foreach ($attempt in 1..6) {
        if ($proc.HasExited) { return $proc.ExitCode }
        # An unexpected message box (an unpacking error) must not block the run.
        $dialog = [Dlg]::OwnedDialog([uint32]$proc.Id)
        if ($dialog -ne [IntPtr]::Zero) {
            [Dlg]::Command($dialog, $idOk)
        }
        $window = [Dlg]::WizardWindow([uint32]$proc.Id)
        if ($window -ne [IntPtr]::Zero) {
            [Dlg]::Command($window, $next)
        }
        if ($proc.WaitForExit(4000)) { return $proc.ExitCode }
        Start-Sleep -Milliseconds 1000
    }
    $proc.Kill()
    $proc.WaitForExit()
    return -1
}

# ---- where everything will appear ----------------------------------------
$stageA = Join-Path $env:TEMP 'installer_vol_a'
$stageB = Join-Path $env:TEMP 'installer_vol_b'
$destA = Join-Path $env:LOCALAPPDATA 'InstallerVolumeE2E\Volume Demo'
$destB = Join-Path $env:LOCALAPPDATA 'InstallerVolumeE2E\Volume Cancel'
$arpA = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Volume Demo'
$arpB = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Volume Cancel'

foreach ($path in @($stageA, $stageB, $destA, $destB)) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Recurse -Force
    }
}
foreach ($key in @($arpA, $arpB)) {
    if (Test-Path $key) {
        Remove-Item -Path $key -Recurse -Force
    }
}

# ---- fixtures ------------------------------------------------------------
# build\fixtures\multi.part1.rar-.part4.rar is produced once by hand (see README).
$missing = @(1..4 | ForEach-Object {
    $file = Join-Path $Root ('build\fixtures\multi.part{0}.rar' -f $_)
    if (-not (Test-Path -LiteralPath $file)) { $file }
})
if ($missing.Count -gt 0) {
    foreach ($file in $missing) {
        Log ('FAIL  fixture missing: {0}' -f $file)
    }
    Log 'Put multi.part1.rar-.part4.rar into build\fixtures\ and run the test again.'
    exit 1
}

# Stages setup.exe with the first two volumes of the set only: the wizard has to
# ask for .part3.rar as soon as the unpacked size is read.
function New-Stage([string]$folder, [string]$appName, [string]$destDir) {
    New-Item -ItemType Directory -Path $folder -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $Root 'build\setup.exe') -Destination $folder
    Copy-Item -LiteralPath (Join-Path $Root 'samples\readme_en.txt') `
        -Destination (Join-Path $folder 'readme.txt')
    foreach ($n in 1..2) {
        Copy-Item -LiteralPath (Join-Path $Root ('build\fixtures\multi.part{0}.rar' -f $n)) `
            -Destination $folder
    }
    $ini = @"
[General]
AppName=$appName
AppVersion=1.0
DefaultInstallDir=$destDir
MainExecutable=app\docs\readme.txt
CreateDesktopShortcut=0
CreateStartMenuShortcut=0
Language=en

[Wizard]
ShowSplash=0
ShowWelcome=1
ShowReadme=1
ReadmeFile=readme.txt
ShowComponents=1
ShowFinish=1

[Package.0]
Name=Multi-volume set
Archive=multi.part1.rar
SubDir=app
Required=1
"@
    Set-Content -LiteralPath (Join-Path $folder 'installer.ini') -Value $ini `
        -Encoding utf8
}

# ---- stage A: browse, retry and a disk that arrives ----------------------
Log '--- stage A: "Browse", "Retry" and a disk that arrives ---'
New-Stage $stageA 'Volume Demo' $destA
$proc = Start-Wizard $stageA
$prompt = Wait-Dialog $proc.Id 15000
Check 'prompt: the "next volume" dialog appears' ($prompt -ne [IntPtr]::Zero) `
    (Show-Windows $proc.Id)
Log ('note: windows while the prompt is up: ' + (Show-Windows $proc.Id))

if ($prompt -ne [IntPtr]::Zero) {
    # 1. "Обзор…": the folder picker opens; closing it must bring the prompt back.
    [Dlg]::ClickButton($prompt, $volumeBrowse)
    $picker = Wait-Dialog $proc.Id 8000 @($prompt.ToInt64())
    Check 'browse: the folder picker opens' ($picker -ne [IntPtr]::Zero) `
        (Show-Windows $proc.Id)
    if ($picker -ne [IntPtr]::Zero) {
        [Dlg]::Close($picker)
        $back = Wait-Dialog $proc.Id 10000 @($picker.ToInt64())
        if ($back -eq [IntPtr]::Zero) {
            [Dlg]::Close($picker)
            $back = Wait-Dialog $proc.Id 8000 @($picker.ToInt64())
        }
        Check 'browse: the prompt comes back when the picker is closed' `
            ($back -ne [IntPtr]::Zero) (Show-Windows $proc.Id)
    }

    # 2. "Повторить" while the volume is still missing: the dialog asks again.
    $current = [Dlg]::OwnedDialog([uint32]$proc.Id)
    if ($current -ne [IntPtr]::Zero) {
        [Dlg]::ClickButton($current, $volumeRetry)
    }
    Check 'retry: the dialog asks again while the volume is still missing' `
        ((Wait-Dialog $proc.Id 10000) -ne [IntPtr]::Zero) (Show-Windows $proc.Id)

    # 3. "The disk was inserted": the rest of the set shows up next to .part1.rar.
    foreach ($n in 3..4) {
        Copy-Item -LiteralPath (Join-Path $Root ('build\fixtures\multi.part{0}.rar' -f $n)) `
            -Destination $stageA -Force
    }
    $current = [Dlg]::OwnedDialog([uint32]$proc.Id)
    if ($current -ne [IntPtr]::Zero) {
        [Dlg]::ClickButton($current, $volumeRetry)
    }
    Check 'retry: the prompt closes once the volume is there' `
        (Wait-DialogGone $proc.Id $current 15000)

    Log ('note: wizard page right after the prompt: ' + (Show-Page $proc.Id))

    # 4. The wizard finishes the set on its own once the volume is there and
    #    opens the Finish page; only then does "Finish" close it.
    $finish = $false
    for ($i = 0; $i -lt 80; $i++) {
        if ((Get-Process -Id $proc.Id -ErrorAction SilentlyContinue) -eq $null) {
            break
        }
        $page = Show-Page $proc.Id
        if ($page -match 'Finish' -or $page -match 'Завершение') {
            $finish = $true
            break
        }
        Start-Sleep -Milliseconds 250
    }
    Log ('note: page after the volume arrived: ' + (Show-Page $proc.Id))
    Check 'install: the finish page appears' $finish
    $codeA = Wait-WizardExit $proc
    Check 'install: the wizard exits with 0' ($codeA -eq 0) "exit=$codeA"
    $files = @(Get-ChildItem -LiteralPath (Join-Path $destA 'app') -Recurse -File `
        -ErrorAction SilentlyContinue)
    Check 'install: the files of the set were unpacked' ($files.Count -eq 3) `
        "files=$($files.Count)"
    Check 'install: unins000.exe and uninstall.dat were written' `
        ((Test-Path -LiteralPath (Join-Path $destA 'unins000.exe')) -and
         (Test-Path -LiteralPath (Join-Path $destA 'uninstall.dat')))
} else {
    Check 'install: the wizard exits with 0' $false 'the prompt never appeared'
    if (-not $proc.HasExited) { $proc.Kill(); $proc.WaitForExit() }
}

# ---- uninstall stage A again ---------------------------------------------
$unins = Join-Path $destA 'unins000.exe'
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
    if (-not (Test-Path -LiteralPath $destA)) { $gone = $true; break }
    Start-Sleep -Milliseconds 250
}
Check 'uninstall: the installation folder is removed' $gone $destA

# ---- stage B: cancel while the volume is missing -------------------------
Log '--- stage B: "Cancel" while the volume is missing ---'
New-Stage $stageB 'Volume Cancel' $destB
$proc = Start-Wizard $stageB
$prompt = Wait-Dialog $proc.Id 15000
Check 'cancel: the prompt appears' ($prompt -ne [IntPtr]::Zero) `
    (Show-Windows $proc.Id)
$codeB = 'n/a'
if ($prompt -ne [IntPtr]::Zero) {
    [Dlg]::ClickButton($prompt, $idCancel)
    $message = Wait-Dialog $proc.Id 10000 @($prompt.ToInt64())
    Check 'cancel: the wizard reports the missing volume and stays open' `
        ($message -ne [IntPtr]::Zero) (Show-Windows $proc.Id)
    # The report is a message box: acknowledge it (IDOK) and, if it is a task
    # dialog instead, close it.  The wizard then has to stay on its page.
    for ($i = 0; $i -lt 3; $i++) {
        $dialog = [Dlg]::OwnedDialog([uint32]$proc.Id)
        if ($dialog -eq [IntPtr]::Zero) { break }
        Log ('note: acknowledging ' + [Dlg]::ClassName($dialog) + ': ' +
             (([Dlg]::ChildTexts($dialog)) -join ' / '))
        [Dlg]::Command($dialog, $idOk)
        Start-Sleep -Milliseconds 500
        if ([Dlg]::OwnedDialog([uint32]$proc.Id).ToInt64() -eq $dialog.ToInt64()) {
            [Dlg]::Close($dialog)
            Start-Sleep -Milliseconds 500
        }
    }
    Log ('note: wizard page after the cancellation: ' + (Show-Page $proc.Id))
    $window = [Dlg]::WizardWindow([uint32]$proc.Id)
    if ($window -ne [IntPtr]::Zero) {
        [Dlg]::Command($window, $wizardCancel)
    }
    # Cancel asks "exit the wizard?" first (I18N_CONFIRM_EXIT, MB_YESNO).
    $confirm = Wait-Dialog $proc.Id 8000
    Check 'cancel: the wizard asks before closing' ($confirm -ne [IntPtr]::Zero) `
        (Show-Windows $proc.Id)
    if ($confirm -ne [IntPtr]::Zero) {
        Log ('note: confirming ' + [Dlg]::ClassName($confirm) + ': ' +
             (([Dlg]::ChildTexts($confirm)) -join ' / '))
        [Dlg]::Command($confirm, $idYes)
    }
    if (-not $proc.WaitForExit(20000)) {
        Log ('note: the wizard did not close, killed ' + $proc.Id)
        $proc.Kill()
        $proc.WaitForExit()
    }
    $codeB = $proc.ExitCode
}
Check 'cancel: the wizard exits with 1' ($codeB -eq 1) "exit=$codeB"
$written = @(Get-ChildItem -LiteralPath $destB -Recurse -File `
    -ErrorAction SilentlyContinue)
Check 'cancel: nothing was written to the destination' ($written.Count -eq 0) `
    "files=$($written.Count)"

# ---- wrap up -------------------------------------------------------------
foreach ($path in @($stageA, $stageB, $destB)) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Recurse -Force -ErrorAction SilentlyContinue
    }
}
foreach ($key in @($arpA, $arpB)) {
    if (Test-Path $key) {
        Remove-Item -Path $key -Recurse -Force -ErrorAction SilentlyContinue
    }
}
Log ('checks failed: {0}' -f $script:failures)
exit $script:failures
