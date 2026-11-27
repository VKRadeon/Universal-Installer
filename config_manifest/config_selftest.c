/*
 * config_selftest.c - console self-tests for the installer.ini parser.
 *
 * Every case writes a temporary manifest under %TEMP%\cfg_selftest_<pid>,
 * loads it through the public API and checks the resulting CfgManifest.
 * ASCII-only output; the exit code is the number of failed cases.
 *
 *   gcc -std=c11 -Wall -Wextra -Werror -pedantic -DUNICODE -D_UNICODE \
 *       -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -I. config_selftest.c \
 *       config.c text_encoding.c -o build\config_selftest.exe -ladvapi32
 */

#include <windows.h>

#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "config.h"

static int g_failures = 0;
static wchar_t g_dir[MAX_PATH];

static void check(BOOL condition, const char *name)
{
    if (condition) {
        printf("PASS %s\n", name);
    } else {
        ++g_failures;
        printf("FAIL %s\n", name);
    }
}

static BOOL write_bytes(const wchar_t *name, const void *data, size_t size)
{
    wchar_t path[MAX_PATH];
    HANDLE file;
    DWORD written = 0;
    BOOL ok;

    if (swprintf(path, MAX_PATH, L"%ls%ls", g_dir, name) < 0) {
        return FALSE;
    }
    file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ok = WriteFile(file, data, (DWORD)size, &written, NULL) &&
         written == (DWORD)size;
    CloseHandle(file);
    return ok;
}

static BOOL write_text(const wchar_t *name, const char *ascii)
{
    return write_bytes(name, ascii, strlen(ascii));
}

/* Load `<dir><name>` and report the outcome; the caller owns `manifest`. */
static BOOL load(const wchar_t *name, CfgManifest *manifest, wchar_t *error,
                 size_t error_cap)
{
    wchar_t path[MAX_PATH];

    if (swprintf(path, MAX_PATH, L"%ls%ls", g_dir, name) < 0) {
        return FALSE;
    }
    return cfg_manifest_load(path, manifest, error, error_cap);
}

static void test_defaults(void)
{
    CfgManifest manifest;
    wchar_t error[512];
    wchar_t program_files[CFG_PATH_CAP] = L"";
    DWORD got;

    check(write_text(L"empty.ini", ""), "io/write empty.ini");
    check(load(L"empty.ini", &manifest, error, 512), "defaults/loads");
    check(wcscmp(manifest.general.app_name, L"Application") == 0,
          "defaults/app_name");
    check(wcscmp(manifest.general.app_version, L"1.0") == 0,
          "defaults/app_version");
    check(manifest.general.create_desktop_shortcut == TRUE,
          "defaults/desktop_shortcut");
    check(manifest.general.create_start_menu_shortcut == TRUE,
          "defaults/start_menu_shortcut");
    check(manifest.wizard.show_splash == TRUE, "defaults/show_splash");
    check(manifest.wizard.splash_duration_ms == 1500,
          "defaults/splash_duration");
    check(manifest.wizard.show_welcome == TRUE, "defaults/show_welcome");
    check(manifest.wizard.show_readme == TRUE, "defaults/show_readme");
    check(wcscmp(manifest.wizard.readme_file, L"readme.txt") == 0,
          "defaults/readme_file");
    check(manifest.wizard.show_components == TRUE,
          "defaults/show_components");
    check(manifest.wizard.show_finish == TRUE, "defaults/show_finish");
    check(manifest.package_count == 0, "defaults/no_packages");
    check(manifest.general.reg_file[0] == L'\0', "defaults/no_reg_file");
    check(manifest.source_path[0] != L'\0', "defaults/source_path");
    check(manifest.general.language == CFG_LANG_AUTO, "defaults/language_auto");
    check(manifest.general.default_install_dir_derived == TRUE,
          "defaults/install_dir_derived");

    got = GetEnvironmentVariableW(L"ProgramFiles", program_files,
                                  CFG_PATH_CAP);
    check(got > 0 &&
          wcsncmp(manifest.general.default_install_dir, program_files,
                  wcslen(program_files)) == 0,
          "defaults/program_files_expanded");
    check(wcscmp(manifest.general.default_install_dir +
                 wcslen(manifest.general.default_install_dir) -
                 wcslen(L"\\Application"), L"\\Application") == 0,
          "defaults/install_dir_uses_app_name");
    cfg_manifest_free(&manifest);
}

