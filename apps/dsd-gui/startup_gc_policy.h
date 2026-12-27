// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_APPS_DSD_GUI_STARTUP_GC_POLICY_H_
#define DSD_NEO_APPS_DSD_GUI_STARTUP_GC_POLICY_H_

namespace dsd_gui {

/** Set the QML collector's policy (src/ui/qt/qml_gc_policy.h). The first thing main() does: it writes the environment,
    which is safe only while the process has one thread. */
void apply_startup_gc_policy();

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_STARTUP_GC_POLICY_H_ */
