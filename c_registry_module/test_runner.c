/*
 * test_runner.c - self-tests of the C11 registry engine (PROJECT_CONTEXT 9.8).
 *
 * Each test prints "PASS <name>" or "FAIL <name>: <why>"; the process exits
 * with the number of failures (0 = success).  Registry tests use
 * HKCU\Software\__win_reg_core_selftest__\<pid> and remove it on the normal
 * path and from a console control handler.
 *
 * Options:
 *   --elevation      also run the UAC test (shows a consent prompt)
 *   --keep           do not delete the sandbox keys at the end
 *   --verbose        echo the library log callback
 *   --exit-code N    exit immediately with code N (helper for the UAC test)
 */

#include "win_reg_core.h"

#include <windows.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>
#include <strsafe.h>

/* ------------------------------------------------------------------ */
/*  Harness                                                            */
/* ------------------------------------------------------------------ */

#define SANDBOX_PARENT L"Software\\__win_reg_core_selftest__"
#define VIEW_KEY L"Software\\__win_reg_core_view__"
#define TEST_ENV_VAR L"WRC_TEST_VAR"

static int g_passed;
static int g_failed;
static int g_skipped;
static BOOL g_keep_sandbox;
static BOOL g_verbose;
static BOOL g_run_elevation;
static BOOL g_test_ok;
static BOOL g_test_skipped;
static wchar_t g_failure[512];
static const wchar_t *g_skip_reason = L"";
static wchar_t g_sandbox_path[256];   /* relative to HKCU */
static wchar_t g_sandbox_dir[260];    /* %TEMP%\wrc_selftest_<pid> */
static BOOL g_sandbox_dir_ready;

/* Writes UTF-8 bytes to stdout; works for a console and for a redirect. */
static void print_text(const wchar_t *text)
{
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    int needed;
    char *utf8;
    DWORD written = 0;

    if (text == NULL) {
        return;
    }
    needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (needed <= 1) {
        return;
    }
    utf8 = (char *)malloc((size_t)needed);
    if (utf8 == NULL) {
        return;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, needed, NULL, NULL) >
        0) {
        (void)WriteFile(output, utf8, (DWORD)(needed - 1), &written, NULL);
    }
    free(utf8);
}

static void print_line(const wchar_t *prefix, const wchar_t *text,
                       const wchar_t *suffix)
{
    wchar_t buffer[1024];

    (void)StringCchPrintfW(buffer, ARRAYSIZE(buffer), L"%s%s%s",
                           prefix != NULL ? prefix : L"",
                           text != NULL ? text : L"",
                           suffix != NULL ? suffix : L"");
    print_text(buffer);
    print_text(L"\r\n");
}

static void report_failure(const wchar_t *message, int line)
{
    if (!g_test_ok) {
        return;                     /* keep the first failure */
    }
    g_test_ok = FALSE;
    (void)StringCchPrintfW(g_failure, ARRAYSIZE(g_failure), L"%s (line %d)",
                           message, line);
}

static void report_status_failure(const wchar_t *message,
                                  RegStatus actual, int line)
{
    wchar_t buffer[512];

    (void)StringCchPrintfW(buffer, ARRAYSIZE(buffer), L"%s (got %s)",
                           message, reg_status_name(actual));
    report_failure(buffer, line);
}

#define CHECK(condition, message) \
    do { \
        if (!(condition)) { \
            report_failure(message, __LINE__); \
            return; \
        } \
    } while (0)

#define CHECK_STATUS(expression, expected, message) \
    do { \
        RegStatus status_ = (expression); \
        if (status_ != (expected)) { \
            report_status_failure(message, status_, __LINE__); \
            return; \
        } \
    } while (0)

#define SKIP(reason) \
    do { \
        g_test_skipped = TRUE; \
        g_skip_reason = (reason); \
        return; \
    } while (0)

static void run_test(const wchar_t *name, void (*test)(void))
{
    g_test_ok = TRUE;
    g_test_skipped = FALSE;
    g_skip_reason = L"";
    g_failure[0] = L'\0';
    test();
    if (g_test_skipped) {
        wchar_t suffix[512];
        (void)StringCchPrintfW(suffix, ARRAYSIZE(suffix), L": %s",
                               g_skip_reason[0] != L'\0' ? g_skip_reason : L"");
        g_skipped += 1;
        print_line(L"SKIP ", name, suffix);
        return;
    }
    if (g_test_ok) {
        g_passed += 1;
        print_line(L"PASS ", name, NULL);
        return;
    }
    g_failed += 1;
    print_line(L"FAIL ", name, g_failure);
}

/* ------------------------------------------------------------------ */
/*  Registry and file helpers                                          */
/* ------------------------------------------------------------------ */

static BOOL key_exists(HKEY root, const wchar_t *path)
{
    HKEY key = NULL;
    LSTATUS status = RegOpenKeyExW(root, path, 0, KEY_READ, &key);

    if (key != NULL) {
        RegCloseKey(key);
    }
    return status == ERROR_SUCCESS;
}

static BOOL query_raw(HKEY root, const wchar_t *path, const wchar_t *name,
                      DWORD *type, unsigned char *data, DWORD capacity,
                      DWORD *size)
{
    HKEY key = NULL;
    LSTATUS status;
    DWORD local_size = capacity;

    if (type != NULL) {
        *type = 0;
    }
    if (size != NULL) {
        *size = 0;
    }
    status = RegOpenKeyExW(root, path, 0, KEY_QUERY_VALUE, &key);
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    status = RegQueryValueExW(key, name, NULL, type, data, &local_size);
    RegCloseKey(key);
    if (size != NULL) {
        *size = local_size;
    }
    return status == ERROR_SUCCESS;
}

static BOOL query_dword_is(HKEY root, const wchar_t *path,
                           const wchar_t *name, DWORD expected)
{
    DWORD type = 0;
    DWORD value = 0;
    DWORD size = 0;

    if (!query_raw(root, path, name, &type, (unsigned char *)&value,
                   (DWORD)sizeof(value), &size)) {
        return FALSE;
    }
    return type == REG_DWORD && size == 4 && value == expected;
}

static BOOL query_text_is(HKEY root, const wchar_t *path, const wchar_t *name,
                          const wchar_t *expected, DWORD expected_type)
{
    wchar_t buffer[2048];
    DWORD type = 0;
    DWORD size = 0;

    memset(buffer, 0, sizeof(buffer));
    if (!query_raw(root, path, name, &type, (unsigned char *)buffer,
                   (DWORD)(sizeof(buffer) - sizeof(wchar_t)), &size)) {
        return FALSE;
    }
    return type == expected_type && wcscmp(buffer, expected) == 0;
}

static void cleanup_sandbox(void)
{
    (void)RegDeleteTreeW(HKEY_CURRENT_USER, SANDBOX_PARENT);
    (void)RegDeleteTreeW(HKEY_CURRENT_USER, VIEW_KEY);
    if (g_sandbox_dir_ready) {
        wchar_t pattern[MAX_PATH];
        WIN32_FIND_DATAW data;
        HANDLE find;

        (void)StringCchPrintfW(pattern, ARRAYSIZE(pattern), L"%s\\*",
                               g_sandbox_dir);
        find = FindFirstFileW(pattern, &data);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                wchar_t file[MAX_PATH];
                (void)StringCchPrintfW(file, ARRAYSIZE(file), L"%s\\%s",
                                       g_sandbox_dir, data.cFileName);
                (void)DeleteFileW(file);
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
        (void)RemoveDirectoryW(g_sandbox_dir);
        g_sandbox_dir_ready = FALSE;
    }
}

static BOOL WINAPI control_handler(DWORD type)
{
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        if (!g_keep_sandbox) {
            cleanup_sandbox();
        }
        return FALSE;
    }
    return FALSE;
}

/* Builds "<sandbox>\<suffix>" in `buffer` ("" or NULL means the root). */
static void sandbox_path(const wchar_t *suffix, wchar_t *buffer,
                         size_t capacity)
{
    if (suffix == NULL || suffix[0] == L'\0') {
        (void)StringCchCopyW(buffer, capacity, g_sandbox_path);
        return;
    }
    (void)StringCchPrintfW(buffer, capacity, L"%s\\%s", g_sandbox_path, suffix);
}

