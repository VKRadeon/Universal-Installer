/*
 * config.h - installer.ini parser for the universal Windows installer.
 *
 * The manifest describes the application, the wizard page set and the list of
 * packages (archives) to install.  Parsing is side-effect free: the file is
 * read, decoded (UTF-8/UTF-16/CP1251) and validated, nothing is written to
 * disk and no environment - apart from %VAR% expansion - is touched.
 *
 * Example (see samples/installer.ini):
 *
 *   [General]
 *   AppName=My Game
 *   AppName_ru=Моя игра
 *   AppVersion=1.2.0
 *   Publisher=VKRadeon
 *   Publisher_en=VKRadeon Ltd.
 *   DefaultInstallDir=%ProgramFiles%\My Game
 *   MainExecutable=bin\game.exe
 *   CreateDesktopShortcut=1
 *   CreateStartMenuShortcut=1
 *   Language=auto
 *
 *   [Wizard]
 *   ShowSplash=1
 *   SplashDurationMs=1500
 *   ShowWelcome=1
 *   ShowReadme=1
 *   ReadmeFile=readme.txt
 *   ReadmeFile_en=readme.en.txt
 *   ShowComponents=1
 *   ShowFinish=1
 *
 *   [Package.0]
 *   Name=Game
 *   Name_en=Main game files
 *   Archive=game.part1.rar
 *   SizeMB=4096
 *
 *   [Shortcut.0]
 *   Name=My Game
 *   Target=bin\game.exe
 *   Args=-conf game.conf
 *   Icon=bin\game.ico
 *   WorkDir=bin
 *   Description=Start the game
 *   Desktop=1
 *   StartMenu=1
 *
 * Semantics:
 *   - section and key names are case-insensitive;
 *   - ';' or '#' at the start of a line is a comment, a trailing " ; comment"
 *     after a space is stripped from a value (quotes protect it);
 *   - values may be wrapped in "double" or 'single' quotes;
 *   - unknown sections and keys are ignored so that a newer manifest still
 *     loads on an older setup.exe;
 *   - every field has a default, so an empty file is a valid manifest;
 *   - Language=auto|ru|en selects the UI language (auto = system UI language);
 *   - AppName_ru/_en, Publisher_ru/_en, ReadmeFile_ru/_en and Name_ru/_en
 *     override the base key for the matching language and fall back to it when
 *     they are absent;
 *   - [Shortcut.N] sections describe the shortcuts to create.  When no such
 *     section exists and MainExecutable is set, one shortcut for MainExecutable
 *     is generated so older manifests keep their behaviour;
 *   - [Package.N] SizeMB states the unpacked size in megabytes.  The wizard
 *     then shows the required space without touching the archive, and the engine
 *     uses the value as the progress total instead of pre-scanning the archive
 *     (which matters for multi-volume sets).  Without SizeMB the physical size
 *     of the first volume is used (one GetFileAttributesExW); the archive is
 *     never opened for measuring, so no disc is requested early;
 *   - RunAfter* is an unconditional post-install launch, FinishLaunch* is the
 *     checkbox offered on the Finish page.  Their paths are relative to the
 *     installation folder or absolute, and %VAR% is expanded in them just like
 *     in DefaultInstallDir.
 *   - [General] RegFile names a shared .reg payload that is applied after the
 *     archives are unpacked, independently of the selected packages.  It is
 *     resolved against the folder of the manifest, like [Package.N] RegFile,
 *     and recorded in uninstall.dat for the uninstaller.
 *
 * Build (mingw-w64):
 *   gcc -std=c11 -Wall -Wextra -Werror -pedantic -DUNICODE -D_UNICODE \
 *       -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -I. file.c \
 *       -ladvapi32 -lkernel32
 */

#ifndef CONFIG_H
#define CONFIG_H

#include <windows.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Hard limits; a manifest that exceeds them is rejected with a message. */
#define CFG_MAX_PACKAGES  64
#define CFG_MAX_SHORTCUTS 32
#define CFG_NAME_CAP     128
#define CFG_TEXT_CAP     512
#define CFG_PATH_CAP     MAX_PATH

/*
 * UI language requested with [General] Language.  CFG_LANG_AUTO follows the
 * Windows UI language; the concrete language is resolved by ui_app/i18n.c and
 * applied to the manifest with cfg_manifest_localize().
 */
typedef enum CfgLanguage {
    CFG_LANG_AUTO = 0,
    CFG_LANG_RU = 1,
    CFG_LANG_EN = 2
} CfgLanguage;

