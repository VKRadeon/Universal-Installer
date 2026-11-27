/*
 * config.c - installer.ini reader for the universal Windows installer.
 *
 * No global state, no console output: every failure is reported through the
 * caller supplied error buffer.  Memory for [Package.N] entries grows on
 * demand and is released by cfg_manifest_free().
 */

#include "config.h"
#include "text_encoding.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

typedef enum CfgSection {
    CFG_SEC_NONE = 0,
    CFG_SEC_GENERAL,
    CFG_SEC_WIZARD,
    CFG_SEC_PACKAGE,
    CFG_SEC_SHORTCUT,
    CFG_SEC_UNKNOWN
} CfgSection;

typedef struct CfgParser {
    CfgManifest *manifest;
    CfgSection section;
    size_t package_index;
    size_t shortcut_index;
} CfgParser;

/* ------------------------------------------------------------------ */
/*  Small string helpers                                               */
/* ------------------------------------------------------------------ */

static BOOL cfg_is_space(wchar_t c)
{
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
}

static wchar_t *cfg_trim(wchar_t *text)
{
    wchar_t *end;

    while (*text != L'\0' && cfg_is_space(*text)) {
        ++text;
    }
    end = text + wcslen(text);
    while (end > text && cfg_is_space(end[-1])) {
        --end;
    }
    *end = L'\0';
    return text;
}

static void cfg_copy(wchar_t *dest, size_t cap, const wchar_t *src)
{
    size_t len;

    if (cap == 0) {
        return;
    }
    if (src == NULL) {
        dest[0] = L'\0';
        return;
    }
    len = wcslen(src);
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(dest, src, len * sizeof(wchar_t));
    dest[len] = L'\0';
}

static void cfg_set_error(wchar_t *error, size_t cap, const wchar_t *format, ...)
{
    va_list args;

    if (error == NULL || cap == 0) {
        return;
    }
    va_start(args, format);
    if (vswprintf(error, cap, format, args) < 0) {
        error[cap - 1] = L'\0';
    }
    va_end(args);
    error[cap - 1] = L'\0';
}

/* Drop a trailing " ; comment" / " # comment" that is outside quotes. */
static void cfg_strip_comment(wchar_t *value)
{
    size_t i;
    size_t len = wcslen(value);
    wchar_t quote = L'\0';

    for (i = 0; i < len; ++i) {
        wchar_t c = value[i];

        if (quote != L'\0') {
            if (c == quote) {
                quote = L'\0';
            }
            continue;
        }
        if ((c == L'"' || c == L'\'') && i == 0) {
            quote = c;
            continue;
        }
        if ((c == L';' || c == L'#') && i > 0 && cfg_is_space(value[i - 1])) {
            value[i] = L'\0';
            return;
        }
    }
}

static void cfg_unquote(wchar_t *value)
{
    size_t len = wcslen(value);

    if (len >= 2 &&
        (value[0] == L'"' || value[0] == L'\'') &&
        value[len - 1] == value[0]) {
        memmove(value, value + 1, (len - 2) * sizeof(wchar_t));
        value[len - 2] = L'\0';
    }
}

BOOL cfg_parse_bool(const wchar_t *text, BOOL fallback)
{
    if (text == NULL) {
        return fallback;
    }
    if (lstrcmpiW(text, L"1") == 0 || lstrcmpiW(text, L"true") == 0 ||
        lstrcmpiW(text, L"yes") == 0 || lstrcmpiW(text, L"on") == 0) {
        return TRUE;
    }
    if (lstrcmpiW(text, L"0") == 0 || lstrcmpiW(text, L"false") == 0 ||
        lstrcmpiW(text, L"no") == 0 || lstrcmpiW(text, L"off") == 0) {
        return FALSE;
    }
    return fallback;
}

CfgLanguage cfg_parse_language(const wchar_t *text, CfgLanguage fallback)
{
    if (text == NULL) {
        return fallback;
    }
    if (lstrcmpiW(text, L"auto") == 0 || text[0] == L'\0') {
        return CFG_LANG_AUTO;
    }
    if (lstrcmpiW(text, L"ru") == 0 || lstrcmpiW(text, L"rus") == 0 ||
        lstrcmpiW(text, L"russian") == 0 || lstrcmpiW(text, L"ru-ru") == 0) {
        return CFG_LANG_RU;
    }
    if (lstrcmpiW(text, L"en") == 0 || lstrcmpiW(text, L"eng") == 0 ||
        lstrcmpiW(text, L"english") == 0 || lstrcmpiW(text, L"en-us") == 0 ||
        lstrcmpiW(text, L"en-gb") == 0) {
        return CFG_LANG_EN;
    }
    return fallback;
}