static void sandbox_file(const wchar_t *name, wchar_t *buffer,
                         size_t capacity)
{
    (void)StringCchPrintfW(buffer, capacity, L"%s\\%s", g_sandbox_dir, name);
}

/* Applies wide .reg text; the leading NUL becomes the UTF-16LE BOM bytes. */
static RegStatus apply_wide(const wchar_t *text, BOOL admin_only,
                            const RegOptions *options, RegResult *result)
{
    return reg_apply_memory(text, wcslen(text) * sizeof(wchar_t), admin_only,
                            options, result);
}

static void make_fake_pe(unsigned char *buffer, size_t size)
{
    memset(buffer, 0x90, size);
    buffer[0] = 'M';
    buffer[1] = 'Z';
    buffer[0x3C] = 0x40;
    buffer[0x3D] = 0;
    buffer[0x3E] = 0;
    buffer[0x3F] = 0;
    memcpy(buffer + 0x40, "PE\0\0", 4);
}

static BOOL write_raw_file(const wchar_t *path, const void *data, size_t size)
{
    HANDLE file;
    DWORD written = 0;
    BOOL ok;

    file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ok = WriteFile(file, data, (DWORD)size, &written, NULL) && written == size;
    CloseHandle(file);
    return ok;
}

/* ------------------------------------------------------------------ */
/*  Decoding tests (section 9.8 "decode")                              */
/* ------------------------------------------------------------------ */

static void test_decode_utf8_bom(void)
{
    static const unsigned char data[] = { 0xEF, 0xBB, 0xBF, 'A', 'B' };
    RegResult result;
    wchar_t *text = NULL;

    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(data, sizeof(data), NULL, &text, &result),
                 REG_OK, L"UTF-8 with BOM must decode");
    CHECK(text != NULL && wcscmp(text, L"AB") == 0,
          L"the UTF-8 BOM must be removed");
    CHECK(result.status == REG_OK && result.line_number == 0,
          L"decoding must report REG_OK on line 0");
    reg_text_free(text);
}

static void test_decode_utf16le_bom(void)
{
    static const unsigned char data[] = { 0xFF, 0xFE, 'A', 0, 'B', 0 };
    RegResult result;
    wchar_t *text = NULL;

    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(data, sizeof(data), NULL, &text, &result),
                 REG_OK, L"UTF-16LE with BOM must decode");
    CHECK(text != NULL && wcscmp(text, L"AB") == 0, L"unexpected text");
    reg_text_free(text);
}

static void test_decode_utf16be_bom(void)
{
    static const unsigned char data[] = { 0xFE, 0xFF, 0, 'A', 0, 'B' };
    RegResult result;
    wchar_t *text = NULL;

    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(data, sizeof(data), NULL, &text, &result),
                 REG_OK, L"UTF-16BE with BOM must decode");
    CHECK(text != NULL && wcscmp(text, L"AB") == 0, L"unexpected text");
    reg_text_free(text);
}

static void test_decode_utf16le_no_bom(void)
{
    static const unsigned char data[] = { 'A', 0, 'B', 0, 'C', 0, 'D', 0 };
    RegResult result;
    wchar_t *text = NULL;

    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(data, sizeof(data), NULL, &text, &result),
                 REG_OK, L"BOM-less UTF-16LE must be detected");
    CHECK(text != NULL && wcscmp(text, L"ABCD") == 0, L"unexpected text");
    reg_text_free(text);
}

static void test_decode_odd_length(void)
{
    static const unsigned char data[] = { 'A', 'B', 'C' };
    RegResult result;
    wchar_t *text = NULL;

    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(data, sizeof(data), NULL, &text, &result),
                 REG_ERR_ENCODING, L"odd length must be rejected");
    CHECK(text == NULL, L"no text must be returned on failure");
    CHECK(result.line_number == 0, L"encoding errors are not line-based");
    CHECK(result.message[0] != L'\0', L"a message must explain the failure");
}

static void test_decode_cp1251_forced(void)
{
    static const unsigned char data[] = { 0xCF, 0xF0, 0xE8, 0xE2, 0xE5,
                                          0xF2 };
    static const wchar_t expected[] = { 0x041F, 0x0440, 0x0438, 0x0432,
                                        0x0435, 0x0442, 0 };
    RegOptions options;
    RegResult result;
    wchar_t *text = NULL;

    reg_options_init(&options);
    options.forced_encoding = 1251;
    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(data, sizeof(data), &options, &text, &result),
                 REG_OK, L"Windows-1251 must decode when forced");
    CHECK(text != NULL && wcscmp(text, expected) == 0,
          L"unexpected Windows-1251 text");
    reg_text_free(text);
}

static void test_decode_empty(void)
{
    RegResult result;
    wchar_t *text = NULL;

    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(NULL, 0, NULL, &text, &result), REG_OK,
                 L"an empty buffer must decode to empty text");
    CHECK(text != NULL && text[0] == L'\0', L"expected empty text");
    reg_text_free(text);
}

static void test_decode_invalid_utf8(void)
{
    static const unsigned char data[] = { 0xC3, 0x28 };
    RegResult result;
    wchar_t *text = NULL;

    reg_result_init(&result);
    CHECK_STATUS(reg_decode_bytes(data, sizeof(data), NULL, &text, &result),
                 REG_ERR_ENCODING, L"invalid UTF-8 must be rejected");
    CHECK(text == NULL, L"no text must be returned on failure");
}

/* ------------------------------------------------------------------ */
/*  Parse helpers                                                      */
/* ------------------------------------------------------------------ */

/*
 * Parses a UTF-8 document that carries a BOM, like a .reg file saved by an
 * editor: section 7.2 rejects BOM-less input of odd byte length, and these
 * literals are short ASCII strings.
 */
static BOOL parse_text_bom(const char *text, const RegOptions *options,
                           RegPlan **plan, RegResult *result)
{
    static const char bom[] = { (char)0xEF, (char)0xBB, (char)0xBF };
    size_t length = strlen(text);
    char *buffer = (char *)malloc(length + sizeof(bom));
    BOOL ok;

    *plan = NULL;
    reg_result_init(result);
    if (buffer == NULL) {
        return FALSE;
    }
    memcpy(buffer, bom, sizeof(bom));
    memcpy(buffer + sizeof(bom), text, length);
    ok = reg_plan_parse(buffer, length + sizeof(bom), options, plan, result) ==
         REG_OK;
    free(buffer);
    return ok;
}

static BOOL parse_ok_counts(const char *text, const RegOptions *options,
                            unsigned int expected_ops,
                            unsigned char expected_mode,
                            BOOL expected_admin)
{
    RegResult result;
    RegPlan *plan = NULL;
    BOOL ok = TRUE;

    if (!parse_text_bom(text, options, &plan, &result) || plan == NULL) {
        if (plan != NULL) {
            reg_plan_free(plan);
        }
        return FALSE;
    }
    if (reg_plan_operation_count(plan) != expected_ops) {
        ok = FALSE;
    }
    if (reg_plan_mode(plan) != expected_mode) {
        ok = FALSE;
    }
    if (reg_plan_needs_admin(plan) != expected_admin) {
        ok = FALSE;
    }
    reg_plan_free(plan);
    return ok;
}

static BOOL parse_fails(const char *text, const RegOptions *options,
                        RegStatus expected, unsigned int expected_line)
{
    RegResult result;
    RegPlan *plan = NULL;

    (void)parse_text_bom(text, options, &plan, &result);
    if (plan != NULL) {
        reg_plan_free(plan);
    }
    if (result.status != expected) {
        return FALSE;
    }
    return expected_line == 0 || result.line_number == expected_line;
}

static BOOL parse_warnings(const char *text, const RegOptions *options,
                           unsigned int expected)
{
    RegResult result;
    RegPlan *plan = NULL;

    if (!parse_text_bom(text, options, &plan, &result)) {
        if (plan != NULL) {
            reg_plan_free(plan);
        }
        return FALSE;
    }
    if (plan != NULL) {
        reg_plan_free(plan);
    }
    return result.diagnostics == expected;
}

/* ------------------------------------------------------------------ */
/*  Parsing tests (section 9.8 "parse")                                */
/* ------------------------------------------------------------------ */

