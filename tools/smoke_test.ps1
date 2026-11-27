# smoke_test.ps1 - launches build\setup.exe, verifies the wizard window exists,
# then cancels it (answering the confirmation dialog) and reports the exit code.
#
# Run detached (it waits a few seconds):
#   cmd /c powershell -ExecutionPolicy Bypass -File tools\smoke_test.ps1 > build\smoke.txt 2>&1

param([string]$Exe = 'C:\Installer_project\build\setup.exe', [int]$WaitMs = 3000)

Add-Type -TypeDefinition @'
using System;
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

    public static int PostToVisible(uint pid, uint msg, int wparam)
    {
        int sent = 0;
        EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
        {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner == pid && IsWindowVisible(hWnd))
            {
                PostMessage(hWnd, msg, (IntPtr)wparam, IntPtr.Zero);
                sent++;
            }
            return true;
        }, IntPtr.Zero);
        return sent;
    }
}
'@

$proc = Start-Process -FilePath $Exe -PassThru
Start-Sleep -Milliseconds $WaitMs
$proc.Refresh()

$alive = -not $proc.HasExited
$title = if ($alive) { $proc.MainWindowTitle } else { '' }
[System.IO.File]::WriteAllText('C:\Installer_project\build\window_title.txt', $title,
                               [System.Text.Encoding]::UTF8)
Write-Host "started : pid=$($proc.Id) alive=$alive titleLen=$($title.Length)"

if ($alive) {
    # WM_CLOSE -> "leave the wizard?" confirmation -> IDYES
    [Win]::PostToVisible([uint32]$proc.Id, 0x0010, 0) | Out-Null
    Start-Sleep -Milliseconds 800
    $answered = [Win]::PostToVisible([uint32]$proc.Id, 0x0111, 6)
    if (-not $proc.WaitForExit(8000)) {
        Write-Host "cancel  : timed out, killing"
        $proc.Kill()
    }
    $proc.WaitForExit()
    Write-Host "cancel  : answered=$answered"
}
Write-Host "exitcode: $($proc.ExitCode)"
