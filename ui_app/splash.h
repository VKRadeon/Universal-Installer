/*
 * splash.h - startup splash screen for the installer.
 *
 * The image is looked up next to the executable: "setup.exe" uses
 * "setup.png", "setup.jpg", "setup.jpeg" or "setup.bmp" (first match wins).
 * No image means no splash - the wizard simply opens straight away.
 */

#ifndef SPLASH_H
#define SPLASH_H

#include <windows.h>

/*
 * Show the splash for `duration_ms` milliseconds (0 disables it).  The
 * function pumps messages until the deadline passes or the user clicks /
 * presses a key, so it never freezes the process.  Silent no-op when the
 * image is missing or GDI+ fails to load it.
 */
void splash_run(unsigned int duration_ms);

#endif /* SPLASH_H */
