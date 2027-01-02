// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A second start brings the window of the first one forward.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_COME_FORWARD_H_
#define DSD_NEO_APPS_DSD_GUI_COME_FORWARD_H_

namespace dsd_gui {

class SingleInstance;

/**
 * @brief From here until @p instance goes, each request of a second start brings forward the window this program shows
 * then: its own one, or the small one of a message before it.
 *
 * A window that is still hidden stays so, and with none there is nothing to do: it comes by itself.
 */
void come_forward_when_asked(SingleInstance& instance);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_COME_FORWARD_H_ */
