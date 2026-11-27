# test_exitcodes.ps1 - checks the documented exit codes of build\setup.exe.
#
#   2 = installer.ini missing/invalid (message box is dismissed automatically)
#   1 = user cancelled the wizard (WM_CLOSE on the wizard window)
#
# Run detached (it waits a few seconds):
#   cmd /c powershell -ExecutionPolicy Bypass -File tools\test_exitcodes.ps1 > build\exitcodes.txt 2>&1

$exe = 'C:\Installer_project\build\setup.exe'
$root = 'C:\Installer_project\build\noini'

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class Win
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

    public static int CloseVisibleWindows(uint pid)
    {
        int closed = 0;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd))
            {
                PostMessage(hWnd, 0x0010 /* WM_CLOSE */, IntPtr.Zero, IntPtr.Zero);
                closed++;
            }
            return true;
        }, IntPtr.Zero);
        return closed;
    }

    /* Answers every visible dialog of the process with the given button id. */
    public static int AnswerVisibleWindows(uint pid, int button_id)
    {
        int answered = 0;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd))
            {
                PostMessage(hWnd, 0x0111 /* WM_COMMAND */, (IntPtr)button_id, IntPtr.Zero);
                answered++;
            }
            return true;
        }, IntPtr.Zero);
        return answered;
    }
}
'@

# --- case 1: no installer.ini next to the exe -> exit code 2 --------------
if (Test-Path $root) { Remove-Item -LiteralPath $root -Recurse -Force }
New-Item -ItemType Directory -Path $root | Out-Null
Copy-Item -LiteralPath $exe -Destination (Join-Path $root 'setup.exe')
Remove-Item -LiteralPath (Join-Path $root 'installer.ini') -ErrorAction SilentlyContinue

$proc = Start-Process -FilePath (Join-Path $root 'setup.exe') -PassThru
Start-Sleep -Milliseconds 2500
$closed = [Win]::CloseVisibleWindows([uint32]$proc.Id)
Start-Sleep -Milliseconds 500
[Win]::AnswerVisibleWindows([uint32]$proc.Id, 1) | Out-Null   # IDOK
if (-not $proc.WaitForExit(8000)) { $proc.Kill(); $proc.WaitForExit() }
Write-Host "missing ini : windows closed=$closed exitcode=$($proc.ExitCode)"

# --- case 2: close the wizard and confirm -> exit code 1 ------------------
$proc = Start-Process -FilePath $exe -PassThru
Start-Sleep -Milliseconds 2500
$closed = [Win]::CloseVisibleWindows([uint32]$proc.Id)
Start-Sleep -Milliseconds 800
$answered = [Win]::AnswerVisibleWindows([uint32]$proc.Id, 6)  # IDYES
if (-not $proc.WaitForExit(8000)) { $proc.Kill(); $proc.WaitForExit() }
Write-Host "cancel      : windows closed=$closed answered=$answered exitcode=$($proc.ExitCode)"