static void test_parse_header_and_comment(void)
{
    static const char text[] =
        "Windows Registry Editor Version 5.00\r\n"
        "; a comment that is ignored\r\n"
        "\r\n"
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=\"1\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 2, 0x02, FALSE),
          L"header, comment and one value must yield 2 operations, mode 2");
}

static void test_parse_value_types(void)
{
    static const char text[] =
        "Windows Registry Editor Version 5.00\r\n"
        "\r\n"
        "[HKCU\\Software\\A]\r\n"
        "\"sz\"=\"text\"\r\n"
        "@=\"default\"\r\n"
        "\"dw\"=dword:0000002a\r\n"
        "\"bin\"=hex:01,02,03\r\n"
        "\"none\"=hex(0):\r\n"
        "\"s1\"=hex(1):41,00,42,00\r\n"
        "\"s2\"=hex(2):25,00,54,00,45,00,4d,00,50,00,25,00\r\n"
        "\"b3\"=hex(3):de,ad\r\n"
        "\"dw4\"=hex(4):2a,00,00,00\r\n"
        "\"m7\"=hex(7):61,00,00,00,62,00,00,00,00,00\r\n"
        "\"q8\"=hex(b):01,00,00,00,00,00,00,00\r\n";

    CHECK(parse_ok_counts(text, NULL, 12, 0x02, FALSE),
          L"every supported value type must parse into 12 operations");
}

static void test_parse_hex5_rejected(void)
{
    static const char text[] =
        "Windows Registry Editor Version 5.00\r\n"
        "\r\n"
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex(5):01\r\n";

    CHECK(parse_fails(text, NULL, REG_ERR_VALUE_TYPE, 4),
          L"hex(5) must be rejected with REG_ERR_VALUE_TYPE on line 4");
}

