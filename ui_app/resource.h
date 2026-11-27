/*
 * resource.h - identifiers shared by app.rc and the C sources.
 *
 * Include this from both sides so the resource compiler and the code cannot
 * drift apart.  Kept free of declarations on purpose: windres' preprocessor
 * also reads it.
 */

#ifndef INSTALLER_RESOURCE_H
#define INSTALLER_RESOURCE_H

/* Application icon (RT_GROUP_ICON).  Loaded by wizard.c for the window class
 * and by Explorer for setup.exe itself. */
#define IDI_APP_ICON 101

/* RT_MANIFEST - the comctl32 v6 / PerMonitorV2 manifest. */
#define IDR_APP_MANIFEST 1

/*
 * Payload DLL embedded as RT_RCDATA so setup.exe works on its own, without a
 * third_party\ folder next to it.  app.rc only stores it when build.bat found
 * the file; archive_engine/ extracts it to %TEMP% and loads it from there.
 */
#define IDR_DLL_UNRAR   202

#endif /* INSTALLER_RESOURCE_H */
