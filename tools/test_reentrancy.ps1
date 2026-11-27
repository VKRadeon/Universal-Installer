# test_reentrancy.ps1 - regression test for the wizard_advance() re-entrancy
# guard (the "advancing" flag in ui_app/wizard.c).
#
# wizard_advance() opens modal windows - the warning boxes and the volume
# prompt - and those run their own message loop while the advance is still on
# the stack.  A posted WM_COMMAND / IDC_NEXT that is still in the queue is
# therefore dispatched *inside* that loop and calls wizard_advance() a second
# time, so the same step runs twice.
#
# The test provokes exactly that: it empties the destination folder field (that
# page reports an empty folder with a message box) and posts "Next" twice
# without waiting.  The second click is handled while the first box is up, and
# without the guard a second box is created on top of it.  Two queued clicks
# must produce exactly one box - that is the regression signal.  Afterwards a
# valid folder is typed in and the installation is walked to the end, so the
# guard is not hiding a broken flow.
#
# Run detached (it takes ~45 s):
#   cmd /c powershell -ExecutionPolicy Bypass -File tools\test_reentrancy.ps1 > build\reentrancy.txt 2>&1
#
# Exit code 0 means every check passed (1 otherwise); the failed checks are
# counted at the end of the report.  Needs build\fixtures\test.rar and
# samples\readme_en.txt (see README).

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
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class Dlg
{
    private delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")]
    private static extern bool EnumWindows(EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll")]
    private static extern bool EnumChildWindows(IntPtr parent, EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")]
    private static extern bool IsWindowVisible(IntPtr hWnd);
    [DllImport("user32.dll")]
    private static extern IntPtr GetWindow(IntPtr hWnd, uint cmd);
    [DllImport("user32.dll")]
    private static extern int GetDlgCtrlID(IntPtr hWnd);
    [DllImport("user32.dll")]
    private static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode, EntryPoint = "SendMessageW")]
    private static extern IntPtr SendMessage(IntPtr hWnd, uint msg, IntPtr w, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetWindowTextW(IntPtr hWnd, StringBuilder text, int count);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetClassNameW(IntPtr hWnd, StringBuilder text, int count);

    private const uint GW_OWNER = 4;

    private static string ClassOf(IntPtr hWnd)
    {
        StringBuilder name = new StringBuilder(128);
        GetClassNameW(hWnd, name, name.Capacity);
        return name.ToString();
    }

    public static string TextOf(IntPtr hWnd)
    {
        StringBuilder text = new StringBuilder(1024);
        GetWindowTextW(hWnd, text, text.Capacity);
        return text.ToString();
    }

    /* The wizard window (class InstallerWizardWindow). */
    public static IntPtr WizardWindow(uint pid)
    {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd) &&
                ClassOf(hWnd) == "InstallerWizardWindow")
            {
                found = hWnd;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }


    /*
     * The boxes the wizard is waiting for: top-level windows of class #32770
     * with an owner.  Visibility is not part of the test: a box that is
     * created inside the loop of an older box stays hidden, and that is
     * exactly what a re-entered advance leaves behind.
     */
    public static IntPtr[] Dialogs(uint pid)
    {
        List<IntPtr> found = new List<IntPtr>();
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && ClassOf(hWnd) == "#32770" &&
                GetWindow(hWnd, GW_OWNER) != IntPtr.Zero)
            {
                found.Add(hWnd);
            }
            return true;
        }, IntPtr.Zero);
        return found.ToArray();
    }

    /* Class, text and visibility of one box, for the log. */
    public static string Describe(IntPtr window)
    {
        if (window == IntPtr.Zero) return "(none)";
        return ClassOf(window) + ": " + TextOf(window) +
               (IsWindowVisible(window) ? "" : " (hidden)");
    }

    /* A child of the window with the given control id. */
    public static IntPtr Control(IntPtr parent, int id)
    {
        IntPtr found = IntPtr.Zero;
        EnumChildWindows(parent, delegate(IntPtr hWnd, IntPtr lParam)
        {
            if (GetDlgCtrlID(hWnd) == id)
            {
                found = hWnd;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    /* Texts of the visible controls of the wizard, " / "-separated. */
    public static string ChildTexts(uint pid)
    {
        IntPtr window = WizardWindow(pid);
        if (window == IntPtr.Zero) return "no wizard window";
        StringBuilder all = new StringBuilder();
        EnumChildWindows(window, delegate(IntPtr hWnd, IntPtr lParam)
        {
            if (IsWindowVisible(hWnd))
            {
                string text = TextOf(hWnd);
                if (text.Length > 0) all.Append(text).Append(" / ");
            }
            return true;
        }, IntPtr.Zero);
        return all.ToString();
    }

    /*
     * Empties an EDIT.  WM_SETTEXT with a NULL pointer needs no string at all,
     * which is the part that works across processes (the pointer of a
     * marshalled WM_SETTEXT has to point into the *receiver*, and a string
     * from this process does not - it silently leaves the field unchanged).
     * Setting text is done by typing, see TypeText().
     */
    public static void Clear(IntPtr window)
    {
        SendMessage(window, 0x000C /* WM_SETTEXT */, IntPtr.Zero, IntPtr.Zero);
    }

    /*
     * Closes a message box.  WM_CLOSE is what such a box does answer from
     * another process: a posted WM_COMMAND / IDOK is ignored, and clicking
     * the button would have to guess its id (a localized box on this machine
     * uses 2, not IDOK).  With MB_OK, closing reports IDOK.
     */
    public static void Dismiss(IntPtr dialog)
    {
        PostMessage(dialog, 0x0010 /* WM_CLOSE */, IntPtr.Zero, IntPtr.Zero);
    }

    /*
     * Reads a control's text.  GetWindowTextW() cannot read an EDIT of
     * another process, WM_GETTEXT can (a marshalled message).
     */
    public static string EditText(IntPtr window)
    {
        IntPtr buffer = Marshal.AllocHGlobal(2048 * 2);
        for (int i = 0; i < 2048 * 2; i++) Marshal.WriteByte(buffer, i, 0);
        SendMessage(window, 0x000D /* WM_GETTEXT */, (IntPtr)2048, buffer);
        string text = Marshal.PtrToStringUni(buffer);
        Marshal.FreeHGlobal(buffer);
        return text == null ? "" : text;
    }

    /* Types text into an EDIT the way the keyboard does: one WM_CHAR each. */
    public static void TypeText(IntPtr window, string text)
    {
        foreach (char letter in text)
        {
            SendMessage(window, 0x0102 /* WM_CHAR */, (IntPtr)letter, IntPtr.Zero);
        }
    }

    /* WM_COMMAND / BN_CLICKED: the wizard page buttons. */
    public static void Command(IntPtr window, int control_id)
    {
        PostMessage(window, 0x0111, (IntPtr)control_id, IntPtr.Zero);
    }
}
'@


function Show-Boxes([uint32]$procId) {
    $list = @([Dlg]::Dialogs($procId) | ForEach-Object { [Dlg]::Describe($_) })
    if ($list.Count -eq 0) { return 'no box' }
    return ($list -join ' | ')
}

# Waits for a box and returns them all, "" when none shows up.
function Wait-Box([uint32]$procId, [int]$timeoutMs) {
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($watch.ElapsedMilliseconds -lt $timeoutMs) {
        $found = @([Dlg]::Dialogs($procId))
        if ($found.Count -gt 0) { return $found }
        Start-Sleep -Milliseconds 100
    }
    return @()
}

# Closes every box the wizard has open (the inner ones first is not needed:
# each round dismisses whatever is left).
function Clear-Boxes([uint32]$procId) {
    for ($round = 0; $round -lt 6; $round++) {
        $found = @([Dlg]::Dialogs($procId))
        if ($found.Count -eq 0) { return }
        foreach ($box in $found) {
            [Dlg]::Dismiss($box)
            Start-Sleep -Milliseconds 300
        }
        Start-Sleep -Milliseconds 200
    }
}

# Counts the files below a folder (0 when it does not exist).
function Count-Files([string]$path) {
    @(Get-ChildItem -LiteralPath $path -Recurse -File -ErrorAction SilentlyContinue).Count
}

# ---- the stage: setup.exe + archive + manifest ---------------------------
$next = 1002
$dirEdit = 1011          # IDC_DIR_EDIT
$stage = Join-Path $env:TEMP 'installer_reentry'
$dest = Join-Path $env:LOCALAPPDATA 'InstallerReentryE2E\Reentry Demo'
$arp = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Reentry Demo'

# A wizard from an interrupted run keeps its own exe open, and then the stage
# below cannot be deleted.
foreach ($stale in @(Get-Process setup -ErrorAction SilentlyContinue)) {
    try {
        if ($stale.Path -like (Join-Path $env:TEMP 'installer_reentry*')) {
            $stale.Kill()
            $stale.WaitForExit()
        }
    } catch {
        Write-Host ("stale setup {0}: {1}" -f $stale.Id, $_.Exception.Message)
    }
}

foreach ($path in @($stage, $dest)) {
    if (Test-Path -LiteralPath $path) {
        Remove-Item -LiteralPath $path -Recurse -Force
    }
}
if (Test-Path $arp) {
    Remove-Item -Path $arp -Recurse -Force
}

$archive = Join-Path $Root 'build\fixtures\test.rar'
$readme = Join-Path $Root 'samples\readme_en.txt'
foreach ($file in @($archive, $readme)) {
    if (-not (Test-Path -LiteralPath $file)) {
        Check ("fixture missing: {0}" -f $file) $false
        Write-Host 'See README (build\fixtures\test.rar, samples\readme_en.txt).'
        exit 1
    }
}

New-Item -ItemType Directory -Path $stage -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $Root 'build\setup.exe') -Destination $stage
Copy-Item -LiteralPath $archive -Destination $stage
Copy-Item -LiteralPath $readme -Destination (Join-Path $stage 'readme.txt')

# Welcome -> destination -> installing -> finish.  No readme page and no
# components page: the destination page is the one that validates the folder.
$ini = @"
[General]
AppName=Reentry Demo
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
ShowReadme=0
ShowComponents=0
ShowFinish=1

[Package.0]
Name=Main files
Archive=test.rar
SubDir=app
Required=1
"@
Set-Content -LiteralPath (Join-Path $stage 'installer.ini') -Value $ini -Encoding utf8


# ---- walk to the destination page ---------------------------------------
$proc = Start-Process -FilePath (Join-Path $stage 'setup.exe') -PassThru `
    -WorkingDirectory $stage
$pid32 = [uint32]$proc.Id
Start-Sleep -Milliseconds 1500

[void][Dlg]::Command([Dlg]::WizardWindow($pid32), $next)
Start-Sleep -Milliseconds 800
$page = [Dlg]::ChildTexts($pid32)
Write-Host ('page: ' + $page)
Check 'wizard: the destination page is up' ($page -match 'Destination folder') `
    $page

$window = [Dlg]::WizardWindow($pid32)
$edit = [Dlg]::Control($window, $dirEdit)

# An empty folder is reported in a message box: that box is the modal window
# whose message loop can re-enter wizard_advance().
[Dlg]::Clear($edit)

# ---- one click: the warning box appears ---------------------------------
[void][Dlg]::Command($window, $next)
$boxes = Wait-Box $pid32 10000
Write-Host ('one click -> ' + (Show-Boxes $pid32))
Check 'wizard: an empty folder opens the warning box' ($boxes.Count -eq 1) `
    ("boxes=$($boxes.Count)")

Clear-Boxes $pid32
Start-Sleep -Milliseconds 500
$window = [Dlg]::WizardWindow($pid32)
Write-Host ('after boxes -> ' + [Dlg]::ChildTexts($pid32))

# ---- two queued clicks: still one box -----------------------------------
$window = [Dlg]::WizardWindow($pid32)
[void][Dlg]::Command($window, $next)
[void][Dlg]::Command($window, $next)

$boxes = Wait-Box $pid32 10000
# Give a re-entered advance the time to create its own box.
Start-Sleep -Milliseconds 2500
$boxes = @([Dlg]::Dialogs($pid32))
Write-Host ('two clicks -> ' + (Show-Boxes $pid32))
Check 'reentrancy: two queued clicks open exactly one warning box' `
    ($boxes.Count -eq 1) ("boxes=$($boxes.Count)")

if ($boxes.Count -eq 0) {
    Check 'install: the finish page appears' $false 'the warning box never appeared'
    if (-not $proc.HasExited) { $proc.Kill(); $proc.WaitForExit() }
} else {
    # Whatever is stacked is closed here so the run continues; only a build
    # without the guard leaves more than one box behind.
    Clear-Boxes $pid32
    Start-Sleep -Milliseconds 500

    # A valid folder and "Next": installing -> finish.  The field is typed
    # into, not written: see Dlg.Clear().
    $window = [Dlg]::WizardWindow($pid32)
    $edit = [Dlg]::Control($window, $dirEdit)
    [Dlg]::TypeText($edit, $dest)
    Write-Host ('field: ' + [Dlg]::EditText($edit))
    Check 'wizard: the folder field takes the path' `
        ([Dlg]::EditText($edit) -eq $dest) ([Dlg]::EditText($edit))
    [void][Dlg]::Command($window, $next)

    $finish = $false
    for ($i = 0; $i -lt 120; $i++) {
        if ($proc.HasExited) { break }
        if ($i -gt 2 -and @([Dlg]::Dialogs($pid32)).Count -gt 0) { break }
        $page = [Dlg]::ChildTexts($pid32)
        if ($page -match 'Completing the setup wizard') { $finish = $true; break }
        Start-Sleep -Milliseconds 250
    }
    Write-Host ('page after installing: ' + [Dlg]::ChildTexts($pid32) + ' / ' +
        (Show-Boxes $pid32))
    Write-Host ('files at finish: dest={0} stage={1}' -f
        (Count-Files $dest), (Count-Files $stage))
    Check 'install: the finish page appears' $finish

    [void][Dlg]::Command([Dlg]::WizardWindow($pid32), $next)
    $code = -1
    if ($proc.WaitForExit(15000)) {
        $code = $proc.ExitCode
    } else {
        Write-Host 'finish : timed out, killing'
        $proc.Kill()
        $proc.WaitForExit()
    }
    Write-Host ("exitcode: $code")
    Check 'install: the wizard exits with 0' ($code -eq 0) "exit=$code"

    $files = @(Get-ChildItem -LiteralPath (Join-Path $dest 'app') -Recurse -File `
        -ErrorAction SilentlyContinue)
    Check 'install: the archive was unpacked' ($files.Count -eq 3) `
        "files=$($files.Count)"
    Check 'install: unins000.exe and uninstall.dat were written' `
        ((Test-Path -LiteralPath (Join-Path $dest 'unins000.exe')) -and
         (Test-Path -LiteralPath (Join-Path $dest 'uninstall.dat')))
}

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
