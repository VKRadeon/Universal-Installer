# Universal Windows Installer

A compact, native setup wizard for Windows 7 and newer, written in C11 with the
Win32 API. One `setup.exe` reads an `installer.ini` manifest, shows an
InstallShield-style wizard, unpacks RAR packages (including multi-volume sets
spread over several DVDs), applies `.reg` payloads with a proper UAC second
pass, creates shortcuts, registers the application in "Programs and Features"
and installs its own uninstaller (`unins000.exe`).

No .NET, no Python, no console archivers: the only runtime dependency is
`UnRAR64.dll`, and even that is embedded into `setup.exe` at build time.

## Highlights

- **Single self-contained executable.** `build.bat` embeds
  `third_party\winrar\UnRAR64.dll` as `RCDATA`; at run time the engine extracts
  it to a private `%TEMP%` folder, loads it, and removes it again before exit.
- **Bilingual UI (English / Russian).** `Language=auto` follows the Windows UI
  language (Russian -> RU, everything else -> EN); `Language=ru` or
  `Language=en` forces one. Every user-visible wizard string is translated.
- **Localized application data.** `AppName_en`, `Publisher_en`, `ReadmeFile_en`,
  `[Package.N] Name_en`, `[Shortcut.N] Name_en` / `Description_en`,
  `FinishLaunchName_en` (and the `_ru` counterparts) override the base keys, with
  an automatic fallback to the untranslated value.
- **Multi-disc friendly.** Packages are located and unpacked strictly in
  `[Package.N]` order, so a disc is requested only when its package is due. The
  setup copies itself into `%TEMP%` before the first disc is swapped, which is
  what makes `unins000.exe` work on installations started from disc 1.
- **Exact progress without pre-scanning.** Optional `SizeMB=` gives the unpacked
  size up front; without it the physical size of the first volume is used. In
  both cases the archive is never opened just to measure it, so no disc is
  requested while the user is still on the Components page.
- **Two-pass `.reg` application.** User hives are written in-process; if a file
  also touches `HKLM`/`HKU`/`HKCC`, the same file is applied once more by an
  elevated copy of the installer, and `uninstall.dat` records that the
  uninstaller will need the same rights.
- **Rollback.** Cancelling or failing mid-install removes every file and folder
  the wizard created, and only those (pre-existing folders are kept).

## Requirements

| Component | Notes |
| --- | --- |
| MinGW-w64 (GCC + windres) | 64-bit target, tested with GCC 16.2.0 |
| `third_party\winrar\unrar.h` | RARLAB UnRAR API header, needed at compile time |
| `third_party\winrar\UnRAR64.dll` | x64 DLL, embedded into `setup.exe` |
| PowerShell 5+ | optional, only for the scripts in `tools\` |

`third_party\` is not part of the repository: download the UnRAR DLL/header from
[RARLAB](https://www.rarlab.com/rar_add.htm) and place both files there. The
UnRAR license allows free use and redistribution of the DLL but forbids
reverse-engineering the RAR algorithm.

## Building

```bat
build.bat
```

The script looks for `gcc.exe` in `%MINGW_BIN%` and falls back to
`C:\VSS\mingw64\bin`; set `MINGW_BIN` when your toolchain lives elsewhere:

```bat
set MINGW_BIN=E:\Tools\mingw64\bin
build.bat
```

Output:

- `build\setup.exe` - the installer (icon, manifest and embedded DLL included);
- `build\test_extract.exe` - archive engine self-test;
- `build\installer.ini`, `build\readme.txt`, `build\readme_en.txt` - the sample
  files copied next to the executable (`--no-copy` skips this step).

Compile flags used by every translation unit:
`-std=c11 -Wall -Wextra -Werror -pedantic -O2 -DUNICODE -D_UNICODE
-D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN`.

## Quick start

A ready-to-burn folder looks like this:

```
MyGameSetup\
  setup.exe
  installer.ini          (or setup.ini - see below)
  readme.txt
  readme_en.txt
  setup.png              (optional splash image)
  app.part1.rar          first volume of the main package
  app.part2.rar          ... the remaining volumes
  voice_ru.rar
  extras.rar
  extras.reg