static void test_parse_dword_bounds(void)
{
    static const char good[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=dword:ffffffff\r\n";
    static const char too_large[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=dword:100000000\r\n";
    static const char empty[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=dword:\r\n";

    CHECK(parse_ok_counts(good, NULL, 2, 0x02, FALSE),
          L"dword:ffffffff must be accepted");
    CHECK(parse_fails(too_large, NULL, REG_ERR_VALUE_DATA, 2),
          L"dword:100000000 must be rejected");
    CHECK(parse_fails(empty, NULL, REG_ERR_PARSE, 2),
          L"an empty dword must be rejected");
}

static void test_parse_comment_continuation(void)
{
    static const char text[] =
        "; a comment ending with a backslash \\\r\n"
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=\"y\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 2, 0x02, FALSE),
          L"a comment never continues onto the next line");
}

static void test_parse_delete_section(void)
{
    static const char text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=\"1\"\r\n"
        "[-HKCU\\Software\\A]\r\n";
    static const char value_after[] =
        "[-HKCU\\Software\\A]\r\n"
        "\"x\"=\"1\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 3, 0x02, FALSE),
          L"[-KEY] must emit a delete operation");
    CHECK(parse_fails(value_after, NULL, REG_ERR_PARSE, 2),
          L"a value line after [-KEY] must be rejected");
}

static void test_parse_empty_path(void)
{
    static const char text[] = "[HKLM]\r\n";

    CHECK(parse_fails(text, NULL, REG_ERR_PARSE, 1),
          L"[HKLM] must be rejected as an empty key path");
}

static void test_parse_unknown_root(void)
{
    static const char text[] = "[HKEY_CURRENT_MACHINE\\X]\r\n";
    static const char suffix[] = "[HKEY_CURRENT_USERX\\Y]\r\n";
    static const char dynamic[] = "[HKEY_DYN_DATA\\X]\r\n";

    CHECK(parse_fails(text, NULL, REG_ERR_ROOT, 1),
          L"an unknown root must be rejected");
    CHECK(parse_fails(suffix, NULL, REG_ERR_ROOT, 1),
          L"HKEY_CURRENT_USERX must not be split into a root and a path");
    CHECK(parse_fails(dynamic, NULL, REG_ERR_ROOT, 1),
          L"HKEY_DYN_DATA must be rejected");
}

static void test_parse_value_outside_section(void)
{
    static const char text[] = "\"a\"=\"b\"\r\n";

    CHECK(parse_fails(text, NULL, REG_ERR_PARSE, 1),
          L"a value line before any section must be rejected");
}

static void test_parse_unterminated_section(void)
{
    static const char text[] = "[HKCU\\X\r\n";

    CHECK(parse_fails(text, NULL, REG_ERR_PARSE, 1),
          L"an unterminated section header must be rejected");
}

static void test_parse_hex_continuation(void)
{
    static const char text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex:01,02,\\\r\n"
        "    03,04\r\n";

    CHECK(parse_ok_counts(text, NULL, 2, 0x02, FALSE),
          L"a hex payload must be joined across continuations");
}

static void test_parse_trailing_comma(void)
{
    static const char text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex:01,\r\n";

    CHECK(parse_fails(text, NULL, REG_ERR_VALUE_DATA, 2),
          L"a trailing comma must be rejected");
}

static void test_parse_hex_payload_shapes(void)
{
    static const char odd_text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex(1):41\r\n";
    static const char short_dword[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex(4):01,02\r\n";
    static const char short_qword[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex(b):01,02,03,04\r\n";
    static const char two_digit[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex:0x0A\r\n";
    static const char one_digit[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex:1\r\n";
    static const char space_inside[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=hex:0 A\r\n";

    CHECK(parse_fails(odd_text, NULL, REG_ERR_VALUE_DATA, 2),
          L"hex(1) with an odd byte count must be rejected");
    CHECK(parse_fails(short_dword, NULL, REG_ERR_VALUE_DATA, 2),
          L"hex(4) must have exactly four bytes");
    CHECK(parse_fails(short_qword, NULL, REG_ERR_VALUE_DATA, 2),
          L"hex(b) must have exactly eight bytes");
    CHECK(parse_fails(two_digit, NULL, REG_ERR_VALUE_DATA, 2),
          L"0x0A is not a valid hex token");
    CHECK(parse_fails(one_digit, NULL, REG_ERR_VALUE_DATA, 2),
          L"a one-digit hex token must be rejected");
    CHECK(parse_fails(space_inside, NULL, REG_ERR_VALUE_DATA, 2),
          L"whitespace inside a byte token must be rejected");
}

static void test_parse_name_and_data_errors(void)
{
    static const char unquoted_name[] =
        "[HKCU\\Software\\A]\r\n"
        "name=\"x\"\r\n";
    static const char missing_data[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=\r\n";
    static const char bad_escape[] =
        "[HKCU\\Software\\A]\r\n"
        "\"a\\qb\"=\"c\"\r\n";
    static const char unterminated[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=\"abc\r\n";
    static const char backslash_name[] =
        "[HKCU\\Software\\A]\r\n"
        "\"a\\\\b\"=\"c\"\r\n";
    static const char no_assignment[] =
        "[HKCU\\Software\\A]\r\n"
        "\"lonely\"\r\n";

    CHECK(parse_fails(unquoted_name, NULL, REG_ERR_PARSE, 2),
          L"an unquoted value name must be rejected");
    CHECK(parse_fails(missing_data, NULL, REG_ERR_PARSE, 2),
          L"a missing value payload must be rejected");
    CHECK(parse_fails(bad_escape, NULL, REG_ERR_PARSE, 2),
          L"an undefined escape sequence must be rejected");
    CHECK(parse_fails(unterminated, NULL, REG_ERR_PARSE, 2),
          L"an unterminated quoted string must be rejected");
    CHECK(parse_fails(backslash_name, NULL, REG_ERR_PARSE, 2),
          L"a backslash in a value name must be rejected");
    CHECK(parse_fails(no_assignment, NULL, REG_ERR_PARSE, 2),
          L"a line without '=' must be rejected");
}

/* Echoes the library log callback when --verbose is given. */
static void __cdecl verbose_log(RegLogLevel level, const wchar_t *message,
                                void *user)
{
    wchar_t line[640];

    (void)user;
    (void)StringCchPrintfW(line, ARRAYSIZE(line), L"    [%d] %s", (int)level,
                           message != NULL ? message : L"");
    print_line(line, NULL, NULL);
}

/* Formats wide .reg text (starting with a BOM) and applies it. */
static RegStatus apply_format(const RegOptions *options, RegResult *result,
                              const wchar_t *format, ...)
{
    wchar_t text[4096];
    va_list arguments;
    HRESULT result_code;
    RegOptions local;
    const RegOptions *effective = options;

    if (g_verbose) {
        if (options != NULL) {
            local = *options;
        } else {
            reg_options_init(&local);
        }
        local.log_fn = verbose_log;
        local.log_user = NULL;
        effective = &local;
    }
    va_start(arguments, format);
    result_code = StringCchVPrintfW(text, ARRAYSIZE(text), format, arguments);
    va_end(arguments);
    if (FAILED(result_code)) {
        return REG_ERR_ARGUMENT;
    }
    return apply_wide(text, FALSE, effective, result);
}

static void test_parse_lenient_unquoted(void)
{
    static const char text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=C:\\\\Tools\\\\app.exe\r\n";
    RegOptions options;

    reg_options_init(&options);
    options.lenient = TRUE;
    CHECK(parse_ok_counts(text, &options, 2, 0x02, FALSE),
          L"lenient mode must turn unquoted data into REG_SZ");
    CHECK(parse_warnings(text, &options, 1),
          L"lenient mode must report exactly one warning");
    CHECK(parse_fails(text, NULL, REG_ERR_PARSE, 2),
          L"strict mode must reject the same line");
}

static void test_parse_escapes(void)
{
    static const char text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"a\\\"b\"=\"c\\\\d\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 2, 0x02, FALSE),
          L"escaped quotes and backslashes must be accepted");
}

static void test_parse_duplicate_value(void)
{
    static const char text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=\"1\"\r\n"
        "\"x\"=\"2\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 3, 0x02, FALSE),
          L"a duplicate assignment must produce two operations");
}

static void test_parse_header_after_section(void)
{
    static const char text[] =
        "[HKCU\\Software\\A]\r\n"
        "\"x\"=\"1\"\r\n"
        "Windows Registry Editor Version 5.00\r\n";

    CHECK(parse_ok_counts(text, NULL, 2, 0x02, FALSE),
          L"a late header must not add operations");
    CHECK(parse_warnings(text, NULL, 1),
          L"a header after the first section must produce one warning");
}

/* ------------------------------------------------------------------ */
/*  Plan tests (section 9.8 "plan")                                    */
/* ------------------------------------------------------------------ */

static void test_plan_reuse(void)
{
    RegResult result;
    RegPlan *plan = NULL;
    RegStatus status;
    wchar_t key[256];
    wchar_t text[512];

    sandbox_path(L"reuse", key, ARRAYSIZE(key));
    (void)StringCchPrintfW(text, ARRAYSIZE(text),
                           L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                           L"\"a\"=\"1\"\r\n",
                           key);
    reg_result_init(&result);
    status = reg_plan_parse(text, wcslen(text) * sizeof(wchar_t), NULL, &plan,
                            &result);
    CHECK_STATUS(status, REG_OK, L"the plan must parse");
    CHECK(plan != NULL, L"the plan must not be NULL");
    CHECK(reg_plan_operation_count(plan) == 2, L"one key and one value");

    reg_result_init(&result);
    status = reg_plan_apply(plan, FALSE, NULL, &result);
    CHECK_STATUS(status, REG_OK, L"the first plan apply must succeed");
    CHECK(result.keys_created == 1, L"one key must be created");
    CHECK(result.values_written == 1, L"one value must be written");

    reg_result_init(&result);
    status = reg_plan_apply(plan, FALSE, NULL, &result);
    CHECK_STATUS(status, REG_OK, L"re-applying a plan must succeed");
    CHECK(result.keys_created == 1, L"counters must be reset per apply");
    CHECK(result.values_written == 1, L"the value count must be reset too");
    reg_plan_free(plan);

    (void)RegDeleteTreeW(HKEY_CURRENT_USER, key);
}

static void test_plan_parts(void)
{
    wchar_t text[1024];
    RegResult result;
    RegPlan *plan = NULL;
    RegStatus status;
    wchar_t user_path[256];
    wchar_t admin_path[256];

    sandbox_path(L"cu", user_path, ARRAYSIZE(user_path));
    sandbox_path(L"lm", admin_path, ARRAYSIZE(admin_path));
    (void)StringCchPrintfW(text, ARRAYSIZE(text),
                           L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                           L"\"a\"=\"1\"\r\n"
                           L"[HKEY_LOCAL_MACHINE\\SOFTWARE\\%s]\r\n"
                           L"\"b\"=\"2\"\r\n",
                           user_path, admin_path);
    reg_result_init(&result);
    status = reg_plan_parse(text, wcslen(text) * sizeof(wchar_t), NULL, &plan,
                            &result);
    CHECK_STATUS(status, REG_OK, L"the mixed plan must parse");
    CHECK(reg_plan_mode(plan) == 0x03, L"a mixed plan must report mode 3");
    CHECK(reg_plan_needs_admin(plan) == TRUE, L"the plan needs admin");

    reg_result_init(&result);
    status = reg_plan_apply_part(plan, REG_PART_USER, NULL, &result);
    CHECK_STATUS(status, REG_OK, L"the user part must apply without elevation");
    CHECK(result.ops_skipped == 2, L"the two admin operations must be skipped");
    CHECK(key_exists(HKEY_CURRENT_USER, user_path), L"the user key must exist");
    (void)RegDeleteTreeW(HKEY_CURRENT_USER, user_path);
    reg_plan_free(plan);
}

/* ------------------------------------------------------------------ */
/*  Apply helpers and tests (section 9.8 "apply")                      */
/* ------------------------------------------------------------------ */

static BOOL value_exists(HKEY root, const wchar_t *path, const wchar_t *name)
{
    HKEY key = NULL;
    LSTATUS status;
    DWORD type = 0;
    DWORD size = 0;

    status = RegOpenKeyExW(root, path, 0, KEY_QUERY_VALUE, &key);
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    status = RegQueryValueExW(key, name, NULL, &type, NULL, &size);
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

static void test_apply_create_and_set(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"create", key, ARRAYSIZE(key));
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"Name\"=\"VKRadeon\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"applying a simple patch must succeed");
    CHECK(result.keys_created == 1, L"one key must be created");
    CHECK(result.values_written == 1, L"one value must be written");
    CHECK(key_exists(HKEY_CURRENT_USER, key), L"the key must exist");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"Name", L"VKRadeon",
                        REG_SZ),
          L"the REG_SZ value must be readable");
}

static void test_apply_overwrite(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"overwrite", key, ARRAYSIZE(key));
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"x\"=\"first\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"the first write must succeed");
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"x\"=\"second\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"the second write must succeed");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"x", L"second", REG_SZ),
          L"the last assignment must win");
}

static void test_apply_delete_value(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"delvalue", key, ARRAYSIZE(key));
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"x\"=\"1\"\r\n"
                          L"\"y\"=\"2\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"the setup write must succeed");
    CHECK(value_exists(HKEY_CURRENT_USER, key, L"x"), L"x must exist");

    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"x\"=-\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"deleting an existing value must succeed");
    CHECK(result.values_deleted == 1, L"one value must be counted as deleted");
    CHECK(!value_exists(HKEY_CURRENT_USER, key, L"x"),
          L"the deleted value must be gone");
    CHECK(value_exists(HKEY_CURRENT_USER, key, L"y"),
          L"other values must be untouched");

    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"x\"=-\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"deleting a missing value must succeed");
    CHECK(result.values_deleted == 0, L"nothing may be counted");
}

static void test_apply_delete_key_recursive(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];
    wchar_t nested[256];

    sandbox_path(L"tree", key, ARRAYSIZE(key));
    (void)StringCchPrintfW(nested, ARRAYSIZE(nested), L"%s\\a\\b", key);
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"deep\"=\"1\"\r\n",
                          nested);
    CHECK_STATUS(status, REG_OK, L"creating a nested chain must succeed");
    CHECK(key_exists(HKEY_CURRENT_USER, nested), L"the nested key must exist");

    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[-HKEY_CURRENT_USER\\%s]\r\n", key);
    CHECK_STATUS(status, REG_OK, L"recursive deletion must succeed");
    CHECK(result.keys_deleted == 1, L"one key must be counted as deleted");
    CHECK(!key_exists(HKEY_CURRENT_USER, key),
          L"the whole subtree must be gone");

    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[-HKEY_CURRENT_USER\\%s]\r\n", key);
    CHECK_STATUS(status, REG_OK, L"deleting a missing key must succeed");
    CHECK(result.keys_deleted == 0, L"nothing may be counted");
}

