# verify_build.ps1 - inspects build\setup.exe (icon, manifest and the embedded
# DLL payloads) and rebuilds/runs the installer.ini parser self-test.
#
# The report is written to build\verify_build.txt; the self-test output goes to
# build\selftest.txt (exit code = number of failed checks).
#
#   powershell -ExecutionPolicy Bypass -File tools\verify_build.ps1

param(
    [string]$Root = 'C:\Installer_project',
    [string]$Gcc = 'C:\VSS\mingw64\bin\gcc.exe'
)

$report = Join-Path $Root 'build\verify_build.txt'
Set-Content -LiteralPath $report -Value '' -Encoding utf8

function Log([string]$text) {
    Write-Host $text
    Add-Content -LiteralPath $report -Value $text -Encoding utf8
}

$exe = Join-Path $Root 'build\setup.exe'
$item = Get-Item -LiteralPath $exe
Log ("setup.exe       : {0} bytes, {1:yyyy-MM-dd HH:mm:ss}" -f `
        $item.Length, $item.LastWriteTime)

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class ResProbe
{
    private const int LOAD_LIBRARY_AS_DATAFILE = 0x00000002;
    private delegate bool EnumResNameProc(IntPtr module, IntPtr type, IntPtr name, IntPtr param);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibraryEx(string fileName, IntPtr file, int flags);
    [DllImport("kernel32.dll")]
    private static extern bool FreeLibrary(IntPtr module);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern bool EnumResourceNames(IntPtr module, IntPtr type, EnumResNameProc proc, IntPtr param);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr FindResource(IntPtr module, IntPtr name, IntPtr type);

    public static int Count(string path, int type)
    {
        IntPtr module = LoadLibraryEx(path, IntPtr.Zero, LOAD_LIBRARY_AS_DATAFILE);
        if (module == IntPtr.Zero) return -1;
        int count = 0;
        EnumResourceNames(module, (IntPtr)type, delegate(IntPtr m, IntPtr t, IntPtr n, IntPtr l)
        {
            count++;
            return true;
        }, IntPtr.Zero);
        FreeLibrary(module);
        return count;
    }

    public static bool HasId(string path, int type, int id)
    {
        IntPtr module = LoadLibraryEx(path, IntPtr.Zero, LOAD_LIBRARY_AS_DATAFILE);
        if (module == IntPtr.Zero) return false;
        IntPtr found = FindResource(module, (IntPtr)id, (IntPtr)type);
        FreeLibrary(module);
        return found != IntPtr.Zero;
    }
}
'@

# 14 = RT_GROUP_ICON, 3 = RT_ICON, 24 = RT_MANIFEST
Log ("icon groups (14): {0}" -f [ResProbe]::Count($exe, 14))
Log ("icon images (3) : {0}" -f [ResProbe]::Count($exe, 3))
Log ("IDI_APP_ICON=101: {0}" -f [ResProbe]::HasId($exe, 14, 101))
Log ("manifests (24)  : {0}" -f [ResProbe]::Count($exe, 24))
# 10 = RT_RCDATA: the embedded UnRAR64.dll that makes setup.exe standalone.
Log ("RCDATA (10)     : {0}" -f [ResProbe]::Count($exe, 10))
Log ("IDR_DLL_UNRAR=202: {0}" -f [ResProbe]::HasId($exe, 10, 202))

Add-Type -AssemblyName System.Drawing
$icon = [System.Drawing.Icon]::ExtractAssociatedIcon($exe)
if ($null -ne $icon) {
    Log ("Explorer icon   : {0}x{1}" -f $icon.Width, $icon.Height)
    $icon.Dispose()
} else {
    Log "Explorer icon   : none"
}

$bytes = [System.IO.File]::ReadAllBytes($exe)
$ascii = [System.Text.Encoding]::ASCII.GetString($bytes)
Log ("PerMonitorV2    : {0}" -f $ascii.Contains('PerMonitorV2'))

# ---- parser self-test, rebuilt from the current sources -------------------
Push-Location $Root
$compile = & $Gcc -std=c11 -Wall -Wextra -Werror -pedantic -DUNICODE -D_UNICODE `
    -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -Iconfig_manifest `
    config_manifest\config_selftest.c config_manifest\config.c `
    config_manifest\text_encoding.c -o build\config_selftest.exe -ladvapi32 2>&1
$ccExit = $LASTEXITCODE
Pop-Location
foreach ($line in $compile) { Log ("cc: {0}" -f $line) }
if ($ccExit -ne 0) {
    Log "selftest build  : FAILED"
    exit 1
}
Log "selftest build  : ok"

$selftest = Join-Path $Root 'build\config_selftest.exe'
& $selftest > (Join-Path $Root 'build\selftest.txt') 2>&1
$selftestExit = $LASTEXITCODE
$lines = Get-Content -LiteralPath (Join-Path $Root 'build\selftest.txt')
$pass = @($lines | Where-Object { $_ -like 'PASS *' }).Count
$fail = @($lines | Where-Object { $_ -like 'FAIL *' }).Count
Log ("selftest        : exit={0} pass={1} fail={2}" -f $selftestExit, $pass, $fail)
exit 0