static void test_general(void)
{
    static const char ini[] =
        "; leading comment\r\n"
        "[General]\r\n"
        "appname = \"My Game\"   ; quoted value with a trailing comment\r\n"
        "AppVersion=2.5.1\r\n"
        "Publisher=VKRadeon\r\n"
        "DefaultInstallDir=%ProgramFiles%\\MyGame\r\n"
        "MainExecutable=bin\\game.exe\r\n"
        "RegFile=shared\\app.reg\r\n"
        "CreateDesktopShortcut=0\r\n"
        "CreateStartMenuShortcut = no\r\n"
        "\r\n"
        "[Unknown]\r\n"
        "AppName=Ignored\r\n"
        "[Wizard]\r\n"
        "ShowSplash=off\r\n"
        "SplashDurationMs=999999\r\n"
        "ShowWelcome=0\r\n"
        "ShowReadme=false\r\n"
        "ReadmeFile=\"docs\\readme.txt\"\r\n"
        "ShowComponents=0\r\n"
        "ShowFinish=0\r\n";
    CfgManifest manifest;
    wchar_t error[512];
    wchar_t expected[CFG_PATH_CAP];
    wchar_t program_files[CFG_PATH_CAP] = L"";
    DWORD got;

    check(write_text(L"general.ini", ini), "io/write general.ini");
    check(load(L"general.ini", &manifest, error, 512), "general/loads");
    check(wcscmp(manifest.general.app_name, L"My Game") == 0,
          "general/app_name_quoted");
    check(wcscmp(manifest.general.app_version, L"2.5.1") == 0,
          "general/app_version");
    check(wcscmp(manifest.general.publisher, L"VKRadeon") == 0,
          "general/publisher");
    check(wcscmp(manifest.general.main_executable, L"bin\\game.exe") == 0,
          "general/main_executable");
    check(wcscmp(manifest.general.reg_file, L"shared\\app.reg") == 0,
          "general/reg_file");
    check(manifest.general.create_desktop_shortcut == FALSE,
          "general/desktop_shortcut_0");
    check(manifest.general.create_start_menu_shortcut == FALSE,
          "general/start_menu_shortcut_no");
    check(wcscmp(manifest.general.app_name, L"Ignored") != 0,
          "general/unknown_section");
    check(manifest.wizard.show_splash == FALSE, "wizard/splash_off");
    check(manifest.wizard.splash_duration_ms == 60000,
          "wizard/splash_duration_clamped");
    check(manifest.wizard.show_welcome == FALSE, "wizard/welcome_0");
    check(manifest.wizard.show_readme == FALSE, "wizard/readme_false");
    check(manifest.wizard.show_components == FALSE, "wizard/components_0");
    check(manifest.wizard.show_finish == FALSE, "wizard/finish_0");
    check(wcscmp(manifest.wizard.readme_file, L"docs\\readme.txt") == 0,
          "wizard/readme_file_unquoted");

    got = GetEnvironmentVariableW(L"ProgramFiles", program_files,
                                  CFG_PATH_CAP);
    if (got > 0 && swprintf(expected, CFG_PATH_CAP, L"%ls\\MyGame",
                            program_files) > 0) {
        check(wcscmp(manifest.general.default_install_dir, expected) == 0,
              "general/env_expanded");
    } else {
        check(FALSE, "general/env_expanded");
    }
    cfg_manifest_free(&manifest);
}


static void test_packages(void)
{
    static const char ini[] =
        "[Package.2]\r\n"
        "Name=HD Textures\r\n"
        "Archive=hd.part1.rar\r\n"
        "Required=0\r\n"
        "\r\n"
        "[Package.0]\r\n"
        "Name=Main game\r\n"
        "Archive=game.part1.rar\r\n"
        "Required=1\r\n"
        "SubDir=\r\n"
        "\r\n"
        "[Package.1]\r\n"
        "Name=Russian text\r\n"
        "Archive=rus.part1.rar\r\n"
        "Required=0\r\n"
        "SubDir=locale\\ru\r\n"
        "RegFile=rus.reg\r\n"
        "SizeMB=512\r\n";
    CfgManifest manifest;
    wchar_t error[512];

    check(write_text(L"packages.ini", ini), "io/write packages.ini");
    check(load(L"packages.ini", &manifest, error, 512), "packages/loads");
    check(manifest.package_count == 3, "packages/count");
    if (manifest.package_count == 3) {
        check(wcscmp(manifest.packages[0].name, L"Main game") == 0,
              "packages/order_0");
        check(wcscmp(manifest.packages[1].name, L"Russian text") == 0,
              "packages/order_1");
        check(wcscmp(manifest.packages[2].name, L"HD Textures") == 0,
              "packages/order_2");
        check(wcscmp(manifest.packages[0].archive, L"game.part1.rar") == 0,
              "packages/archive");
        check(manifest.packages[0].required == TRUE,
              "packages/required_true");
        check(manifest.packages[0].selected == TRUE,
              "packages/selected_required");
        check(manifest.packages[1].required == FALSE,
              "packages/required_false");
        check(manifest.packages[1].selected == FALSE,
              "packages/selected_optional");
        check(wcscmp(manifest.packages[1].subdir, L"locale\\ru") == 0,
              "packages/subdir");
        check(wcscmp(manifest.packages[1].reg_file, L"rus.reg") == 0,
              "packages/reg_file");
        check(manifest.packages[0].size_mb == 0, "packages/size_mb_absent");
        check(manifest.packages[1].size_mb == 512, "packages/size_mb");
        check(manifest.packages[2].subdir[0] == L'\0',
              "packages/subdir_empty");
    }
    check(cfg_optional_package_count(&manifest) == 2,
          "packages/optional_count");
    cfg_manifest_free(&manifest);
}