typedef struct CfgPackage {
    wchar_t name[CFG_NAME_CAP];       /* "Основная игра"                  */
    wchar_t name_base[CFG_NAME_CAP];  /* Name, kept for the fallback      */
    wchar_t name_ru[CFG_NAME_CAP];    /* Name_ru, empty when not set      */
    wchar_t name_en[CFG_NAME_CAP];    /* Name_en, empty when not set      */
    wchar_t archive[CFG_PATH_CAP];    /* "game.part1.rar", "rus.rar"      */
    wchar_t subdir[CFG_PATH_CAP];     /* optional sub folder              */
    wchar_t reg_file[CFG_PATH_CAP];   /* optional .reg file               */
    /*
     * Optional unpacked size in megabytes.  When it is set the wizard does not
     * have to open the archive on the Destination / Components pages and the
     * engine skips its size pre-scan before unpacking, so a multi-volume set
     * never waits for a disk just to be measured.  0 means "unknown".
     */
    uint64_t size_mb;
    BOOL required;                    /* [Package.N] Required (default 1) */
    BOOL selected;                    /* UI state, initialised from above  */
} CfgPackage;

/*
 * One [Shortcut.N] section.  Every path is relative to the installation
 * folder; an empty WorkDir means "the folder that holds Target", an empty Icon
 * means "use Target as the icon source".  Desktop/StartMenu say whether the
 * shortcut belongs on the desktop / in the start menu; the user's global
 * choice (CreateDesktopShortcut / CreateStartMenuShortcut) still gates both.
 */
typedef struct CfgShortcut {
    wchar_t name[CFG_NAME_CAP];              /* Name_xx or Name           */
    wchar_t name_base[CFG_NAME_CAP];         /* Name, for the fallback    */
    wchar_t name_ru[CFG_NAME_CAP];           /* Name_ru (optional)        */
    wchar_t name_en[CFG_NAME_CAP];           /* Name_en (optional)        */
    wchar_t target[CFG_PATH_CAP];            /* relative .exe             */
    wchar_t args[CFG_TEXT_CAP];              /* command line arguments    */
    wchar_t icon[CFG_PATH_CAP];              /* relative .ico/.exe        */
    wchar_t work_dir[CFG_PATH_CAP];          /* relative working folder   */
    wchar_t description[CFG_TEXT_CAP];       /* Description_xx or base    */
    wchar_t description_base[CFG_TEXT_CAP];  /* Description, fallback     */
    wchar_t description_ru[CFG_TEXT_CAP];    /* Description_ru            */
    wchar_t description_en[CFG_TEXT_CAP];    /* Description_en            */
    BOOL desktop;                            /* [Shortcut.N] Desktop      */
    BOOL start_menu;                         /* [Shortcut.N] StartMenu    */
    BOOL desktop_set;                        /* key was present           */
    BOOL start_menu_set;                     /* key was present           */
    BOOL derived;                            /* built from MainExecutable */
} CfgShortcut;

typedef struct CfgGeneral {
    wchar_t app_name[CFG_NAME_CAP];             /* AppName_xx or AppName   */
    wchar_t app_name_base[CFG_NAME_CAP];        /* AppName, for fallback    */
    wchar_t app_name_ru[CFG_NAME_CAP];          /* AppName_ru (optional)   */
    wchar_t app_name_en[CFG_NAME_CAP];          /* AppName_en (optional)   */
    wchar_t app_version[CFG_NAME_CAP];
    wchar_t publisher[CFG_TEXT_CAP];            /* Publisher_xx or Publisher */
    wchar_t publisher_base[CFG_TEXT_CAP];       /* Publisher, for fallback  */
    wchar_t publisher_ru[CFG_TEXT_CAP];         /* Publisher_ru (optional)  */
    wchar_t publisher_en[CFG_TEXT_CAP];         /* Publisher_en (optional)  */
    wchar_t default_install_dir[CFG_PATH_CAP];  /* %VAR% already expanded */
    wchar_t main_executable[CFG_PATH_CAP];      /* relative to install dir */
    /*
     * Optional shared .reg payload: applied once after the archives are
     * unpacked, whatever packages were selected, and stored in uninstall.dat
     * so the uninstaller undoes it.  Relative names are resolved against the
     * folder of the manifest, like [Package.N] RegFile.
     */
    wchar_t reg_file[CFG_PATH_CAP];
    BOOL create_desktop_shortcut;
    BOOL create_start_menu_shortcut;
    CfgLanguage language;                       /* [General] Language      */
    BOOL default_install_dir_derived;           /* folder built from AppName */

    /* Variant A: unconditional launch after the files/registry are in place.
     * Paths are relative to the installation folder or absolute, %VAR% already
     * expanded. */
    wchar_t run_after[CFG_PATH_CAP];            /* program to start      */
    wchar_t run_after_args[CFG_TEXT_CAP];
    wchar_t run_after_dir[CFG_PATH_CAP];        /* working folder         */
    BOOL run_after_wait;                        /* wait before Finish     */

    /* Variant B: optional launch from the Finish page checkbox. */
    wchar_t finish_launch_exe[CFG_PATH_CAP];    /* fallback: MainExecutable */
    wchar_t finish_launch_args[CFG_TEXT_CAP];
    wchar_t finish_launch_dir[CFG_PATH_CAP];
    wchar_t finish_launch_name[CFG_NAME_CAP];       /* checkbox text      */
    wchar_t finish_launch_name_base[CFG_NAME_CAP];  /* for the fallback   */
    wchar_t finish_launch_name_ru[CFG_NAME_CAP];
    wchar_t finish_launch_name_en[CFG_NAME_CAP];
    BOOL finish_launch_checked;                 /* checkbox default       */
} CfgGeneral;


