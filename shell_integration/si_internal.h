/*
 * si_internal.h - helpers shared by the shell_integration/ translation units.
 * Not part of the public API: only the .c files of this folder include it.
 */

#ifndef SI_INTERNAL_H
#define SI_INTERNAL_H

#include "shell_integration.h"

/* printf-style message into a caller buffer; always NUL terminates. */
void si_error(wchar_t *error, size_t cap, const wchar_t *format, ...);

/* Copy `source` over `dest` (read-only attribute cleared); FALSE + message. */
BOOL si_copy_file(const wchar_t *source, const wchar_t *dest, wchar_t *error,
                  size_t cap);

/* Delete a file, clearing FILE_ATTRIBUTE_READONLY; FALSE only on a real error. */
BOOL si_remove_file(const wchar_t *path);

/*
 * Replace characters that cannot appear in a file name ("\/:*?\"<>|") and in a
 * registry key name with '_'.  `dest` receives at most `cap - 1` characters.
 */
void si_sanitize_name(const wchar_t *name, wchar_t *dest, size_t cap);

/*
 * Language used by the uninstall dialog: the record's language, or the
 * Windows UI language for CFG_LANG_AUTO.
 */
CfgLanguage si_resolve_language(CfgLanguage requested);

#endif /* SI_INTERNAL_H */