static void test_compaction(void)
{
    static const char ini[] =
        "[Package.1]\r\n"
        "Name=Second\r\n"
        "Archive=b.rar\r\n"
        "[Package.3]\r\n"
        "Name=Fourth\r\n"
        "Archive=d.rar\r\n"
        "Required=0\r\n"
        "[Package.5]\r\n"
        "Archive=nameless.rar\r\n";
    CfgManifest manifest;
    wchar_t error[512];

    check(write_text(L"gaps.ini", ini), "io/write gaps.ini");
    check(load(L"gaps.ini", &manifest, error, 512), "gaps/loads");
    check(manifest.package_count == 3, "gaps/count");
    if (manifest.package_count == 3) {
        check(wcscmp(manifest.packages[0].name, L"Second") == 0,
              "gaps/first");
        check(wcscmp(manifest.packages[1].name, L"Fourth") == 0,
              "gaps/second");
        check(manifest.packages[1].required == FALSE, "gaps/second_optional");
        check(wcscmp(manifest.packages[2].name, L"Компонент 3") == 0,
              "gaps/generated_name");
    }
    cfg_manifest_free(&manifest);
}


static void test_cp1251(void)
{
    /* "AppName=Игра" and "Publisher=Тест" in Windows-1251. */
    static const unsigned char ini[] =
        "[General]\r\n"
        "AppName=\xC8\xE3\xF0\xE0\r\n"
        "Publisher=\xD2\xE5\xF1\xF2\r\n"
        "[Package.0]\r\n"
        "Name=\xD0\xF3\xF1\xE8\xF4\xE8\xEA\xE0\xF2\xEE\xF0\r\n";
    CfgManifest manifest;
    wchar_t error[512];

    check(write_bytes(L"cp1251.ini", ini, sizeof ini - 1), "io/write cp1251");
    check(load(L"cp1251.ini", &manifest, error, 512), "cp1251/loads");
    check(wcscmp(manifest.general.app_name, L"Игра") == 0, "cp1251/app_name");
    check(wcscmp(manifest.general.publisher, L"Тест") == 0,
          "cp1251/publisher");
    check(manifest.package_count == 1, "cp1251/package_count");
    if (manifest.package_count == 1) {
        check(wcscmp(manifest.packages[0].name, L"Русификатор") == 0,
              "cp1251/package_name");
    }
    cfg_manifest_free(&manifest);
}

static void test_boms(void)
{
    static const char utf8_bom[] =
        "\xEF\xBB\xBF[General]\r\n"
        "AppName=Игра\r\n"
        "ShowWelcome=1\r\n";
    static const char utf8_lf[] =
        "[Wizard]\n"
        "ShowSplash=0\n"
        "ReadmeFile=docs/readme.txt\n";
    CfgManifest manifest;
    wchar_t error[512];
    wchar_t wide[] = L"[General]\r\nAppName=Тест\r\n";
    unsigned char utf16[256];
    size_t i;
    size_t len = wcslen(wide);

    check(write_bytes(L"utf8bom.ini", utf8_bom, sizeof utf8_bom - 1),
          "io/write utf8bom");
    check(load(L"utf8bom.ini", &manifest, error, 512), "bom/utf8_loads");
    check(wcscmp(manifest.general.app_name, L"Игра") == 0,
          "bom/utf8_app_name");
    cfg_manifest_free(&manifest);

    check(write_text(L"lf.ini", utf8_lf), "io/write lf");
    check(load(L"lf.ini", &manifest, error, 512), "bom/lf_loads");
    check(manifest.wizard.show_splash == FALSE, "bom/lf_value");
    check(wcscmp(manifest.wizard.readme_file, L"docs/readme.txt") == 0,
          "bom/lf_readme");
    cfg_manifest_free(&manifest);

    utf16[0] = 0xFF;
    utf16[1] = 0xFE;
    for (i = 0; i < len; ++i) {
        utf16[2 + i * 2] = (unsigned char)(wide[i] & 0xFF);
        utf16[3 + i * 2] = (unsigned char)((wide[i] >> 8) & 0xFF);
    }
    check(write_bytes(L"utf16.ini", utf16, 2 + len * 2), "io/write utf16");
    check(load(L"utf16.ini", &manifest, error, 512), "bom/utf16_loads");
    check(wcscmp(manifest.general.app_name, L"Тест") == 0,
          "bom/utf16_app_name");
    cfg_manifest_free(&manifest);
}