```

1. Put `installer.ini` next to `setup.exe`. The manifest is searched as
   `--ini <path>`, then `<ExeName>.ini` (`setup.exe` -> `setup.ini`), then
   `installer.ini`.
2. Relative paths inside the manifest (archives, readme, `.reg` files) are
   resolved against the folder of the manifest, not against the current
   directory.
3. Run `setup.exe`. All command-line switches are optional:

| Switch | Meaning |
| --- | --- |
| `--ini <path>` | use this manifest instead of the auto-detected one |
| `--uninstall [<uninstall.dat>] [--quiet]` | run the uninstall flow (used by the "Programs and Features" entry) |
| `--apply-reg <file> [--apply-base <dir>]` | internal elevated helper: applies only the `HKLM`/`HKU`/`HKCC` part of one `.reg` file |
| `--uninstall-elevated` | internal marker of the elevated uninstall copy; prevents a second elevation |

Exit codes: `0` installed / uninstalled, `1` cancelled by the user,
`2` fatal error (missing or invalid manifest, failed uninstall, failed elevated
`.reg` pass, window could not be created).

## Manifest reference

The file is read as UTF-8, UTF-16LE/BE (with BOM) or Windows-1251. Section and
key names are case-insensitive; `;` and `#` start a comment; values may be
quoted; `%VARIABLE%` is expanded with `ExpandEnvironmentStringsW`. Unknown keys
and sections are ignored, so one manifest stays loadable by newer and older
builds.

### `[General]`

| Key | Default | Purpose |
| --- | --- | --- |
| `AppName` | `Application` | application name shown by the wizard and used for the "Programs and Features" entry |
| `AppName_ru`, `AppName_en` | - | localized application name, falls back to `AppName` |
| `AppVersion` | `1.0` | `DisplayVersion` of the uninstall entry and `AppVersion=` in `uninstall.dat` |
| `Publisher` | - | publisher shown in the wizard footer and in `Uninstall\...\Publisher` |
| `Publisher_ru`, `Publisher_en` | - | localized publisher, falls back to `Publisher` |
| `DefaultInstallDir` | `%ProgramFiles%\<AppName>` | initial installation folder; a relative path is resolved against the manifest folder |
| `MainExecutable` | - | main `.exe` relative to the installation folder; used for the generated shortcut and as the default Finish-page launch target |
| `RegFile` | - | shared `.reg` file applied once after unpacking, whatever components were selected; also recorded in `uninstall.dat` |
| `CreateDesktopShortcut` | `1` | global switch for desktop shortcuts |
| `CreateStartMenuShortcut` | `1` | global switch for Start Menu shortcuts |
| `Language` | `auto` | `auto` (Windows UI language), `ru` or `en` |
| `RunAfter` | - | command launched once after unpacking, before the Finish page appears |
| `RunAfterArgs` | - | arguments for `RunAfter` |
| `RunAfterDir` | folder of `RunAfter` | working folder for `RunAfter` |
| `RunAfterWait` | `1` | `1` wait for the process to exit, `0` fire and forget |
| `FinishLaunchExe` | `MainExecutable` | program offered by the Finish page checkbox |
| `FinishLaunchArgs` | - | arguments for `FinishLaunchExe` |
| `FinishLaunchDir` | folder of `FinishLaunchExe` | working folder for `FinishLaunchExe` |
| `FinishLaunchName` | localized default | label of the Finish-page checkbox |
| `FinishLaunchName_ru`, `FinishLaunchName_en` | - | localized checkbox label, falls back to `FinishLaunchName` |
| `FinishLaunchChecked` | `1` | initial state of the Finish-page checkbox |

All launch paths are relative to the installation folder or absolute; `%VAR%`
is expanded in them as well.


### `[Wizard]`

