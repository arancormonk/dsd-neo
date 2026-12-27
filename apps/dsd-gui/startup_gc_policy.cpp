// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The one place the desktop window writes its environment, apart from everything else for that reason: the Semgrep rule
 * against it leaves out this file alone.
 */

#include "startup_gc_policy.h"

#include "qml_gc_policy.h"

void
dsd_gui::apply_startup_gc_policy() {
    dsd_qt::applyQmlGcPolicy();
}