typedef struct CfgWizard {
    BOOL show_splash;
    unsigned int splash_duration_ms;
    BOOL show_welcome;
    BOOL show_readme;
    wchar_t readme_file[CFG_PATH_CAP];          /* ReadmeFile_xx or default */
    wchar_t readme_file_base[CFG_PATH_CAP];     /* ReadmeFile, for fallback */
    wchar_t readme_file_ru[CFG_PATH_CAP];       /* ReadmeFile_ru (optional) */
    wchar_t readme_file_en[CFG_PATH_CAP];       /* ReadmeFile_en (optional) */
    BOOL show_components;
    BOOL show_finish;
} CfgWizard;

typedef struct CfgManifest {
    CfgGeneral general;
    CfgWizard wizard;
    CfgPackage *packages;        /* dynamic array, owned by the manifest   */
    size_t package_count;
    CfgShortcut *shortcuts;      /* dynamic array, owned by the manifest   */
    size_t shortcut_count;
    wchar_t source_path[CFG_PATH_CAP];  /* full path of the loaded .ini    */
} CfgManifest;

/*
 * Fill `manifest` with the built-in defaults (no file access).  Safe on a
 * zero-filled structure; packages/shortcuts are set to NULL.
 */
void cfg_manifest_init(CfgManifest *manifest);

/*
 * Load and parse `path` into `manifest`.  `manifest` is always left in a
 * consistent state: on failure it holds the defaults and no packages.  When
 * `error` is not NULL it receives a human readable message (Russian, NUL
 * terminated) that names the offending line when applicable.
 */
BOOL cfg_manifest_load(const wchar_t *path, CfgManifest *manifest,
                       wchar_t *error, size_t error_cap);

/* Release the package and shortcut arrays, then reset the defaults. */
void cfg_manifest_free(CfgManifest *manifest);

/* Number of packages with Required=0 (they make the components page useful). */
size_t cfg_optional_package_count(const CfgManifest *manifest);

/* "1"/"0"/"true"/"false"/"yes"/"no"/"on"/"off" -> BOOL, else `fallback`. */
BOOL cfg_parse_bool(const wchar_t *text, BOOL fallback);

/*
 * "auto"/"ru"/"en" (also "russian", "english", "ru-RU", ...) -> CfgLanguage;
 * anything else yields `fallback`.
 */
CfgLanguage cfg_parse_language(const wchar_t *text, CfgLanguage fallback);

/*
 * Apply the localized values for `language` in place:
 *   AppName_ru/_en        -> general.app_name
 *   Publisher_ru/_en      -> general.publisher
 *   ReadmeFile_ru/_en     -> wizard.readme_file
 *   Name_ru/_en           -> packages[i].name
 *   Name_ru/_en           -> shortcuts[i].name
 *   Description_ru/_en    -> shortcuts[i].description
 *   FinishLaunchName_ru/_en -> general.finish_launch_name
 * A field without a translation keeps the base value (Name / AppName /
 * Publisher / ReadmeFile / Description / FinishLaunchName), so a manifest with
 * untranslated keys behaves as before.  The function is repeatable: switching
 * from RU to EN restores the parsed base values first.  When DefaultInstallDir
 * was derived from AppName it is rebuilt for the chosen name, and a shortcut
 * generated from MainExecutable follows the localized application name.
 * CFG_LANG_AUTO restores the base values unchanged.
 * Call it after cfg_manifest_load() and after the UI language is known.
 */
void cfg_manifest_localize(CfgManifest *manifest, CfgLanguage language);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_H */