static void test_limits(void)
{
    static const char too_many[] = "[Package.64]\r\nArchive=a.rar\r\n";
    CfgManifest manifest;
    wchar_t error[512];
    char long_ini[512];
    const char *head = "[General]\r\nAppName=";
    size_t pos = strlen(head);

    check(write_text(L"limits.ini", too_many), "io/write limits.ini");
    check(!load(L"limits.ini", &manifest, error, 512),
          "limits/too_many_rejected");
    check(error[0] != L'\0', "limits/error_message");

    memcpy(long_ini, head, pos);
    memset(long_ini + pos, 'A', 400);
    pos += 400;
    memcpy(long_ini + pos, "\r\n", 3);
    check(write_bytes(L"long.ini", long_ini, pos + 2), "io/write long.ini");
    check(load(L"long.ini", &manifest, error, 512), "limits/long_loads");
    check(wcslen(manifest.general.app_name) == CFG_NAME_CAP - 1,
          "limits/truncated");
    check(manifest.general.app_name[CFG_NAME_CAP - 1] == L'\0',
          "limits/terminated");
    cfg_manifest_free(&manifest);
}

static void test_missing(void)
{
    CfgManifest manifest;
    wchar_t error[512];

    check(!load(L"does_not_exist.ini", &manifest, error, 512),
          "missing/rejected");
    check(error[0] != L'\0', "missing/error_message");
    check(wcscmp(manifest.general.app_name, L"Application") == 0,
          "missing/defaults_intact");
    check(manifest.package_count == 0, "missing/no_packages");
    check(!cfg_manifest_load(NULL, &manifest, error, 512),
          "missing/null_path_rejected");
}

