# capture_pages.ps1 - drives build\setup.exe through every wizard page and saves
# a PrintWindow screenshot of each one, so the footer buttons, the localized
# strings and the page content can be checked without a person at the screen.
#
#   powershell -ExecutionPolicy Bypass -File tools\capture_pages.ps1
#   powershell -ExecutionPolicy Bypass -File tools\capture_pages.ps1 -Language en
#
# Pictures land in build\shots\<ru|en>\page1.png ... page6.png.  The process is
# killed at the end, so nothing is actually installed.

param(
    [string]$Exe = 'C:\Installer_project\build\setup.exe',
    [ValidateSet('ru', 'en', 'auto')]
    [string]$Language = 'ru'
)

$exeDir = Split-Path -Parent $Exe
$outDir = Join-Path $exeDir ("shots\" + $Language)
New-Item -ItemType Directory -Path $outDir -Force | Out-Null

# Force the requested UI language in the manifest that sits next to setup.exe.
$iniPath = Join-Path $exeDir 'installer.ini'
$iniOriginal = [System.IO.File]::ReadAllText($iniPath, [System.Text.Encoding]::UTF8)
$iniPatched = [regex]::Replace($iniOriginal, '(?m)^Language=.*$', "Language=$Language")
[System.IO.File]::WriteAllText($iniPath, $iniPatched, (New-Object System.Text.UTF8Encoding($false)))

Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class Shooter
{
    public delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")]
    public static extern bool EnumWindows(EnumProc proc, IntPtr lParam);
    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")]
    public static extern bool IsWindowVisible(IntPtr hWnd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern int GetWindowText(IntPtr hWnd, StringBuilder text, int max);
    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr hWnd, out RECT rect);
    [DllImport("user32.dll")]
    public static extern bool PrintWindow(IntPtr hWnd, IntPtr dc, uint flags);
    [DllImport("user32.dll")]
    public static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wparam, IntPtr lparam);

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }

    /* The wizard window is the visible top-level window whose title contains
       an em dash ("Setup — <app>"); the splash has no title at all. */
    public static IntPtr FindWizard(uint pid)
    {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner != pid || !IsWindowVisible(hWnd)) return true;
            StringBuilder title = new StringBuilder(256);
            if (GetWindowText(hWnd, title, 256) <= 0) return true;
            if (title.ToString().IndexOf('\u2014') >= 0) { found = hWnd; return false; }
            return true;
        }, IntPtr.Zero);
        return found;
    }
}
'@

function Save-Shot([IntPtr]$window, [string]$path) {
    $rect = New-Object -TypeName 'Shooter+RECT'
    [Shooter]::GetWindowRect($window, [ref]$rect) | Out-Null
    $width = $rect.Right - $rect.Left
    $height = $rect.Bottom - $rect.Top
    if ($width -le 0 -or $height -le 0) { Write-Host "bad window size"; return }

    $bitmap = New-Object System.Drawing.Bitmap($width, $height)
    $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
    $dc = $graphics.GetHdc()
    # 2 = PW_RENDERFULLCONTENT (comctl32 v6 aware, works for the list view).
    [Shooter]::PrintWindow($window, $dc, 2) | Out-Null
    $graphics.ReleaseHdc($dc)
    $graphics.Dispose()
    $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bitmap.Dispose()
    Write-Host ("saved {0} ({1}x{2})" -f $path, $width, $height)
}

function Click-Next([IntPtr]$window) {
    # WM_COMMAND / BN_CLICKED for IDC_NEXT = 1002, i.e. what "Next >" sends.
    [Shooter]::PostMessage($window, 0x0111, [IntPtr]1002, [IntPtr]::Zero) | Out-Null
}

$process = Start-Process -FilePath $Exe -PassThru
Start-Sleep -Milliseconds 2600          # splash (1200 ms) plus slack

$window = [Shooter]::FindWizard([uint32]$process.Id)
if ($window -eq [IntPtr]::Zero) {
    Write-Host "wizard window not found"
    if (-not $process.HasExited) { $process.Kill() }
    exit 1
}

# 1 Welcome, 2 Readme, 3 Destination, 4 Components, 5 Installing, 6 Finish.
for ($page = 1; $page -le 5; $page++) {
    Save-Shot $window (Join-Path $outDir ("page{0}.png" -f $page))
    Click-Next $window
    if ($page -eq 4) {
        Start-Sleep -Milliseconds 900   # let the progress bar move a little
    } elseif ($page -lt 4) {
        Start-Sleep -Milliseconds 600
    }
}

# The wizard unpacks the archives for real; the sample packages finish in well
# under a second, the margin covers slow disks.
Start-Sleep -Milliseconds 5200
Save-Shot $window (Join-Path $outDir 'page6.png')

Start-Sleep -Milliseconds 300
if (-not $process.HasExited) { $process.Kill() }
$process.WaitForExit()

# Put the manifest back so the samples stay the single source of truth.
[System.IO.File]::WriteAllText($iniPath, $iniOriginal,
                               (New-Object System.Text.UTF8Encoding($false)))

Write-Host ("language: {0}, pid {1}, exited={2}" -f $Language, $process.Id,
            $process.HasExited)
