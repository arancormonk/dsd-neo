// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the call recordings' storage limit leaves because a saved system plays it.
 */
#ifndef DSD_NEO_SRC_UI_QT_RECORDING_OWNERS_H_
#define DSD_NEO_SRC_UI_QT_RECORDING_OWNERS_H_

namespace dsd_qt {

class RecordingStore;
class SavedSystemsModel;

/** @brief Has @p store leave what saved systems play: by the library's word, or on the window's own lists by the rows of
 * @p systems. Before RecordingStore::start(). */
void recording_store_follow_systems(RecordingStore* store, const SavedSystemsModel* systems);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_RECORDING_OWNERS_H_ */
