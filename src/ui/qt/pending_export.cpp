// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "pending_export.h"

#include <QByteArray>
#include <QIODevice>
#include <functional>
#include <limits>
#include <utility>

#include "document_save_transport.h"

namespace dsd_qt {

PendingExport::PendingExport(std::shared_ptr<DocumentSaveTransport> transport, const QString& cacheRoot, QObject* owner,
                             Reply reply, std::function<void()> busyChanged)
    : m_transport(std::move(transport)), m_busyChanged(std::move(busyChanged)), m_reply(std::move(reply)) {
    /* The writer's reply never runs after the writer is gone, and the writer goes first in ~PendingExport(). */
    m_writer = std::make_unique<DocumentExportWriter>(m_transport, cacheRoot, owner, [this](int token, bool ok) {
        m_busy = false;
        /* Copies: an owner may destroy this helper from busyChanged, so no member is read once it has run. */
        const std::function<void()> sayBusyChanged = m_busyChanged;
        const Reply answer = m_reply;
        if (sayBusyChanged) {
            sayBusyChanged();
        }
        if (answer) {
            answer(token, ok);
        }
    });
}

/* A save still running is aborted and waited for (DocumentExportWriter). */
PendingExport::~PendingExport() { m_writer.reset(); }

int
PendingExport::nextToken(int last) {
    return last >= std::numeric_limits<int>::max() ? 1 : last + 1;
}

void
PendingExport::reset() {
    m_token = 0;
    m_build = nullptr;
}

int
PendingExport::hold(const QByteArray& file) {
    return hold([file](QIODevice& out) { return out.write(file) == file.size(); });
}

int
PendingExport::hold(Build build) {
    /* Tokens are unique for the writer, which names the staged file after them, and never 0. */
    m_lastToken = nextToken(m_lastToken);
    m_token = m_lastToken;
    m_build = std::move(build);
    return m_token;
}

bool
PendingExport::save(int token, const QString& reference) {
    if (token == 0 || token != m_token) {
        m_transport->discardPendingDownload(reference);
        return false;
    }
    Build build = std::move(m_build);
    reset();
    /* A running save refuses it, and the writer lets go of the reference's Download-folder row. */
    if (!m_writer->submit(token, std::move(build), reference)) {
        return false;
    }
    m_busy = true;
    if (m_busyChanged) {
        m_busyChanged();
    }
    return true;
}

void
PendingExport::discard(int token) {
    if (token != 0 && token == m_token) {
        reset();
    }
}

bool
PendingExport::busy() const {
    return m_busy;
}

} // namespace dsd_qt