static void test_apply_value_types(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];
    unsigned char raw[64];
    DWORD type = 0;
    DWORD size = 0;

    sandbox_path(L"types", key, ARRAYSIZE(key));
    reg_result_init(&result);
    status = apply_format(
        NULL, &result,
        L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
        L"@=\"default\"\r\n"
        L"\"dw\"=dword:0000002a\r\n"
        L"\"bin\"=hex:01,02,03\r\n"
        L"\"none\"=hex(0):\r\n"
        L"\"s1\"=hex(1):41,00,42,00\r\n"
        L"\"s2\"=hex(2):41,00,42,00\r\n"
        L"\"m7\"=hex(7):61,00,00,00,62,00,00,00,00,00\r\n"
        L"\"q8\"=hex(b):01,00,00,00,00,00,00,00\r\n",
        key);
    CHECK_STATUS(status, REG_OK, L"the type matrix must apply");
    CHECK(result.values_written == 8, L"eight values must be written");

    CHECK(query_dword_is(HKEY_CURRENT_USER, key, L"dw", 0x2a),
          L"REG_DWORD must round-trip");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, NULL, L"default", REG_SZ),
          L"the default value must be written");

    memset(raw, 0, sizeof(raw));
    CHECK(query_raw(HKEY_CURRENT_USER, key, L"bin", &type, raw, sizeof(raw),
                    &size),
          L"the REG_BINARY value must be readable");
    CHECK(type == REG_BINARY && size == 3 && raw[0] == 0x01 && raw[1] == 0x02 &&
              raw[2] == 0x03,
          L"REG_BINARY must keep the raw bytes");

    memset(raw, 0, sizeof(raw));
    CHECK(query_raw(HKEY_CURRENT_USER, key, L"none", &type, raw, sizeof(raw),
                    &size),
          L"the REG_NONE value must be readable");
    CHECK(type == REG_NONE && size == 0, L"hex(0) must store REG_NONE");

    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"s1", L"AB", REG_SZ),
          L"hex(1) must store REG_SZ text");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"s2", L"AB", REG_EXPAND_SZ),
          L"hex(2) must store REG_EXPAND_SZ text");

    memset(raw, 0, sizeof(raw));
    CHECK(query_raw(HKEY_CURRENT_USER, key, L"m7", &type, raw, sizeof(raw),
                    &size),
          L"the REG_MULTI_SZ value must be readable");
    CHECK(type == REG_MULTI_SZ && size == 10,
          L"two items must be stored as a,0,b,0,0 (10 bytes)");
    CHECK(raw[0] == 'a' && raw[2] == 0 && raw[4] == 'b' && raw[6] == 0 &&
              raw[8] == 0 && raw[9] == 0,
          L"REG_MULTI_SZ must be double-NUL terminated");

    memset(raw, 0, sizeof(raw));
    CHECK(query_raw(HKEY_CURRENT_USER, key, L"q8", &type, raw, sizeof(raw),
                    &size),
          L"the REG_QWORD value must be readable");
    CHECK(type == REG_QWORD && size == 8 && raw[0] == 1 && raw[1] == 0,
          L"REG_QWORD must round-trip");
}

static void test_apply_escapes(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"escapes", key, ARRAYSIZE(key));
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"a\\\"b\"=\"c\\\\d\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"escaped names and data must apply");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"a\"b", L"c\\d", REG_SZ),
          L"\\\" must decode to a quote and \\\\ to a backslash");
}

static void test_apply_expansion(void)
{
    RegResult result;
    RegOptions options;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"expand", key, ARRAYSIZE(key));
    reg_options_init(&options);
    options.base_dir = L"C:\\Base";
    reg_result_init(&result);
    status = apply_format(&options, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"sz\"=\"%%WRC_TEST_VAR%%|<reg2exepath>|%%CD%%\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"the expansion patch must apply");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"sz",
                        L"expanded|C:\\Base|C:\\Base", REG_SZ),
          L"%VAR%, <reg2exepath> and %CD% must be expanded");
}

static void test_apply_expand_sz_literal(void)
{
    RegResult result;
    RegOptions options;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"expandliteral", key, ARRAYSIZE(key));
    reg_options_init(&options);
    options.base_dir = L"C:\\Base";
    reg_result_init(&result);
    status = apply_format(&options, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"s2\"=hex(2):25,00,57,00,52,00,43,00,5f,00,54,"
                          L"00,45,00,53,00,54,00,5f,00,56,00,41,00,52,00,25,"
                          L"00,7c,00,3c,00,72,00,65,00,67,00,32,00,65,00,78,"
                          L"00,65,00,70,00,61,00,74,00,68,00,3e,00\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"the REG_EXPAND_SZ patch must apply");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"s2",
                        L"%WRC_TEST_VAR%|C:\\Base", REG_EXPAND_SZ),
          L"REG_EXPAND_SZ must stay literal except for %CD%/markers");
}

static void test_apply_no_expand_env(void)
{
    RegResult result;
    RegOptions options;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"noexpand", key, ARRAYSIZE(key));
    reg_options_init(&options);
    options.base_dir = L"C:\\Base";
    options.expand_env = FALSE;
    reg_result_init(&result);
    status = apply_format(&options, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"sz\"=\"%%WRC_TEST_VAR%%|<reg2exepath>\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"the patch must apply with expand_env off");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"sz",
                        L"%WRC_TEST_VAR%|C:\\Base", REG_SZ),
          L"without expand_env only %CD% and the markers resolve");
}

static void test_apply_dry_run(void)
{
    RegResult result;
    RegOptions options;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"dryrun", key, ARRAYSIZE(key));
    reg_options_init(&options);
    options.dry_run = TRUE;
    reg_result_init(&result);
    status = apply_format(&options, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"x\"=\"1\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"a dry run must succeed");
    CHECK(result.keys_created == 1, L"the dry run must count the key");
    CHECK(result.values_written == 1, L"the dry run must count the value");
    CHECK(!key_exists(HKEY_CURRENT_USER, key),
          L"a dry run must not touch the registry");
}

static void test_apply_access_denied(void)
{
    RegResult result;
    RegStatus status;

    if (reg_is_admin()) {
        SKIP(L"the process is already elevated");
    }
    reg_result_init(&result);
    status = apply_wide(
        L"\xFEFF[HKEY_LOCAL_MACHINE\\SOFTWARE\\__win_reg_core_selftest__"
        L"\\denied]\r\n"
        L"\"x\"=\"1\"\r\n",
        FALSE, NULL, &result);
    CHECK(status == REG_ERR_ACCESS,
          L"writing to HKLM without elevation must report REG_ERR_ACCESS");
    CHECK(result.status == REG_ERR_ACCESS, L"result->status must match");
    CHECK(result.win32_error == (DWORD)ERROR_ACCESS_DENIED,
          L"win32_error must be ERROR_ACCESS_DENIED");
    CHECK(result.line_number == 1, L"the failing operation line must be set");
    CHECK(result.message[0] != L'\0', L"a message must explain the failure");
}

static void test_apply_hex_continuation(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];
    unsigned char raw[16];
    DWORD type = 0;
    DWORD size = 0;

    sandbox_path(L"continued", key, ARRAYSIZE(key));
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"\"bin\"=hex:01,02,\\\r\n"
                          L"    03,04\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"a continued hex payload must apply");
    memset(raw, 0, sizeof(raw));
    CHECK(query_raw(HKEY_CURRENT_USER, key, L"bin", &type, raw, sizeof(raw),
                    &size),
          L"the joined value must be readable");
    CHECK(type == REG_BINARY && size == 4 && raw[3] == 0x04,
          L"all four joined bytes must be stored");
}