static void test_localization(void)
{
    static const char ini[] =
        "[General]\r\n"
        "AppName=Base name\r\n"
        "AppName_ru=Пакет\r\n"
        "AppName_en=Base name\r\n"
        "Language=ru\r\n"
        "[Wizard]\r\n"
        "ReadmeFile=readme.txt\r\n"
        "ReadmeFile_ru=readme_ru.txt\r\n"
        "[Package.0]\r\n"
        "Name=Base component\r\n"
        "Name_en=Component\r\n"
        "Archive=a.rar\r\n"
        "[Package.1]\r\n"
        "Name=Untranslated\r\n"
        "Archive=b.rar\r\n";
    static const char explicit_dir[] =
        "[General]\r\n"
        "AppName=Base\r\n"
        "AppName_en=English\r\n"
        "DefaultInstallDir=C:\\Apps\\Fixed\r\n";
    CfgManifest manifest;
    wchar_t error[512];
    wchar_t expected[CFG_PATH_CAP];
    wchar_t program_files[CFG_PATH_CAP] = L"";
    DWORD got;

    check(cfg_parse_language(L"ru", CFG_LANG_AUTO) == CFG_LANG_RU,
          "i18n/parse_ru");
    check(cfg_parse_language(L"EN", CFG_LANG_AUTO) == CFG_LANG_EN,
          "i18n/parse_en_upper");
    check(cfg_parse_language(L"auto", CFG_LANG_RU) == CFG_LANG_AUTO,
          "i18n/parse_auto");
    check(cfg_parse_language(L"de", CFG_LANG_RU) == CFG_LANG_RU,
          "i18n/parse_unknown_fallback");
    check(cfg_parse_language(NULL, CFG_LANG_EN) == CFG_LANG_EN,
          "i18n/parse_null_fallback");

    check(write_text(L"i18n.ini", ini), "io/write i18n.ini");
    check(load(L"i18n.ini", &manifest, error, 512), "i18n/loads");
    check(manifest.general.language == CFG_LANG_RU, "i18n/language_ru");
    check(wcscmp(manifest.general.app_name, L"Base name") == 0,
          "i18n/base_before_localize");
    check(wcscmp(manifest.wizard.readme_file_ru, L"readme_ru.txt") == 0,
          "i18n/readme_ru_parsed");
    check(manifest.package_count == 2, "i18n/package_count");

    cfg_manifest_localize(&manifest, CFG_LANG_RU);
    check(wcscmp(manifest.general.app_name, L"Пакет") == 0, "i18n/ru_app_name");
    check(wcscmp(manifest.wizard.readme_file, L"readme_ru.txt") == 0,
          "i18n/ru_readme");
    if (manifest.package_count == 2) {
        check(wcscmp(manifest.packages[0].name, L"Base component") == 0,
              "i18n/ru_package_fallback");
    }
    got = GetEnvironmentVariableW(L"ProgramFiles", program_files,
                                  CFG_PATH_CAP);
    if (got > 0 && swprintf(expected, CFG_PATH_CAP, L"%ls\\Пакет",
                            program_files) > 0) {
        check(wcscmp(manifest.general.default_install_dir, expected) == 0,
              "i18n/ru_install_dir_rebuilt");
    } else {
        check(FALSE, "i18n/ru_install_dir_rebuilt");
    }

    cfg_manifest_localize(&manifest, CFG_LANG_EN);
    check(wcscmp(manifest.general.app_name, L"Base name") == 0,
          "i18n/en_app_name");
    check(wcscmp(manifest.wizard.readme_file, L"readme.txt") == 0,
          "i18n/en_readme_fallback");
    if (manifest.package_count == 2) {
        check(wcscmp(manifest.packages[0].name, L"Component") == 0,
              "i18n/en_package");
        check(wcscmp(manifest.packages[1].name, L"Untranslated") == 0,
              "i18n/en_package_fallback");
    }
    cfg_manifest_free(&manifest);

    check(write_text(L"i18n_fixed.ini", explicit_dir), "io/write i18n_fixed");
    check(load(L"i18n_fixed.ini", &manifest, error, 512), "i18n/fixed_loads");
    check(manifest.general.default_install_dir_derived == FALSE,
          "i18n/explicit_dir_not_derived");
    cfg_manifest_localize(&manifest, CFG_LANG_EN);
    check(wcscmp(manifest.general.app_name, L"English") == 0,
          "i18n/en_app_name_fixed");
    check(wcscmp(manifest.general.default_install_dir, L"C:\\Apps\\Fixed") == 0,
          "i18n/explicit_dir_kept");
    cfg_manifest_localize(&manifest, CFG_LANG_AUTO);
    check(wcscmp(manifest.general.app_name, L"Base") == 0,
          "i18n/auto_restores_base");
    check(wcscmp(manifest.wizard.readme_file, L"readme.txt") == 0,
          "i18n/auto_readme_base");
    cfg_manifest_localize(&manifest, CFG_LANG_RU);
    check(wcscmp(manifest.general.app_name, L"Base") == 0,
          "i18n/ru_without_translation");
    cfg_manifest_localize(&manifest, CFG_LANG_EN);
    check(wcscmp(manifest.general.app_name, L"English") == 0,
          "i18n/en_again");
    cfg_manifest_free(&manifest);
}

static void remove_sandbox(void)
{
    static const wchar_t *names[] = {
        L"empty.ini",   L"general.ini",  L"packages.ini", L"gaps.ini",
        L"cp1251.ini",  L"utf8bom.ini",  L"lf.ini",       L"utf16.ini",
        L"limits.ini",  L"long.ini",     L"i18n.ini",     L"i18n_fixed.ini"
    };
    wchar_t path[MAX_PATH];
    size_t i;

    for (i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (swprintf(path, MAX_PATH, L"%ls%ls", g_dir, names[i]) > 0) {
            (void)DeleteFileW(path);
        }
    }
    (void)RemoveDirectoryW(g_dir);
}

int main(void)
{
    wchar_t temp[MAX_PATH];

    if (GetTempPathW(MAX_PATH, temp) == 0) {
        printf("FAIL sandbox/get_temp_path\n");
        return 1;
    }
    if (swprintf(g_dir, MAX_PATH, L"%lsinstaller_cfg_selftest_%lu\\", temp,
                 (unsigned long)GetCurrentProcessId()) < 0) {
        printf("FAIL sandbox/path\n");
        return 1;
    }
    if (!CreateDirectoryW(g_dir, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        printf("FAIL sandbox/create\n");
        return 1;
    }

    test_defaults();
    test_general();
    test_packages();
    test_compaction();
    test_cp1251();
    test_boms();
    test_limits();
    test_missing();
    test_localization();
    remove_sandbox();

    printf("\n%d check(s) failed.\n", g_failures);
    return g_failures;
}
