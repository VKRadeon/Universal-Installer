/*
 * win_reg_core.h - public API of the portable C11 registry engine.
 *
 * Copyright (C) 2026 Deepseek + VKRadeon
 *
 * This library reimplements the registry behaviour of pyreg2core
 * (PROJECT_CONTEXT.md section 7) for native consumers: a GUI installer, a
 * service or a CD shell.  It has no Python dependency and no console
 * dependency: nothing in the library writes to stdout/stderr, calls exit()
 * or aborts the process.  Every diagnostic travels through RegResult and the
 * optional RegLogFn callback.
 *
 * Build (mingw-w64):
 *   gcc -std=c11 -Wall -Wextra -Werror -pedantic -O2 -DUNICODE -D_UNICODE \
 *       -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN -I. file.c \
 *       -ladvapi32 -lshell32
 *
 * Threading: the library keeps no mutable global state.  A RegPlan is
 * read-only after reg_plan_parse() and may be applied from several threads;
 * RegOptions and RegResult belong to the caller and must not be shared
 * between threads.
 */

#ifndef WIN_REG_CORE_H
#define WIN_REG_CORE_H

#include <windows.h>
#include <stddef.h>

#ifdef WIN_REG_CORE_BUILD_DLL
#define WRC_API __declspec(dllexport)
#else
#define WRC_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/*  Status codes                                                       */
/* ------------------------------------------------------------------ */

typedef enum RegStatus {
    REG_OK = 0,
    REG_ERR_ARGUMENT = 1,     /* NULL pointer, bad size, unknown option    */
    REG_ERR_MEMORY = 2,       /* allocation failure                        */
    REG_ERR_IO = 3,           /* file open/read/write failure              */
    REG_ERR_ENCODING = 4,     /* undecodable text                          */
    REG_ERR_PARSE = 5,        /* syntax error (see result->line_number)    */
    REG_ERR_ROOT = 6,         /* unknown/unsupported root                  */
    REG_ERR_VALUE_TYPE = 7,   /* unsupported hex(N) subtype                */
    REG_ERR_VALUE_DATA = 8,   /* malformed/invalid payload                 */
    REG_ERR_ACCESS = 9,       /* ERROR_ACCESS_DENIED and friends           */
    REG_ERR_WIN32 = 10,       /* other Win32 failure (win32_error is set)  */
    REG_ERR_OVERLAY = 11,     /* overlay missing/corrupt/already present   */
    REG_ERR_ELEVATION = 12    /* UAC declined or elevated child failed     */
} RegStatus;

typedef enum RegLogLevel {
    REG_LOG_ERROR = 1,
    REG_LOG_WARNING = 2,
    REG_LOG_INFO = 3,
    REG_LOG_DEBUG = 4
} RegLogLevel;

/*
 * Optional diagnostic sink.  Called on the thread that invoked the library
 * function, with a NUL-terminated message owned by the library; a callback
 * must not keep the pointer.  `user` is RegOptions.log_user.
 */
typedef void (__cdecl *RegLogFn)(RegLogLevel level, const wchar_t *message,
                                 void *user);

/* ------------------------------------------------------------------ */
/*  Options and result                                                 */
/* ------------------------------------------------------------------ */

typedef struct RegOptions {
    size_t struct_size;        /* caller sets sizeof(RegOptions)            */
    const wchar_t *base_dir;   /* patch directory used for %CD% and markers */
    RegLogFn log_fn;           /* optional                                  */
    void *log_user;            /* passed back to log_fn                     */
    DWORD wow64_view;          /* 0 | KEY_WOW64_32KEY | KEY_WOW64_64KEY     */
    BOOL dry_run;              /* count only, never touch the registry      */
    BOOL lenient;              /* downgrade diagnostics to warnings         */
    BOOL expand_env;           /* substitute %VAR% from the environment     */
    int forced_encoding;       /* 0 = auto, else 1251/1200/1201/65001       */
} RegOptions;

typedef struct RegResult {
    RegStatus status;
    unsigned int line_number;  /* 1-based, 0 when not applicable            */
    DWORD win32_error;         /* GetLastError() at the failure             */
    unsigned int keys_created;
    unsigned int keys_deleted;
    unsigned int values_written;
    unsigned int values_deleted;
    unsigned int ops_skipped;  /* admin_only/apply-part filtering           */
    unsigned int diagnostics;  /* number of reported diagnostics            */
    wchar_t message[512];      /* English, human-readable, may be empty     */
} RegResult;

typedef struct RegPlan RegPlan;      /* opaque, owned by the library */