static void test_apply_delete_default_value(void)
{
    RegResult result;
    RegStatus status;
    wchar_t key[256];

    sandbox_path(L"deldefault", key, ARRAYSIZE(key));
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"@=\"x\"\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"the default value must be written");
    CHECK(value_exists(HKEY_CURRENT_USER, key, NULL),
          L"the default value must exist");
    reg_result_init(&result);
    status = apply_format(NULL, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                          L"@=-\r\n",
                          key);
    CHECK_STATUS(status, REG_OK, L"deleting the default value must succeed");
    CHECK(!value_exists(HKEY_CURRENT_USER, key, NULL),
          L"the default value must be gone");
}

/* ------------------------------------------------------------------ */
/*  WOW64 view tests                                                   */
/* ------------------------------------------------------------------ */

static BOOL query_view_text(const wchar_t *path, const wchar_t *name,
                            REGSAM view, wchar_t *buffer, size_t capacity)
{
    HKEY key = NULL;
    LSTATUS status;
    DWORD type = 0;
    DWORD size = (DWORD)(capacity * sizeof(wchar_t));

    buffer[0] = L'\0';
    status = RegOpenKeyExW(HKEY_CURRENT_USER, path, 0,
                           KEY_QUERY_VALUE | view, &key);
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    status = RegQueryValueExW(key, name, NULL, &type, (unsigned char *)buffer,
                              &size);
    RegCloseKey(key);
    return status == ERROR_SUCCESS && type == REG_SZ;
}

static void test_view_wow64(void)
{
    RegOptions options;
    RegResult result;
    RegStatus status;
    wchar_t text32[256];
    wchar_t text64[256];

    /*
     * HKCU\Software is shared between the 32- and 64-bit views on current
     * Windows, so the only portable assertion is that a value written with a
     * view flag is readable through the same view.  When the platform does
     * redirect the key (HKLM\SOFTWARE, or a future HKCU layout) the two views
     * additionally keep different data, which is reported by --verbose.
     */
    reg_options_init(&options);
    options.wow64_view = KEY_WOW64_32KEY;
    reg_result_init(&result);
    status = apply_format(&options, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\" VIEW_KEY "]\r\n"
                          L"\"view\"=\"from-32\"\r\n");
    if (status != REG_OK) {
        SKIP(L"the 32-bit registry view is not available");
    }
    CHECK(query_view_text(VIEW_KEY, L"view", KEY_WOW64_32KEY, text32,
                          ARRAYSIZE(text32)),
          L"the value written through the 32-bit view must be readable");
    CHECK(wcscmp(text32, L"from-32") == 0,
          L"the 32-bit view must return the value it was given");

    options.wow64_view = KEY_WOW64_64KEY;
    reg_result_init(&result);
    status = apply_format(&options, &result,
                          L"\xFEFF[HKEY_CURRENT_USER\\" VIEW_KEY "]\r\n"
                          L"\"view\"=\"from-64\"\r\n");
    if (status != REG_OK) {
        SKIP(L"the 64-bit registry view is not available");
    }
    CHECK(query_view_text(VIEW_KEY, L"view", KEY_WOW64_64KEY, text64,
                          ARRAYSIZE(text64)),
          L"the value written through the 64-bit view must be readable");
    CHECK(wcscmp(text64, L"from-64") == 0,
          L"the 64-bit view must return the value it was given");
}

/* ------------------------------------------------------------------ */
/*  Overlay tests                                                      */
/* ------------------------------------------------------------------ */

/* Builds payload + declared size + mode + marker by hand. */
static size_t build_overlay_blob(unsigned char *buffer, size_t capacity,
                                 const char *payload,
                                 unsigned long long declared,
                                 unsigned char mode)
{
    size_t payload_len = strlen(payload);
    size_t total = payload_len + 17;
    size_t index;

    if (total > capacity) {
        return 0;
    }
    memcpy(buffer, payload, payload_len);
    for (index = 0; index < 8; ++index) {
        buffer[payload_len + index] =
            (unsigned char)((declared >> (8 * index)) & 0xFF);
    }
    buffer[payload_len + 8] = mode;
    memcpy(buffer + payload_len + 9, "PYREGEND", 8);
    return total;
}

static void test_overlay_roundtrip(void)
{
    unsigned char template_data[0x100];
    static const char payload[] = "[HKCU\\Software\\A]\r\n\"x\"=\"1\"\r\n";
    wchar_t template_path[260];
    wchar_t output_path[260];
    wchar_t temp_path[300];
    unsigned char *read_data = NULL;
    size_t read_size = 0;
    unsigned char mode = 0;
    RegResult result;
    RegStatus status;

    sandbox_file(L"template.exe", template_path, ARRAYSIZE(template_path));
    sandbox_file(L"patched.exe", output_path, ARRAYSIZE(output_path));
    make_fake_pe(template_data, sizeof(template_data));
    CHECK(write_raw_file(template_path, template_data, sizeof(template_data)),
          L"the template file must be written");
    CHECK(!reg_overlay_has(template_path),
          L"a fresh template must not report an overlay");

    reg_result_init(&result);
    status = reg_overlay_write(template_path, payload, sizeof(payload) - 1,
                               0x02, output_path, FALSE, &result);
    CHECK_STATUS(status, REG_OK, L"writing the overlay must succeed");
    CHECK(reg_overlay_has(output_path), L"the marker must be present");

    reg_result_init(&result);
    status = reg_overlay_read(output_path, &read_data, &read_size, &mode,
                              &result);
    CHECK_STATUS(status, REG_OK, L"reading the overlay must succeed");
    CHECK(read_size == sizeof(payload) - 1, L"the payload size must match");
    CHECK(memcmp(read_data, payload, read_size) == 0,
          L"the payload bytes must match");
    CHECK(mode == 0x02, L"the mode byte must match");
    reg_overlay_free(read_data);

    (void)StringCchPrintfW(temp_path, ARRAYSIZE(temp_path), L"%s.tmp-%lu",
                           output_path,
                           (unsigned long)GetCurrentProcessId());
    CHECK(GetFileAttributesW(temp_path) == INVALID_FILE_ATTRIBUTES,
          L"the atomic writer must not leave a .tmp file behind");
}

static void test_overlay_missing_marker(void)
{
    unsigned char template_data[0x100];
    wchar_t plain_path[260];
    unsigned char *read_data = NULL;
    size_t read_size = 0;
    unsigned char mode = 0;
    RegResult result;

    sandbox_file(L"plain.exe", plain_path, ARRAYSIZE(plain_path));
    make_fake_pe(template_data, sizeof(template_data));
    CHECK(write_raw_file(plain_path, template_data, sizeof(template_data)),
          L"the plain file must be written");
    reg_result_init(&result);
    CHECK(reg_overlay_read(plain_path, &read_data, &read_size, &mode, &result) ==
              REG_ERR_OVERLAY,
          L"a file without a marker must report REG_ERR_OVERLAY");
    CHECK(result.win32_error == ERROR_SUCCESS,
          L"a missing marker is not a Win32 failure");
    CHECK(read_data == NULL, L"no payload may be returned");
}

static void test_overlay_truncated(void)
{
    unsigned char blob[128];
    wchar_t path[260];
    unsigned char *read_data = NULL;
    size_t read_size = 0;
    unsigned char mode = 0;
    RegResult result;
    size_t total = build_overlay_blob(blob, sizeof(blob), "abc", 64, 0x01);

    CHECK(total > 0, L"the test blob must be built");
    sandbox_file(L"truncated.exe", path, ARRAYSIZE(path));
    CHECK(write_raw_file(path, blob, total), L"the file must be written");
    reg_result_init(&result);
    CHECK(reg_overlay_read(path, &read_data, &read_size, &mode, &result) ==
              REG_ERR_OVERLAY,
          L"a truncated overlay must be rejected");
    CHECK(read_data == NULL, L"no payload may be returned");
}