| Key | Default | Purpose |
| --- | --- | --- |
| `ShowSplash` | `1` | show the splash screen while the manifest is parsed |
| `SplashDurationMs` | `1500` | splash duration in milliseconds, clamped to `60000` |
| `ShowWelcome` | `1` | "Welcome" page |
| `ShowReadme` | `1` | "Important information" page with the text of `ReadmeFile` |
| `ReadmeFile` | `readme.txt` | text or RTF-less plain file, resolved against the manifest folder |
| `ReadmeFile_ru`, `ReadmeFile_en` | - | localized readme, falls back to `ReadmeFile` |
| `ShowComponents` | `1` | component selection page (shown only when the manifest has packages) |
| `ShowFinish` | `1` | final page with the "launch application" checkbox |

The splash image is not configured in the manifest: it is picked up next to the
executable by its own name - `setup.png`, `setup.jpg`, `setup.jpeg` or
`setup.bmp` for `setup.exe` (`MySetup.exe` -> `MySetup.png`, and so on). When no
image is found, the splash is skipped silently. Setting `ShowComponents=0` is
useful for a single-package installer: the wizard then goes from the
destination folder straight to the progress page.

### `[Package.N]`

Packages are processed in ascending `N`; the numbers do not have to be
contiguous, but the order in the file is the installation order, and the
progress page names the package that is currently being unpacked.

| Key | Default | Purpose |
| --- | --- | --- |
| `Name` | `Component N` | component label in the list |
| `Name_ru`, `Name_en` | - | localized label, falls back to `Name` |
| `Archive` | - | first volume of the package (`.rar`, `.part1.rar` or `.exe` self-extracting RAR), relative to the manifest |
| `SubDir` | installation folder | subfolder below the installation folder where the archive is unpacked |
| `RegFile` | - | `.reg` applied after this package when it is selected |
| `SizeMB` | `0` | unpacked size in megabytes, used for the "required space" labels and the exact progress denominator |
| `Required` | `1` | `1` cannot be deselected, `0` optional (unchecked initially) |

There is no `Selected` key: an optional package starts unchecked and the user
enables it on the Components page. The archive format is detected from the
file's first bytes, so a misnamed file still opens; the engine also accepts
multi-volume sets whose continued volumes live in the same folder
(`.part1.rar` ... `.partN.rar`, or `.rar` + `.r00`, `.r01`, ...).

Without `SizeMB` the wizard uses the physical size of the first volume for the
space estimate and the progress bar; the archive is not opened for this, so no
disc is requested until the package is actually unpacked. Setting `SizeMB`
gives a byte-exact progress bar for that package.

### `[Shortcut.N]`

Every shortcut points inside the installation folder. A shortcut is created on
the desktop and/or in the Start Menu folder of the application, depending on
`Desktop` / `StartMenu` and on the global `CreateDesktopShortcut` /
`CreateStartMenuShortcut` switches in `[General]`.

| Key | Default | Purpose |
| --- | --- | --- |
| `Name` | `AppName` | shortcut file name (without `.lnk`) |
| `Name_ru`, `Name_en` | - | localized name, falls back to `Name` |
| `Target` | `MainExecutable` | target file relative to the installation folder; entries without a target are dropped |
| `Args` | - | command-line arguments |
| `Icon` | target | icon file relative to the installation folder (`.ico`, `.exe`, `.dll`) |
| `WorkDir` | folder of `Target` | working folder |
| `Description` | `Name` | tooltip text |
| `Description_ru`, `Description_en` | - | localized tooltip, falls back to `Description` |
| `Desktop` | follows `CreateDesktopShortcut` (`1`) | create the shortcut on the desktop |
| `StartMenu` | follows `CreateStartMenuShortcut` (`1`) | create the shortcut in the Start Menu folder |

If no `[Shortcut.N]` section exists at all, a single shortcut to
`MainExecutable` is generated automatically (desktop when allowed, plus the
Start Menu folder). The Start Menu folder is named after `AppName`; it is
removed by the uninstaller only when it became empty.

