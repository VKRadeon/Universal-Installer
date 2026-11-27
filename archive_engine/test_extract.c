/*
 * test_extract.c - console harness for the archive engine.
 *
 * Usage:
 *   test_extract.exe size    <archive>
 *   test_extract.exe extract <archive> <dest>
 *   test_extract.exe items   <archive> <dest>
 *   test_extract.exe cancel  <archive> <dest> <bytes>
 *   test_extract.exe swap    <archive> <dest> <disk-dir>
 *
 * `swap` imitates a disk swap: the volumes that are not next to the archive but
 * in <disk-dir> are copied into the folder the engine asks for, the way the
 * wizard copies the volume the user inserted.  Every prompt is printed, so a
 * missing prompt (or an extra one for the volume after the last one of a
 * complete set) shows up in the log.
 *
 * The exit code is the ArchiveResult returned by the engine.  Output is UTF-8
 * so redirected logs keep the Cyrillic names intact.
 */

#include "archive_engine.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define TEST_ERROR_CHARS 512
#define TEST_PATH_CHARS 1024

typedef struct TestState {
    uint64_t cancel_after;
    bool cancel;
    bool monotonic;
    uint64_t last_done;
    uint64_t max_done;
    uint64_t max_total;
    unsigned progress_calls;
    unsigned file_items;
    unsigned dir_items;
    unsigned volumes;
    wchar_t last_path[512];
} TestState;

/* Folder that plays the disk inserted on request (see `swap` above). */
static wchar_t g_swap_disk[TEST_PATH_CHARS];

static bool test_progress(uint64_t done, uint64_t total,
                          const wchar_t *rel, void *user_data)
{
    TestState *state = (TestState *)user_data;

    state->progress_calls++;
    if (done < state->last_done) {
        state->monotonic = false;
    }
    state->last_done = done;
    if (done > state->max_done) {
        state->max_done = done;
    }
    if (total > state->max_total) {
        state->max_total = total;
    }
    if (rel != NULL) {
        (void)wcsncpy(state->last_path, rel, 511);
        state->last_path[511] = L'\0';
    }
    if (state->cancel && done >= state->cancel_after) {
        return false;
    }
    return true;
}

static void test_item(const wchar_t *rel, bool is_dir, void *user_data)
{
    TestState *state = (TestState *)user_data;

    if (is_dir) {
        state->dir_items++;
    } else {
        state->file_items++;
    }
    wprintf(L"item %ls %ls\n", is_dir ? L"dir " : L"file", rel);
}

/*
 * `swap` mode: the engine asks for the full path it expects; the volume is
 * "inserted" by copying it from g_swap_disk into that folder.  The path is kept
 * as it is, which is what the wizard does as well (the engine picks the folder
 * of the found volume for the volumes after it).
 */
static bool test_volume(wchar_t *path, size_t path_len, void *user_data)
{
    TestState *state = (TestState *)user_data;
    const wchar_t *leaf;
    wchar_t source[TEST_PATH_CHARS];

    (void)path_len;
    state->volumes++;
    wprintf(L"volume requested: %ls\n", path);
    leaf = wcsrchr(path, L'\\');
    leaf = (leaf != NULL) ? leaf + 1 : path;
    if (g_swap_disk[0] == L'\0' ||
        swprintf(source, TEST_PATH_CHARS, L"%ls\\%ls", g_swap_disk, leaf) < 0 ||
        !CopyFileW(source, path, FALSE)) {
        wprintf(L"volume not supplied: %ls\n", leaf);
        return false;
    }
    wprintf(L"volume supplied: %ls\n", leaf);
    return true;
}

static void print_result(ArchiveResult result, const wchar_t *error,
                         const TestState *state)
{
    wprintf(L"result=%d\n", (int)result);
    if (error != NULL) {
        wprintf(L"error=%ls\n", error);
    }
    if (state != NULL) {
        wprintf(L"progress_calls=%u monotonic=%ls done=%llu total=%llu\n",
                state->progress_calls, state->monotonic ? L"yes" : L"no",
                (unsigned long long)state->max_done,
                (unsigned long long)state->max_total);
        wprintf(L"items files=%u dirs=%u volumes=%u last=%ls\n",
                state->file_items, state->dir_items, state->volumes,
                state->last_path);
    }
}

int wmain(int argc, wchar_t **argv)
{
    TestState state;
    wchar_t error[TEST_ERROR_CHARS];
    ArchiveResult result;
    uint64_t size = 0;
    bool swap;

    (void)_setmode(_fileno(stdout), _O_U8TEXT);
    ZeroMemory(&state, sizeof(state));
    state.monotonic = true;
    error[0] = L'\0';
    swap = false;

    if (argc < 3) {
        wprintf(L"usage: test_extract size|extract|cancel|items|swap <archive> "
                L"[dest] [bytes|disk-dir]\n");
        return 64;
    }
    if (wcscmp(argv[1], L"size") == 0) {
        result = archive_get_unpacked_size(argv[2], NULL, &size, NULL, NULL,
                                           error, TEST_ERROR_CHARS);
        wprintf(L"size=%llu\n", (unsigned long long)size);
        print_result(result, error, NULL);
        return (int)result;
    }
    if (argc < 4) {
        wprintf(L"destination directory is required\n");
        return 64;
    }
    if (wcscmp(argv[1], L"cancel") == 0) {
        state.cancel = true;
        state.cancel_after = (argc >= 5) ? _wcstoui64(argv[4], NULL, 10) : 1;
    }
    if (wcscmp(argv[1], L"swap") == 0) {
        if (argc < 5) {
            wprintf(L"folder that holds the other volumes is required\n");
            return 64;
        }
        (void)wcsncpy(g_swap_disk, argv[4], TEST_PATH_CHARS - 1);
        g_swap_disk[TEST_PATH_CHARS - 1] = L'\0';
        swap = true;
    }
    result = archive_extract_all(argv[2], NULL, argv[3], 0, test_progress,
                                 test_item, &state, swap ? test_volume : NULL,
                                 &state, error, TEST_ERROR_CHARS);
    print_result(result, error, &state);
    return (int)result;
}