static void test_overlay_bad_mode(void)
{
    unsigned char blob[128];
    wchar_t path[260];
    unsigned char *read_data = NULL;
    size_t read_size = 0;
    unsigned char mode = 0;
    RegResult result;
    size_t total;

    sandbox_file(L"badmode.exe", path, ARRAYSIZE(path));
    total = build_overlay_blob(blob, sizeof(blob), "abc", 3, 0x00);
    CHECK(total > 0, L"the test blob must be built");
    CHECK(write_raw_file(path, blob, total), L"the file must be written");
    reg_result_init(&result);
    CHECK(reg_overlay_read(path, &read_data, &read_size, &mode, &result) ==
              REG_ERR_OVERLAY,
          L"mode 0 must be rejected");
    CHECK(result.message[0] != L'\0', L"the message must explain the mode");

    total = build_overlay_blob(blob, sizeof(blob), "abc", 3, 0x04);
    CHECK(total > 0, L"the second test blob must be built");
    CHECK(write_raw_file(path, blob, total), L"the file must be rewritten");
    reg_result_init(&result);
    CHECK(reg_overlay_read(path, &read_data, &read_size, &mode, &result) ==
              REG_ERR_OVERLAY,
          L"mode 4 must be rejected");
}

static void test_overlay_second_rejected(void)
{
    unsigned char file[0x100 + 64];
    wchar_t patched_path[260];
    wchar_t output_path[260];
    RegResult result;
    size_t tail;

    sandbox_file(L"already.exe", patched_path, ARRAYSIZE(patched_path));
    sandbox_file(L"second.exe", output_path, ARRAYSIZE(output_path));
    make_fake_pe(file, 0x100);
    tail = build_overlay_blob(file + 0x100, sizeof(file) - 0x100, "abc", 3,
                              0x01);
    CHECK(tail > 0, L"the tail must be built");
    CHECK(write_raw_file(patched_path, file, 0x100 + tail),
          L"the patched template must be written");
    reg_result_init(&result);
    CHECK(reg_overlay_write(patched_path, "abcd", 4, 0x01, output_path, FALSE,
                            &result) == REG_ERR_OVERLAY,
          L"a patched template must be rejected");
    CHECK(GetFileAttributesW(output_path) == INVALID_FILE_ATTRIBUTES,
          L"nothing may be written for a patched template");
}

static void test_overlay_output_exists(void)
{
    unsigned char template_data[0x100];
    wchar_t template_path[260];
    wchar_t output_path[260];
    RegResult result;

    sandbox_file(L"exists_template.exe", template_path,
                 ARRAYSIZE(template_path));
    sandbox_file(L"exists_out.exe", output_path, ARRAYSIZE(output_path));
    make_fake_pe(template_data, sizeof(template_data));
    CHECK(write_raw_file(template_path, template_data, sizeof(template_data)),
          L"the template must be written");

    reg_result_init(&result);
    CHECK(reg_overlay_write(template_path, "abc", 3, 0x01, output_path, FALSE,
                            &result) == REG_OK,
          L"the first write must succeed");
    reg_result_init(&result);
    CHECK(reg_overlay_write(template_path, "abc", 3, 0x01, output_path, FALSE,
                            &result) == REG_ERR_IO,
          L"an existing output must be rejected without force");
    reg_result_init(&result);
    CHECK(reg_overlay_write(template_path, "abcd", 4, 0x03, output_path, TRUE,
                            &result) == REG_OK,
          L"force must overwrite the existing output");
}

/* ------------------------------------------------------------------ */
/*  Elevation tests                                                    */
/* ------------------------------------------------------------------ */

static void test_elevation_is_admin(void)
{
    BOOL first = reg_is_admin();
    BOOL second = reg_is_admin();

    CHECK(first == second, L"reg_is_admin must return a stable value");
}

static void test_elevation_relay(void)
{
    wchar_t self[MAX_PATH];
    DWORD exit_code = 0;
    RegResult result;

    if (!g_run_elevation) {
        SKIP(L"pass --elevation to run the UAC relay test");
    }
    if (GetModuleFileNameW(NULL, self, ARRAYSIZE(self)) == 0) {
        SKIP(L"the module path is not available");
    }
    reg_result_init(&result);
    CHECK_STATUS(reg_run_elevated_and_wait(self, L"--exit-code 7", &exit_code,
                                           &result),
                 REG_OK, L"the elevated child must start and finish");
    CHECK(exit_code == 7, L"the child exit code must be relayed");
}

/* ------------------------------------------------------------------ */
/*  Argument validation and corpus parity                              */
/* ------------------------------------------------------------------ */

static void test_argument_validation(void)
{
    RegResult result;
    RegOptions options;
    RegPlan *plan = NULL;
    static const char document[] = "\xEF\xBB\xBF[HKCU\\Software\\A]\r\n";

    reg_result_init(&result);
    CHECK(reg_plan_parse(NULL, 0, NULL, NULL, &result) == REG_ERR_ARGUMENT,
          L"a NULL plan pointer must be rejected");
    CHECK(reg_plan_parse(NULL, 1, NULL, &plan, &result) == REG_ERR_ARGUMENT,
          L"NULL data with a non-zero size must be rejected");
    CHECK(reg_decode_bytes(NULL, 0, NULL, NULL, &result) == REG_ERR_ARGUMENT,
          L"a NULL text pointer must be rejected");

    reg_options_init(&options);
    options.struct_size = 1;
    CHECK(reg_plan_parse(document, strlen(document), &options, &plan,
                         &result) == REG_ERR_ARGUMENT,
          L"a mismatched struct_size must be rejected");

    reg_options_init(&options);
    options.wow64_view = 0x1234;
    CHECK(reg_plan_parse(document, strlen(document), &options, &plan,
                         &result) == REG_ERR_ARGUMENT,
          L"an invalid wow64_view must be rejected");

    plan = NULL;
    CHECK(reg_plan_parse(document, strlen(document), NULL, &plan, NULL) ==
              REG_OK,
          L"a NULL result pointer must be tolerated");
    CHECK(plan != NULL && reg_plan_operation_count(plan) == 1,
          L"the plan must contain one operation");
    reg_plan_free(plan);

    CHECK(wcscmp(reg_status_name(REG_ERR_ACCESS), L"REG_ERR_ACCESS") == 0,
          L"reg_status_name must name the status");
    CHECK(reg_plan_mode(NULL) == 0 && reg_plan_operation_count(NULL) == 0 &&
              reg_plan_needs_admin(NULL) == FALSE,
          L"NULL plans must be handled gracefully");
}

static void test_corpus_cu(void)
{
    static const char text[] =
        "Windows Registry Editor Version 5.00\r\n"
        "\r\n"
        "[HKEY_CURRENT_USER\\TestPyreg2exe_CU]\r\n"
        "\"Name\"=\"VKRadeon\"\r\n"
        "\"Path\"=\"%CD%\\\\data\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 3, 0x02, FALSE),
          L"examples/cu.reg: 3 operations, mode 2");
}

static void test_corpus_lm(void)
{
    static const char text[] =
        "Windows Registry Editor Version 5.00\r\n"
        "\r\n"
        "[HKEY_LOCAL_MACHINE\\SOFTWARE\\TestPyreg2exe_LM]\r\n"
        "\"Name\"=\"VKRadeon\"\r\n"
        "\"InstallDir\"=\"%CD%\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 3, 0x01, TRUE),
          L"examples/lm.reg: 3 operations, mode 1, needs admin");
}

static void test_corpus_mixed(void)
{
    static const char text[] =
        "Windows Registry Editor Version 5.00\r\n"
        "\r\n"
        "[HKEY_CURRENT_USER\\TestPyreg2exe_Mixed]\r\n"
        "\"UserSetting\"=\"user-value\"\r\n"
        "\"UserPath\"=\"%CD%\\\\user\"\r\n"
        "\r\n"
        "[HKEY_LOCAL_MACHINE\\SOFTWARE\\TestPyreg2exe_Mixed]\r\n"
        "\"SystemSetting\"=\"system-value\"\r\n"
        "\"InstallDir\"=\"%CD%\"\r\n";

    CHECK(parse_ok_counts(text, NULL, 6, 0x03, TRUE),
          L"examples/mixed.reg: 6 operations, mode 3, needs admin");
}