/*
 * Which operations reg_plan_apply_part() runs:
 *   REG_PART_ALL   - every operation, in file order
 *   REG_PART_USER  - only roots that do not need elevation (HKCR/HKCU)
 *   REG_PART_ADMIN - only roots that need elevation (HKLM/HKU/HKCC)
 * The two-pass UAC flow of the loader is REG_PART_USER unelevated followed
 * by REG_PART_ADMIN in the elevated copy.
 */
typedef enum RegPart {
    REG_PART_ALL = 0,
    REG_PART_USER = 1,
    REG_PART_ADMIN = 2
} RegPart;

/* ------------------------------------------------------------------ */
/*  Lifecycle helpers                                                  */
/* ------------------------------------------------------------------ */

WRC_API void reg_options_init(RegOptions *options);
WRC_API void reg_result_init(RegResult *result);
WRC_API const wchar_t *reg_status_name(RegStatus status);

/*
 * Decode raw .reg bytes into UTF-16 text (section 7.2).  On success *text
 * receives an allocated NUL-terminated buffer (free with reg_text_free) and
 * result->status is REG_OK.  options->forced_encoding overrides detection.
 */
WRC_API RegStatus reg_decode_bytes(const void *data, size_t size,
                                   const RegOptions *options, wchar_t **text,
                                   RegResult *result);
WRC_API void reg_text_free(wchar_t *text);

/* ------------------------------------------------------------------ */
/*  Planning: decode + parse, no registry access                       */
/* ------------------------------------------------------------------ */

WRC_API RegStatus reg_plan_parse(const void *data, size_t size,
                                 const RegOptions *options, RegPlan **plan,
                                 RegResult *result);
WRC_API BOOL reg_plan_needs_admin(const RegPlan *plan);
WRC_API unsigned char reg_plan_mode(const RegPlan *plan);   /* 0, 1, 2, 3 */
WRC_API unsigned int reg_plan_operation_count(const RegPlan *plan);
WRC_API void reg_plan_free(RegPlan *plan);

/* ------------------------------------------------------------------ */
/*  Applying                                                           */
/* ------------------------------------------------------------------ */

/* admin_only == TRUE runs only the elevated roots (REG_PART_ADMIN). */
WRC_API RegStatus reg_plan_apply(const RegPlan *plan, BOOL admin_only,
                                 const RegOptions *options, RegResult *result);
WRC_API RegStatus reg_plan_apply_part(const RegPlan *plan, RegPart part,
                                      const RegOptions *options,
                                      RegResult *result);

/* Convenience wrappers: parse and apply in one call, then free the plan. */
WRC_API RegStatus reg_apply_file(const wchar_t *path, BOOL admin_only,
                                 const RegOptions *options, RegResult *result);
WRC_API RegStatus reg_apply_memory(const void *data, size_t size,
                                   BOOL admin_only, const RegOptions *options,
                                   RegResult *result);
/* Alias of reg_apply_memory() with the name used by the project docs. */
WRC_API RegStatus reg_apply_buffer(const void *data, size_t size,
                                   BOOL admin_only, const RegOptions *options,
                                   RegResult *result);

/* ------------------------------------------------------------------ */
/*  Overlay helpers (format per PROJECT_CONTEXT.md section 4.4)        */
/* ------------------------------------------------------------------ */

/*
 * Recover the embedded .reg payload from a patch executable or a standalone
 * .regpatch file.  A file without a PYREGEND marker is reported as
 * REG_ERR_OVERLAY with win32_error == ERROR_SUCCESS, so a caller can tell
 * "unpatched template" (win32_error 0) from a real I/O failure.
 */
WRC_API RegStatus reg_overlay_read(const wchar_t *exe_path,
                                   unsigned char **reg_data, size_t *reg_size,
                                   unsigned char *mode, RegResult *result);
WRC_API void reg_overlay_free(unsigned char *buffer);
WRC_API BOOL reg_overlay_has(const wchar_t *exe_path);

/*
 * Write template + overlay atomically (temporary file in the same directory,
 * then MoveFileExW with MOVEFILE_REPLACE_EXISTING).  The result is re-read
 * and verified before the function returns.
 */
WRC_API RegStatus reg_overlay_write(const wchar_t *template_path,
                                    const void *reg_data, size_t reg_size,
                                    unsigned char mode, const wchar_t *out_path,
                                    BOOL force, RegResult *result);

/* ------------------------------------------------------------------ */
/*  Elevation helpers                                                  */
/* ------------------------------------------------------------------ */

WRC_API BOOL reg_is_admin(void);
WRC_API RegStatus reg_run_elevated_and_wait(const wchar_t *exe_path,
                                            const wchar_t *params,
                                            DWORD *child_exit_code,
                                            RegResult *result);

#ifdef __cplusplus
}
#endif

#endif /* WIN_REG_CORE_H */
