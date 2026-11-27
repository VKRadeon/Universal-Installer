/*
 * wizard.h - InstallShield-style wizard that drives the (simulated) install.
 */

#ifndef WIZARD_H
#define WIZARD_H

#include <windows.h>

#include "config.h"

/*
 * Create the wizard window and run its message loop until the user finishes
 * or cancels.  `manifest` must stay valid for the whole call; `instance` is
 * the module handle of the executable.
 *
 * Returns 0 when the installation completed, 1 when the user cancelled and
 * 2 on an unrecoverable error (the window could not be created).
 */
int wizard_run(HINSTANCE instance, const CfgManifest *manifest);

#endif /* WIZARD_H */