## Installation flow

1. **Manifest and splash.** `main.c` picks the manifest, selects the language
   and localizes the data. The splash is shown from the resources of the same
   executable while `UnRAR64.dll` is still untouched.
2. **Wizard pages.** Welcome -> Important information -> Destination ->
   Components -> Installing -> Finish. Pages can be disabled in `[Wizard]`; the
   user can move back and forth freely until the progress page starts.
3. **Staging the executable.** Before the first archive is located, the worker
   thread copies the running `setup.exe` to
   `%TEMP%\setup_stage_<pid>.exe`. A multi-DVD installation is normally started
   from disc 1; by the time the installation is finished that disc has long been
   swapped out, while `unins000.exe` and the elevated `--apply-reg` pass still
   need a readable executable. The copy solves that. If it cannot be created,
   the wizard silently falls back to the running image, so the installation
   never fails because of `%TEMP%`.
4. **Unpacking.** Selected packages are located and unpacked strictly in
   ascending `[Package.N]` order. When the next volume or the next package is
   not in the current folder, `wizard_locate_archive()` searches the manifest
   folder, the folder of the executable and the available drives, and only then
   shows the "please insert the disc" dialog with Browse / Retry / Cancel. While
   a package is being unpacked a cancel request is honoured between volumes, so
   the user does not have to wait for a whole DVD.
5. **Final steps** (`wizard_finalize_install()`): `unins000.exe` is copied from
   the staged executable, every selected `[Package.N] RegFile` and the shared
   `[General] RegFile` are applied, shortcuts are created, `uninstall.dat` is
   written and the "Programs and Features" entry is registered. Only then is the
   staged copy deleted.
6. **RunAfter / Finish.** `RunAfter` is launched after unpacking, with optional
   waiting; failures become warnings on the Finish page instead of aborting.
   The Finish page checkbox launches `FinishLaunchExe` when the user presses
   "Finish".

Cancelling before the first file is written leaves nothing behind. Cancelling
or failing later removes the files and folders created by this run, the
shortcuts, applied `.reg` values and the partial `uninstall.dat`; folders that
already existed before the installation are kept. The staged `%TEMP%` copy is
removed on every exit path (success, cancel, error, window closed).

### Administrative rights and `.reg` payloads

Nothing is elevated unless it has to be:

1. `setup.exe` starts without a UAC prompt. `HKCU` writes are performed by the
   current process.
2. A `.reg` file that also contains `HKLM`, `HKU` or `HKCC` operations makes the
   registry engine report `SI_REG_NEEDS_ADMIN`. The same file is then applied
   once more by a second instance started with
   `--apply-reg <file> --apply-base <dir>` through `ShellExecuteExW` with the
   `runas` verb; only that elevated copy touches the machine hives.
3. `uninstall.dat` stores `NeedsAdmin=1` together with a copy of every applied
   `.reg` file, so the uninstaller repeats the elevated pass to remove exactly
   the values that were created.

`--apply-reg` is an internal switch: it applies only the machine-wide part of a
file, never displays a wizard and returns `0`/`2`.

## Uninstaller

`unins000.exe` is a byte copy of `setup.exe`, so it carries the same embedded
`UnRAR64.dll` and the same code but runs in uninstall mode when called as
`unins000.exe --uninstall "<uninstall.dat>"` (this is what `UninstallString`
contains). Without an explicit path, `uninstall.dat` is looked up next to the
executable.

`uninstall.dat` is a small UTF-8 text file (`App=`, `Version=`, `Publisher=`,
`Dir=`, `File=`, `Shortcut=`, `RegFile=`, `NeedsAdmin=`) written into the
installation folder; it can be inspected and edited with any text editor.

The uninstall flow removes, in this order:

1. the "Programs and Features" entry;
2. the registry values created by the `.reg` payloads (elevated when
   `NeedsAdmin=1`);