static BOOL cfg_parse_uint(const wchar_t *text, unsigned int *value)
{
    wchar_t *end = NULL;
    unsigned long parsed;

    if (text == NULL || text[0] == L'\0' || text[0] == L'-') {
        return FALSE;
    }
    parsed = wcstoul(text, &end, 10);
    if (end == text || end == NULL || *end != L'\0') {
        return FALSE;
    }
    if (parsed > 0xFFFFFFFFUL) {
        return FALSE;
    }
    if (value != NULL) {
        *value = (unsigned int)parsed;
    }
    return TRUE;
}

/* 64-bit unsigned decimal; FALSE on an empty value, a sign or trailing junk. */
static BOOL cfg_parse_u64(const wchar_t *text, uint64_t *value)
{
    wchar_t *end = NULL;
    unsigned long long parsed;

    if (text == NULL || text[0] == L'\0' || text[0] == L'-') {
        return FALSE;
    }
    parsed = wcstoull(text, &end, 10);
    if (end == text || end == NULL || *end != L'\0') {
        return FALSE;
    }
    if (value != NULL) {
        *value = (uint64_t)parsed;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Package array                                                      */
/* ------------------------------------------------------------------ */

/*
 * Return the slot for [Package.index], growing the array and filling the new
 * slots with the package defaults (Required=1).
 */
static CfgPackage *cfg_package_at(CfgManifest *manifest, size_t index)
{
    CfgPackage *grown;
    size_t i;

    if (manifest == NULL || index >= CFG_MAX_PACKAGES) {
        return NULL;
    }
    if (index >= manifest->package_count) {
        grown = (CfgPackage *)realloc(manifest->packages,
                                      (index + 1) * sizeof *grown);
        if (grown == NULL) {
            return NULL;
        }
        manifest->packages = grown;
        for (i = manifest->package_count; i <= index; ++i) {
            memset(&manifest->packages[i], 0, sizeof manifest->packages[i]);
            manifest->packages[i].required = TRUE;
            manifest->packages[i].selected = TRUE;
        }
        manifest->package_count = index + 1;
    }
    return &manifest->packages[index];
}

/* ------------------------------------------------------------------ */
/*  Shortcut array                                                     */
/* ------------------------------------------------------------------ */

/*
 * Return the slot for [Shortcut.index], growing the array and filling the new
 * slots with defaults: both destinations enabled (the user's global choice is
 * applied in cfg_finalize() unless the section spells the key out).
 */
static CfgShortcut *cfg_shortcut_at(CfgManifest *manifest, size_t index)
{
    CfgShortcut *grown;
    size_t i;

    if (manifest == NULL || index >= CFG_MAX_SHORTCUTS) {
        return NULL;
    }
    if (index >= manifest->shortcut_count) {
        grown = (CfgShortcut *)realloc(manifest->shortcuts,
                                       (index + 1) * sizeof *grown);
        if (grown == NULL) {
            return NULL;
        }
        manifest->shortcuts = grown;
        for (i = manifest->shortcut_count; i <= index; ++i) {
            memset(&manifest->shortcuts[i], 0, sizeof manifest->shortcuts[i]);
            manifest->shortcuts[i].desktop = TRUE;
            manifest->shortcuts[i].start_menu = TRUE;
        }
        manifest->shortcut_count = index + 1;
    }
    return &manifest->shortcuts[index];
}


/* ------------------------------------------------------------------ */
/*  Section and key dispatch                                           */
/* ------------------------------------------------------------------ */

static BOOL cfg_prefix_ci(const wchar_t *text, const wchar_t *prefix,
                          const wchar_t **rest)
{
    size_t i = 0;

    while (prefix[i] != L'\0') {
        if (text[i] == L'\0' || towlower(text[i]) != towlower(prefix[i])) {
            return FALSE;
        }
        ++i;
    }
    *rest = text + i;
    return TRUE;
}

static BOOL cfg_section_begin(CfgParser *parser, const wchar_t *name,
                              unsigned int line_no, wchar_t *error,
                              size_t error_cap)
{
    const wchar_t *rest = NULL;
    unsigned int index = 0;

    if (lstrcmpiW(name, L"General") == 0) {
        parser->section = CFG_SEC_GENERAL;
        return TRUE;
    }
    if (lstrcmpiW(name, L"Wizard") == 0) {
        parser->section = CFG_SEC_WIZARD;
        return TRUE;
    }
    if (cfg_prefix_ci(name, L"Package.", &rest)) {
        if (!cfg_parse_uint(rest, &index)) {
            cfg_set_error(error, error_cap,
                          L"Строка %u: некорректный номер секции [%ls].",
                          line_no, name);
            return FALSE;
        }
        if (index >= CFG_MAX_PACKAGES) {
            cfg_set_error(error, error_cap,
                          L"Строка %u: [%ls] превышает предел в %u пакетов.",
                          line_no, name, (unsigned int)CFG_MAX_PACKAGES);
            return FALSE;
        }
        if (cfg_package_at(parser->manifest, (size_t)index) == NULL) {
            cfg_set_error(error, error_cap,
                          L"Строка %u: недостаточно памяти для [%ls].",
                          line_no, name);
            return FALSE;
        }
        parser->section = CFG_SEC_PACKAGE;
        parser->package_index = (size_t)index;
        return TRUE;
    }
    if (cfg_prefix_ci(name, L"Shortcut.", &rest)) {
        if (!cfg_parse_uint(rest, &index)) {
            cfg_set_error(error, error_cap,
                          L"Строка %u: некорректный номер секции [%ls].",
                          line_no, name);
            return FALSE;
        }
        if (index >= CFG_MAX_SHORTCUTS) {
            cfg_set_error(error, error_cap,
                          L"Строка %u: [%ls] превышает предел в %u ярлыков.",
                          line_no, name, (unsigned int)CFG_MAX_SHORTCUTS);
            return FALSE;
        }
        if (cfg_shortcut_at(parser->manifest, (size_t)index) == NULL) {
            cfg_set_error(error, error_cap,
                          L"Строка %u: недостаточно памяти для [%ls].",
                          line_no, name);
            return FALSE;
        }
        parser->section = CFG_SEC_SHORTCUT;
        parser->shortcut_index = (size_t)index;
        return TRUE;
    }
    /* Unknown sections are ignored on purpose (forward compatibility). */
    parser->section = CFG_SEC_UNKNOWN;
    return TRUE;
}

static BOOL cfg_key_general(CfgManifest *manifest, const wchar_t *key,
                            const wchar_t *value)
{
    CfgGeneral *general = &manifest->general;

    if (lstrcmpiW(key, L"AppName") == 0) {
        cfg_copy(general->app_name, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"AppName_ru") == 0) {
        cfg_copy(general->app_name_ru, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"AppName_en") == 0) {
        cfg_copy(general->app_name_en, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Language") == 0) {
        general->language = cfg_parse_language(value, general->language);
    } else if (lstrcmpiW(key, L"AppVersion") == 0) {
        cfg_copy(general->app_version, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Publisher") == 0) {
        cfg_copy(general->publisher, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"Publisher_ru") == 0) {
        cfg_copy(general->publisher_ru, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"Publisher_en") == 0) {
        cfg_copy(general->publisher_en, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"DefaultInstallDir") == 0) {
        cfg_copy(general->default_install_dir, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"MainExecutable") == 0) {
        cfg_copy(general->main_executable, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"RegFile") == 0) {
        cfg_copy(general->reg_file, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"CreateDesktopShortcut") == 0) {
        general->create_desktop_shortcut =
            cfg_parse_bool(value, general->create_desktop_shortcut);
    } else if (lstrcmpiW(key, L"CreateStartMenuShortcut") == 0) {
        general->create_start_menu_shortcut =
            cfg_parse_bool(value, general->create_start_menu_shortcut);
    } else if (lstrcmpiW(key, L"RunAfter") == 0) {
        cfg_copy(general->run_after, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"RunAfterArgs") == 0) {
        cfg_copy(general->run_after_args, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"RunAfterDir") == 0) {
        cfg_copy(general->run_after_dir, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"RunAfterWait") == 0) {
        general->run_after_wait = cfg_parse_bool(value, general->run_after_wait);
    } else if (lstrcmpiW(key, L"FinishLaunchExe") == 0) {
        cfg_copy(general->finish_launch_exe, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"FinishLaunchArgs") == 0) {
        cfg_copy(general->finish_launch_args, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"FinishLaunchDir") == 0) {
        cfg_copy(general->finish_launch_dir, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"FinishLaunchName") == 0) {
        cfg_copy(general->finish_launch_name, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"FinishLaunchName_ru") == 0) {
        cfg_copy(general->finish_launch_name_ru, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"FinishLaunchName_en") == 0) {
        cfg_copy(general->finish_launch_name_en, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"FinishLaunchChecked") == 0) {
        general->finish_launch_checked =
            cfg_parse_bool(value, general->finish_launch_checked);
    }
    return TRUE;
}


static BOOL cfg_key_wizard(CfgManifest *manifest, const wchar_t *key,
                           const wchar_t *value)
{
    CfgWizard *wizard = &manifest->wizard;

    if (lstrcmpiW(key, L"ShowSplash") == 0) {
        wizard->show_splash = cfg_parse_bool(value, wizard->show_splash);
    } else if (lstrcmpiW(key, L"SplashDurationMs") == 0) {
        unsigned int ms = 0;
        if (cfg_parse_uint(value, &ms)) {
            wizard->splash_duration_ms = (ms > 60000u) ? 60000u : ms;
        }
    } else if (lstrcmpiW(key, L"ShowWelcome") == 0) {
        wizard->show_welcome = cfg_parse_bool(value, wizard->show_welcome);
    } else if (lstrcmpiW(key, L"ShowReadme") == 0) {
        wizard->show_readme = cfg_parse_bool(value, wizard->show_readme);
    } else if (lstrcmpiW(key, L"ReadmeFile") == 0) {
        cfg_copy(wizard->readme_file, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"ReadmeFile_ru") == 0) {
        cfg_copy(wizard->readme_file_ru, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"ReadmeFile_en") == 0) {
        cfg_copy(wizard->readme_file_en, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"ShowComponents") == 0) {
        wizard->show_components =
            cfg_parse_bool(value, wizard->show_components);
    } else if (lstrcmpiW(key, L"ShowFinish") == 0) {
        wizard->show_finish = cfg_parse_bool(value, wizard->show_finish);
    }
    return TRUE;
}

static BOOL cfg_key_package(CfgParser *parser, const wchar_t *key,
                            const wchar_t *value, unsigned int line_no,
                            wchar_t *error, size_t error_cap)
{
    CfgPackage *package = cfg_package_at(parser->manifest,
                                         parser->package_index);

    if (package == NULL) {
        cfg_set_error(error, error_cap,
                      L"Строка %u: недостаточно памяти для пакета.", line_no);
        return FALSE;
    }
    if (lstrcmpiW(key, L"Name") == 0) {
        cfg_copy(package->name, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Name_ru") == 0) {
        cfg_copy(package->name_ru, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Name_en") == 0) {
        cfg_copy(package->name_en, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Archive") == 0) {
        cfg_copy(package->archive, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"SubDir") == 0) {
        cfg_copy(package->subdir, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"RegFile") == 0) {
        cfg_copy(package->reg_file, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"SizeMB") == 0) {
        uint64_t megabytes = 0;

        if (cfg_parse_u64(value, &megabytes)) {
            package->size_mb = megabytes;
        }
    } else if (lstrcmpiW(key, L"Required") == 0) {
        package->required = cfg_parse_bool(value, package->required);
    }
    return TRUE;
}

static BOOL cfg_key_shortcut(CfgParser *parser, const wchar_t *key,
                             const wchar_t *value, unsigned int line_no,
                             wchar_t *error, size_t error_cap)
{
    CfgShortcut *shortcut = cfg_shortcut_at(parser->manifest,
                                            parser->shortcut_index);

    if (shortcut == NULL) {
        cfg_set_error(error, error_cap,
                      L"Строка %u: недостаточно памяти для ярлыка.", line_no);
        return FALSE;
    }
    if (lstrcmpiW(key, L"Name") == 0) {
        cfg_copy(shortcut->name, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Name_ru") == 0) {
        cfg_copy(shortcut->name_ru, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Name_en") == 0) {
        cfg_copy(shortcut->name_en, CFG_NAME_CAP, value);
    } else if (lstrcmpiW(key, L"Target") == 0) {
        cfg_copy(shortcut->target, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"Args") == 0) {
        cfg_copy(shortcut->args, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"Icon") == 0) {
        cfg_copy(shortcut->icon, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"WorkDir") == 0) {
        cfg_copy(shortcut->work_dir, CFG_PATH_CAP, value);
    } else if (lstrcmpiW(key, L"Description") == 0) {
        cfg_copy(shortcut->description, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"Description_ru") == 0) {
        cfg_copy(shortcut->description_ru, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"Description_en") == 0) {
        cfg_copy(shortcut->description_en, CFG_TEXT_CAP, value);
    } else if (lstrcmpiW(key, L"Desktop") == 0) {
        shortcut->desktop = cfg_parse_bool(value, shortcut->desktop);
        shortcut->desktop_set = TRUE;
    } else if (lstrcmpiW(key, L"StartMenu") == 0) {
        shortcut->start_menu = cfg_parse_bool(value, shortcut->start_menu);
        shortcut->start_menu_set = TRUE;
    }
    return TRUE;
}

static BOOL cfg_process_line(CfgParser *parser, wchar_t *line,
                             unsigned int line_no, wchar_t *error,
                             size_t error_cap)
{
    wchar_t *equals;
    wchar_t *key;
    wchar_t *value;

    if (line[0] == L'\0' || line[0] == L';' || line[0] == L'#') {
        return TRUE;
    }
    if (line[0] == L'[') {
        wchar_t *close = wcschr(line + 1, L']');
        if (close == NULL) {
            cfg_set_error(error, error_cap,
                          L"Строка %u: не закрыта секция: %ls", line_no, line);
            return FALSE;
        }
        *close = L'\0';
        return cfg_section_begin(parser, cfg_trim(line + 1), line_no, error,
                                 error_cap);
    }
    equals = wcschr(line, L'=');
    if (equals == NULL) {
        return TRUE;  /* a stray line without '=' is ignored */
    }
    *equals = L'\0';
    key = cfg_trim(line);
    value = cfg_trim(equals + 1);
    cfg_strip_comment(value);
    value = cfg_trim(value);
    cfg_unquote(value);
    if (key[0] == L'\0') {
        return TRUE;
    }

    switch (parser->section) {
    case CFG_SEC_GENERAL:
        return cfg_key_general(parser->manifest, key, value);
    case CFG_SEC_WIZARD:
        return cfg_key_wizard(parser->manifest, key, value);
    case CFG_SEC_PACKAGE:
        return cfg_key_package(parser, key, value, line_no, error, error_cap);
    case CFG_SEC_SHORTCUT:
        return cfg_key_shortcut(parser, key, value, line_no, error, error_cap);
    case CFG_SEC_NONE:
    case CFG_SEC_UNKNOWN:
    default:
        break;  /* keys outside a known section are ignored */
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Defaults, finalisation and public API                              */
/* ------------------------------------------------------------------ */

void cfg_manifest_init(CfgManifest *manifest)
{
    if (manifest == NULL) {
        return;
    }
    memset(manifest, 0, sizeof *manifest);
    cfg_copy(manifest->general.app_name, CFG_NAME_CAP, L"Application");
    cfg_copy(manifest->general.app_version, CFG_NAME_CAP, L"1.0");
    manifest->general.create_desktop_shortcut = TRUE;
    manifest->general.create_start_menu_shortcut = TRUE;
    manifest->general.run_after_wait = TRUE;
    manifest->general.finish_launch_checked = TRUE;

    manifest->wizard.show_splash = TRUE;
    manifest->wizard.splash_duration_ms = 1500;
    manifest->wizard.show_welcome = TRUE;
    manifest->wizard.show_readme = TRUE;
    cfg_copy(manifest->wizard.readme_file, CFG_PATH_CAP, L"readme.txt");
    manifest->wizard.show_components = TRUE;
    manifest->wizard.show_finish = TRUE;
}

void cfg_manifest_free(CfgManifest *manifest)
{
    if (manifest == NULL) {
        return;
    }
    free(manifest->packages);
    free(manifest->shortcuts);
    cfg_manifest_init(manifest);
}

/* "%ProgramFiles%\<app name>" - the folder used when DefaultInstallDir is
 * absent.  One helper, because localization may have to rebuild it. */
static void cfg_build_install_dir(wchar_t *dest, size_t cap,
                                  const wchar_t *app_name)
{
    wchar_t pattern[CFG_PATH_CAP];

    (void)swprintf(pattern, CFG_PATH_CAP, L"%%ProgramFiles%%\\%ls", app_name);
    cfg_copy(dest, cap, pattern);
}

/* Expand %VAR% in place; the value stays as it is when Windows cannot. */
static void cfg_expand_path(wchar_t *path, size_t cap)
{
    wchar_t expanded[CFG_PATH_CAP];
    DWORD needed;

    needed = ExpandEnvironmentStringsW(path, expanded, (DWORD)cap);
    if (needed > 0 && needed <= (DWORD)cap) {
        cfg_copy(path, cap, expanded);
    }
}

static void cfg_finalize(CfgManifest *manifest)
{
    wchar_t name[CFG_NAME_CAP];
    size_t read;
    size_t write;

    if (manifest->general.app_name[0] == L'\0') {
        cfg_copy(manifest->general.app_name, CFG_NAME_CAP, L"Application");
    }
    if (manifest->general.app_version[0] == L'\0') {
        cfg_copy(manifest->general.app_version, CFG_NAME_CAP, L"1.0");
    }
    if (manifest->wizard.readme_file[0] == L'\0') {
        cfg_copy(manifest->wizard.readme_file, CFG_PATH_CAP, L"readme.txt");
    }

    /* Keep the parsed base strings: cfg_manifest_localize() falls back to them
     * and restoring them makes switching the language repeatable. */
    cfg_copy(manifest->general.app_name_base, CFG_NAME_CAP,
             manifest->general.app_name);
    cfg_copy(manifest->general.publisher_base, CFG_TEXT_CAP,
             manifest->general.publisher);
    cfg_copy(manifest->wizard.readme_file_base, CFG_PATH_CAP,
             manifest->wizard.readme_file);
    cfg_copy(manifest->general.finish_launch_name_base, CFG_NAME_CAP,
             manifest->general.finish_launch_name);

    if (manifest->general.default_install_dir[0] == L'\0') {
        manifest->general.default_install_dir_derived = TRUE;
        cfg_build_install_dir(manifest->general.default_install_dir,
                              CFG_PATH_CAP, manifest->general.app_name);
    }
    cfg_expand_path(manifest->general.default_install_dir, CFG_PATH_CAP);

    /* The launch fields may name a system tool, e.g.
     * %SystemRoot%\System32\cmd.exe, so they are expanded as well. */
    cfg_expand_path(manifest->general.run_after, CFG_PATH_CAP);
    cfg_expand_path(manifest->general.run_after_dir, CFG_PATH_CAP);
    cfg_expand_path(manifest->general.finish_launch_exe, CFG_PATH_CAP);
    cfg_expand_path(manifest->general.finish_launch_dir, CFG_PATH_CAP);

    /* Drop empty [Package.N] slots and name the remaining ones. */
    write = 0;
    for (read = 0; read < manifest->package_count; ++read) {
        CfgPackage package = manifest->packages[read];

        if (package.name[0] == L'\0' && package.archive[0] == L'\0') {
            continue;
        }
        if (package.name[0] == L'\0') {
            (void)swprintf(name, CFG_NAME_CAP, L"Компонент %u",
                           (unsigned int)(write + 1));
            cfg_copy(package.name, CFG_NAME_CAP, name);
        }
        cfg_copy(package.name_base, CFG_NAME_CAP, package.name);
        package.selected = package.required;
        manifest->packages[write] = package;
        ++write;
    }
    manifest->package_count = write;

    /* Drop [Shortcut.N] slots without a target and finish their defaults. */
    write = 0;
    for (read = 0; read < manifest->shortcut_count; ++read) {
        CfgShortcut shortcut = manifest->shortcuts[read];

        if (shortcut.target[0] == L'\0') {
            continue;
        }
        if (shortcut.name[0] == L'\0') {
            cfg_copy(shortcut.name, CFG_NAME_CAP, manifest->general.app_name);
        }
        cfg_copy(shortcut.name_base, CFG_NAME_CAP, shortcut.name);
        cfg_copy(shortcut.description_base, CFG_TEXT_CAP,
                 shortcut.description);
        if (!shortcut.desktop_set) {
            shortcut.desktop = manifest->general.create_desktop_shortcut;
        }
        if (!shortcut.start_menu_set) {
            shortcut.start_menu = manifest->general.create_start_menu_shortcut;
        }
        manifest->shortcuts[write] = shortcut;
        ++write;
    }
    manifest->shortcut_count = write;

    /*
     * Manifests written for step 1/2 only have MainExecutable: generate the
     * shortcut they used to get so the visible behaviour does not change.
     */
    if (manifest->shortcut_count == 0 &&
        manifest->general.main_executable[0] != L'\0') {
        CfgShortcut *shortcut = cfg_shortcut_at(manifest, 0);

        if (shortcut != NULL) {
            cfg_copy(shortcut->name, CFG_NAME_CAP, manifest->general.app_name);
            cfg_copy(shortcut->name_base, CFG_NAME_CAP,
                     manifest->general.app_name);
            cfg_copy(shortcut->target, CFG_PATH_CAP,
                     manifest->general.main_executable);
            cfg_copy(shortcut->description, CFG_TEXT_CAP,
                     manifest->general.app_name);
            cfg_copy(shortcut->description_base, CFG_TEXT_CAP,
                     manifest->general.app_name);
            shortcut->desktop = manifest->general.create_desktop_shortcut;
            shortcut->start_menu = manifest->general.create_start_menu_shortcut;
            shortcut->derived = TRUE;
        }
    }

    /* The Finish page offers MainExecutable when no explicit launch is set. */
    if (manifest->general.finish_launch_exe[0] == L'\0' &&
        manifest->general.main_executable[0] != L'\0') {
        cfg_copy(manifest->general.finish_launch_exe, CFG_PATH_CAP,
                 manifest->general.main_executable);
    }
}

BOOL cfg_manifest_load(const wchar_t *path, CfgManifest *manifest,
                       wchar_t *error, size_t error_cap)
{
    CfgParser parser;
    TextEncoding encoding = TEXT_ENC_UTF8;
    wchar_t *text = NULL;
    wchar_t *line;
    unsigned int line_no = 0;
    DWORD full;
    BOOL ok = TRUE;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (manifest == NULL || path == NULL || path[0] == L'\0') {
        cfg_set_error(error, error_cap, L"Конфигурация: неверный аргумент.");
        return FALSE;
    }
    cfg_manifest_init(manifest);

    full = GetFullPathNameW(path, (DWORD)CFG_PATH_CAP, manifest->source_path,
                            NULL);
    if (full == 0 || full >= (DWORD)CFG_PATH_CAP) {
        cfg_copy(manifest->source_path, CFG_PATH_CAP, path);
    }

    if (!text_load_file(path, &text, &encoding)) {
        cfg_set_error(error, error_cap,
                      L"Не удалось прочитать файл конфигурации:\n%ls\n"
                      L"Код ошибки Windows: %lu.",
                      path, (unsigned long)GetLastError());
        return FALSE;
    }

    parser.manifest = manifest;
    parser.section = CFG_SEC_NONE;
    parser.package_index = 0;

    line = text;
    while (line != NULL && ok) {
        wchar_t *next = wcschr(line, L'\n');

        if (next != NULL) {
            *next = L'\0';
            ++next;
        }
        ++line_no;
        ok = cfg_process_line(&parser, cfg_trim(line), line_no, error,
                              error_cap);
        line = next;
    }
    text_free(text);

    if (!ok) {
        cfg_manifest_free(manifest);
        return FALSE;
    }
    cfg_finalize(manifest);
    return TRUE;
}

size_t cfg_optional_package_count(const CfgManifest *manifest)
{
    size_t i;
    size_t count = 0;

    if (manifest == NULL) {
        return 0;
    }
    for (i = 0; i < manifest->package_count; ++i) {
        if (!manifest->packages[i].required) {
            ++count;
        }
    }
    return count;
}

/* Localized value when it is present, the base value otherwise. */
static const wchar_t *cfg_pick(const wchar_t *localized, const wchar_t *base)
{
    if (localized != NULL && localized[0] != L'\0') {
        return localized;
    }
    return base;
}

void cfg_manifest_localize(CfgManifest *manifest, CfgLanguage language)
{
    size_t i;

    if (manifest == NULL) {
        return;
    }
    manifest->general.language = language;

    if (language == CFG_LANG_RU) {
        cfg_copy(manifest->general.app_name, CFG_NAME_CAP,
                 cfg_pick(manifest->general.app_name_ru,
                          manifest->general.app_name_base));
        cfg_copy(manifest->general.publisher, CFG_TEXT_CAP,
                 cfg_pick(manifest->general.publisher_ru,
                          manifest->general.publisher_base));
        cfg_copy(manifest->wizard.readme_file, CFG_PATH_CAP,
                 cfg_pick(manifest->wizard.readme_file_ru,
                          manifest->wizard.readme_file_base));
    } else if (language == CFG_LANG_EN) {
        cfg_copy(manifest->general.app_name, CFG_NAME_CAP,
                 cfg_pick(manifest->general.app_name_en,
                          manifest->general.app_name_base));
        cfg_copy(manifest->general.publisher, CFG_TEXT_CAP,
                 cfg_pick(manifest->general.publisher_en,
                          manifest->general.publisher_base));
        cfg_copy(manifest->wizard.readme_file, CFG_PATH_CAP,
                 cfg_pick(manifest->wizard.readme_file_en,
                          manifest->wizard.readme_file_base));
    } else {
        cfg_copy(manifest->general.app_name, CFG_NAME_CAP,
                 manifest->general.app_name_base);
        cfg_copy(manifest->general.publisher, CFG_TEXT_CAP,
                 manifest->general.publisher_base);
        cfg_copy(manifest->wizard.readme_file, CFG_PATH_CAP,
                 manifest->wizard.readme_file_base);
    }

    /* FinishLaunchName_xx -> finish_launch_name (empty = wizard default). */
    if (language == CFG_LANG_RU) {
        cfg_copy(manifest->general.finish_launch_name, CFG_NAME_CAP,
                 cfg_pick(manifest->general.finish_launch_name_ru,
                          manifest->general.finish_launch_name_base));
    } else if (language == CFG_LANG_EN) {
        cfg_copy(manifest->general.finish_launch_name, CFG_NAME_CAP,
                 cfg_pick(manifest->general.finish_launch_name_en,
                          manifest->general.finish_launch_name_base));
    } else {
        cfg_copy(manifest->general.finish_launch_name, CFG_NAME_CAP,
                 manifest->general.finish_launch_name_base);
    }

    for (i = 0; i < manifest->shortcut_count; ++i) {
        CfgShortcut *shortcut = &manifest->shortcuts[i];
        const wchar_t *name;
        const wchar_t *description;

        if (shortcut->derived) {
            /* Generated from MainExecutable: follow the localized AppName. */
            cfg_copy(shortcut->name, CFG_NAME_CAP,
                     manifest->general.app_name);
            cfg_copy(shortcut->description, CFG_TEXT_CAP,
                     manifest->general.app_name);
            continue;
        }
        if (language == CFG_LANG_RU) {
            name = cfg_pick(shortcut->name_ru, shortcut->name_base);
            description = cfg_pick(shortcut->description_ru,
                                   shortcut->description_base);
        } else if (language == CFG_LANG_EN) {
            name = cfg_pick(shortcut->name_en, shortcut->name_base);
            description = cfg_pick(shortcut->description_en,
                                   shortcut->description_base);
        } else {
            name = shortcut->name_base;
            description = shortcut->description_base;
        }
        cfg_copy(shortcut->name, CFG_NAME_CAP, name);
        cfg_copy(shortcut->description, CFG_TEXT_CAP, description);
    }

    for (i = 0; i < manifest->package_count; ++i) {
        CfgPackage *package = &manifest->packages[i];
        const wchar_t *name;

        if (language == CFG_LANG_RU) {
            name = cfg_pick(package->name_ru, package->name_base);
        } else if (language == CFG_LANG_EN) {
            name = cfg_pick(package->name_en, package->name_base);
        } else {
            name = package->name_base;
        }
        cfg_copy(package->name, CFG_NAME_CAP, name);
    }

    /* The default folder follows AppName when the key was not given. */
    if (manifest->general.default_install_dir_derived) {
        cfg_build_install_dir(manifest->general.default_install_dir,
                              CFG_PATH_CAP, manifest->general.app_name);
        cfg_expand_path(manifest->general.default_install_dir, CFG_PATH_CAP);
    }
}

