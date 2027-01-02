// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_UI_QT_DECRYPTION_PROFILE_PROVIDER_H
#define DSD_NEO_UI_QT_DECRYPTION_PROFILE_PROVIDER_H
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantMap>

namespace dsd_library {
struct LiveProfile;
}

namespace dsd_qt {
/** Why a profile cannot be used until it is saved again: a stored row that did not compile, a stored reference outside
 * the reference grammar, or an argument it generated that the decoder refuses (issue #1037). */
inline constexpr char kDecryptionProfileResaveText[] = "Open this decryption profile and save it again.";

/** Private C++ interface. Configuration can contain key material and must never
 * be returned through an invokable, a model role, diagnostics or a snapshot. */
class DecryptionProfileProvider {
  public:
    virtual ~DecryptionProfileProvider() = default;
    /** What the decoder takes of profile @p uid, by the names of a saved system's fields: what the profile leaves out is
     * left out. Empty when it cannot be used, with the reason in @p error. @p live, unless it is null, gets what a
     * running session is asked beyond that, and is left alone when the profile is refused. */
    virtual QVariantMap configuration(const QString& uid, QString* error, dsd_library::LiveProfile* live) const = 0;

    /** The same for a start and a scan. */
    QVariantMap
    configuration(const QString& uid, QString* error) const {
        return configuration(uid, error, nullptr);
    }

    /** Profile @p uid as a start counts it (SharedStart::useNamed()): its "uid", and the "opened" record. Empty when there
     * is none, and on the window's own list. Nothing of the profile can be read from it. */
    virtual QVariantMap
    startRecord(const QString& uid) const {
        (void)uid;
        return {};
    }

    virtual void
    retainForSession(const QString& uid) {
        (void)uid;
    }
};

} // namespace dsd_qt
#endif