3. shortcuts, and the Start Menu folder when it becomes empty;
4. recorded files in reverse order, then recorded directories in reverse order;
5. `uninstall.dat`, the root installation folder when it is empty, and finally
   `unins000.exe` itself through a detached helper after the summary window is
   closed.

Files that the user created inside the installation folder are left alone and
are not treated as an error; the folder is then kept. User data is never
deleted implicitly. Exit codes: `0` success, `1` cancelled by the user (without
`--quiet`), `2` something could not be removed.

## Project layout

```
build.bat                    # MinGW-w64 build (setup.exe + test_extract.exe)
icon.ico                     # one icon for setup.exe, the window and Alt+Tab
ui_app/                      # entry point, wizard, splash, i18n, app.rc
config_manifest/             # installer.ini parser, uninstall.dat, self-test
archive_engine/              # UnRAR64.dll backend + embedded RCDATA copy
shell_integration/           # shortcuts, launching, .reg bridge, uninstaller
c_registry_module/           # portable .reg engine (parse, apply, UAC)
samples/                     # sample installer.ini and readmes (RU/EN)
tools/                       # PowerShell: build, end-to-end tests, screenshots
third_party/                 # winrar/UnRAR64.dll + unrar.h - not in git
build/                       # build output and test reports - not in git
```

## Tests and helper scripts

The build does not run any test. The scripts in `tools\` are optional end-to-end
checks that drive the real wizard with `WM_COMMAND` messages and then inspect
the disk and the registry:

| Script | What it proves |
| --- | --- |
| `verify_build.ps1` | the built `setup.exe` has the icon, the manifest and the embedded DLL |
| `check_exe.ps1` | manifest and version resources of `setup.exe` |
| `smoke_test.ps1` | the wizard window appears and cancelling it returns exit code 1 |
| `test_exitcodes.ps1` | documented exit codes for a missing manifest and a cancelled wizard |
| `test_install_flow.ps1` | a full wizard run ends with exit code 0 and creates the expected files |
| `test_enter_key.ps1` | the same run using only the Enter key (default button handling) |
| `test_uninstall.ps1` | install -> `unins000.exe --uninstall --quiet` -> everything is removed, including both `.reg` payloads |
| `test_volume_prompt.ps1` | the "volume not found" dialog: Browse / Retry / Cancel |
| `test_reentrancy.ps1` | two queued "Next" clicks produce exactly one warning dialog |
| `capture_pages.ps1` | screenshots of the six wizard pages in RU and EN |

Most scripts default to `C:\Installer_project\build\setup.exe`; pass `-Exe` (or
edit the `$exe` variable) when the project lives elsewhere. The scenarios
install into `%LOCALAPPDATA%` and keep all registry writes in `HKCU`, so
administrator rights are only needed if you deliberately test the `HKLM` path.

## Limitations

- Windows 7 or newer, 64-bit; the code targets the `_WIN32_WINNT=0x0601`
  (Windows 7) API level.
- RAR only (`.rar`, `.partN.rar`, `.exe` self-extracting RAR). ZIP and 7z are
  not supported, because the installer intentionally carries a single engine.
- Multi-volume sets should be created non-solid (`-s-`) for predictable
  recovery after a disc swap; continued volumes are expected in the same folder
  as the first one, with their original names.
- The UI is English/Russian only. Adding a language means extending
  `ui_app/i18n.c` and the `cfg_manifest_localize()` mapping.
- The "Programs and Features" entry is per user (`HKCU`); a machine-wide
  installation is not attempted.

## Third-party components

| Component | Source | Terms |
| --- | --- | --- |
| `UnRAR64.dll` (x64) | [RARLAB UnRAR](https://www.rarlab.com/rar_add.htm) | the UnRAR license allows free use and distribution of the DLL but forbids reverse-engineering the RAR algorithm |

Binaries are not part of the repository: `.gitignore` excludes `third_party\`.
Download `UnRAR64.dll` and `unrar.h` from RARLAB and put both into
`third_party\winrar\` before building.