static void test_apply_file(void)
{
    RegResult result;
    RegStatus status;
    wchar_t text[512];
    wchar_t path[260];
    wchar_t key[256];

    sandbox_path(L"fromfile", key, ARRAYSIZE(key));
    sandbox_file(L"input.reg", path, ARRAYSIZE(path));
    (void)StringCchPrintfW(text, ARRAYSIZE(text),
                           L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                           L"\"x\"=\"1\"\r\n",
                           key);
    CHECK(write_raw_file(path, text, wcslen(text) * sizeof(wchar_t)),
          L"the UTF-16LE input file must be written");
    reg_result_init(&result);
    status = reg_apply_file(path, FALSE, NULL, &result);
    CHECK_STATUS(status, REG_OK, L"reg_apply_file must succeed");
    CHECK(result.values_written == 1, L"one value must be written");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"x", L"1", REG_SZ),
          L"the value must be readable after reg_apply_file");
}

static void test_apply_buffer_alias(void)
{
    RegResult result;
    RegStatus status;
    wchar_t text[512];
    wchar_t key[256];

    sandbox_path(L"frombuffer", key, ARRAYSIZE(key));
    (void)StringCchPrintfW(text, ARRAYSIZE(text),
                           L"\xFEFF[HKEY_CURRENT_USER\\%s]\r\n"
                           L"\"x\"=\"1\"\r\n",
                           key);
    reg_result_init(&result);
    status = reg_apply_buffer(text, wcslen(text) * sizeof(wchar_t), FALSE,
                              NULL, &result);
    CHECK_STATUS(status, REG_OK, L"reg_apply_buffer must succeed");
    CHECK(result.keys_created == 1, L"one key must be created");
    CHECK(query_text_is(HKEY_CURRENT_USER, key, L"x", L"1", REG_SZ),
          L"the buffer entry point must write the value");
}

/* ------------------------------------------------------------------ */
/*  Test table and entry point                                         */
/* ------------------------------------------------------------------ */

typedef struct TestCase {
    const wchar_t *name;
    void (*run)(void);
} TestCase;

static const TestCase TESTS[] = {
    { L"decode/utf8_bom", test_decode_utf8_bom },
    { L"decode/utf16le_bom", test_decode_utf16le_bom },
    { L"decode/utf16be_bom", test_decode_utf16be_bom },
    { L"decode/utf16le_no_bom", test_decode_utf16le_no_bom },
    { L"decode/odd_length", test_decode_odd_length },
    { L"decode/cp1251_forced", test_decode_cp1251_forced },
    { L"decode/empty", test_decode_empty },
    { L"decode/invalid_utf8", test_decode_invalid_utf8 },
    { L"parse/header_and_comment", test_parse_header_and_comment },
    { L"parse/value_types", test_parse_value_types },
    { L"parse/hex5_rejected", test_parse_hex5_rejected },
    { L"parse/dword_bounds", test_parse_dword_bounds },
    { L"parse/comment_continuation", test_parse_comment_continuation },
    { L"parse/delete_section", test_parse_delete_section },
    { L"parse/empty_path", test_parse_empty_path },
    { L"parse/unknown_root", test_parse_unknown_root },
    { L"parse/value_outside_section", test_parse_value_outside_section },
    { L"parse/unterminated_section", test_parse_unterminated_section },
    { L"parse/hex_continuation", test_parse_hex_continuation },
    { L"parse/trailing_comma", test_parse_trailing_comma },
    { L"parse/hex_payload_shapes", test_parse_hex_payload_shapes },
    { L"parse/name_and_data_errors", test_parse_name_and_data_errors },
    { L"parse/lenient_unquoted", test_parse_lenient_unquoted },
    { L"parse/escapes", test_parse_escapes },
    { L"parse/duplicate_value", test_parse_duplicate_value },
    { L"parse/header_after_section", test_parse_header_after_section },
    { L"plan/reuse", test_plan_reuse },
    { L"plan/parts", test_plan_parts },
    { L"apply/create_and_set", test_apply_create_and_set },
    { L"apply/overwrite", test_apply_overwrite },
    { L"apply/delete_value", test_apply_delete_value },
    { L"apply/delete_key_recursive", test_apply_delete_key_recursive },
    { L"apply/value_types", test_apply_value_types },
    { L"apply/escapes", test_apply_escapes },
    { L"apply/expansion", test_apply_expansion },
    { L"apply/expand_sz_literal", test_apply_expand_sz_literal },
    { L"apply/no_expand_env", test_apply_no_expand_env },
    { L"apply/dry_run", test_apply_dry_run },
    { L"apply/access_denied", test_apply_access_denied },
    { L"apply/hex_continuation", test_apply_hex_continuation },
    { L"apply/delete_default_value", test_apply_delete_default_value },
    { L"apply/file", test_apply_file },
    { L"apply/buffer", test_apply_buffer_alias },
    { L"view/wow64", test_view_wow64 },
    { L"overlay/roundtrip", test_overlay_roundtrip },
    { L"overlay/missing_marker", test_overlay_missing_marker },
    { L"overlay/truncated", test_overlay_truncated },
    { L"overlay/bad_mode", test_overlay_bad_mode },
    { L"overlay/second_rejected", test_overlay_second_rejected },
    { L"overlay/output_exists", test_overlay_output_exists },
    { L"elevation/is_admin", test_elevation_is_admin },
    { L"elevation/relay_exit_code", test_elevation_relay },
    { L"api/argument_validation", test_argument_validation },
    { L"corpus/cu", test_corpus_cu },
    { L"corpus/lm", test_corpus_lm },
    { L"corpus/mixed", test_corpus_mixed }
};

int wmain(int argc, wchar_t **argv)
{
    int argument;
    int override_code = -1;
    size_t index;
    wchar_t temp[MAX_PATH];
    DWORD temp_length;
    wchar_t summary[256];

    for (argument = 1; argument < argc; ++argument) {
        if (wcscmp(argv[argument], L"--keep") == 0) {
            g_keep_sandbox = TRUE;
        } else if (wcscmp(argv[argument], L"--verbose") == 0) {
            g_verbose = TRUE;
        } else if (wcscmp(argv[argument], L"--elevation") == 0) {
            g_run_elevation = TRUE;
        } else if (wcscmp(argv[argument], L"--exit-code") == 0 &&
                   argument + 1 < argc) {
            argument += 1;
            override_code = _wtoi(argv[argument]);
        } else {
            print_line(L"usage: test_runner.exe [--elevation] [--keep] "
                       L"[--verbose] [--exit-code N]",
                       NULL, NULL);
            return 2;
        }
    }
    if (override_code >= 0) {
        return override_code;
    }

    (void)SetConsoleCtrlHandler(control_handler, TRUE);
    (void)SetEnvironmentVariableW(TEST_ENV_VAR, L"expanded");

    (void)StringCchPrintfW(g_sandbox_path, ARRAYSIZE(g_sandbox_path),
                           L"%s\\%lu", SANDBOX_PARENT,
                           (unsigned long)GetCurrentProcessId());
    temp_length = GetTempPathW(ARRAYSIZE(temp), temp);
    if (temp_length > 0 && temp_length < ARRAYSIZE(temp)) {
        (void)StringCchPrintfW(g_sandbox_dir, ARRAYSIZE(g_sandbox_dir),
                               L"%swrc_selftest_%lu", temp,
                               (unsigned long)GetCurrentProcessId());
        g_sandbox_dir_ready = TRUE;      /* allow cleanup of stale files */
    }
    cleanup_sandbox();
    if (g_sandbox_dir[0] != L'\0') {
        if (CreateDirectoryW(g_sandbox_dir, NULL)) {
            g_sandbox_dir_ready = TRUE;
        }
    }

    print_line(L"win_reg_core self-tests (",
               reg_is_admin() ? L"elevated" : L"not elevated", L")");
    for (index = 0; index < ARRAYSIZE(TESTS); ++index) {
        run_test(TESTS[index].name, TESTS[index].run);
    }

    if (!g_keep_sandbox) {
        cleanup_sandbox();
    }
    (void)StringCchPrintfW(summary, ARRAYSIZE(summary),
                           L"%d passed, %d failed, %d skipped", g_passed,
                           g_failed, g_skipped);
    print_line(summary, NULL, NULL);
    if (g_keep_sandbox) {
        print_line(L"sandbox kept: HKCU\\", g_sandbox_path, NULL);
    }
    (void)SetEnvironmentVariableW(TEST_ENV_VAR, NULL);
    return g_failed > 255 ? 255 : g_failed;
}
