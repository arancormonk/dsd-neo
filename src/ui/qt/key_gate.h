// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_UI_QT_KEY_GATE_H_
#define DSD_NEO_UI_QT_KEY_GATE_H_
#include <QObject>
#include <QPointer>
#include <QtQmlIntegration/qqmlintegration.h>

class QEvent;
class QQuickItem;
// moc needs the whole type for the methods of a class QML names.
Q_MOC_INCLUDE(<QQuickItem>)

namespace dsd_qt {
/*
 * Issue #902: the gate between the keyboard and the controls that can turn unreachable (hidden, covered, a caller's
 * own state), registered as the `DsdNeo` singleton `PressGate`. One application event filter; no object per control.
 * A control takes part by declaring `readonly property bool inReach` (its reachability for the keyboard). The gate
 * reads only the control with the focus: its `inReach` index is looked up as it takes the focus, from its own type,
 * and its change signal is connected only while it has the focus, so a control at rest costs nothing.
 *
 * - Closed: the control with the focus, out of reach, takes no key at all (press, release, shortcut check), a key
 *   already queued included, and no input method event but one: if it was composing a word as it turned unreachable,
 *   the commit that finishes it when the app asks for one (InputCommit::committing()), with no new composing text, no
 *   replacement and no offset, once. A key release it takes lets go of the press it would have ended, unacted. A
 *   composing control losing the focus disabled under it commits through the closed gate too.
 * - Window leaving: a word composing in the control with the focus is finished first (`finishComposing`), before the
 *   control ends its edit; the control keeps the stored focus.
 * - Stray: the control with the focus turning unreachable (or disabled while it holds the stored focus of a window
 *   that is away), taking the focus while unreachable, or losing the focus while unreachable or disabled (an ancestor disabled under it), is told to Navigation (`strayed`) at once, which
 *   commits an editor's word before anything can publish the edit and hands the focus on; a control losing the focus
 *   to anything but the window leaving is told too (`focusLeft`, once the change has settled), for Qt dropping it to
 *   the window root.
 *
 * Presses in progress are not followed: a tap, drag or held key already under way when a control turns unreachable may
 * still complete on its release, as before (docs/code_map.md).
 *
 * The same filter keeps the input modality the focus ring follows (`focusVisible`, the rule of CSS `:focus-visible`
 * and of Qt's own `Control.visualFocus`): a pointer press (mouse button, touch, tablet) hides the ring, any key press
 * but a lone modifier or a volume or media key shows it. A focus handed back in code after a tap then carries no ring,
 * after a key it does.
 */
class PressGate : public QObject {
    Q_OBJECT
    QML_NAMED_ELEMENT(PressGate)
    // QML_SINGLETON's own class info, for tools/qmllint.sh.
    Q_CLASSINFO("QML.Singleton", "true")
    /* Whether the focus ring is drawn: false after a pointer press, true after a key press (a modifier alone aside), true
     * until either. */
    Q_PROPERTY(bool focusVisible READ focusVisible NOTIFY focusVisibleChanged)

  public:
    static PressGate* instance();
    /*
     * For a window that is away (its root holds no active focus) and would hand its focus back to @p from when it
     * returns: hands that stored focus to @p to instead, each focus scope above it holding it, and makes nothing
     * active. Returns whether it did; with the window active, or its focus stored elsewhere, it leaves the focus be.
     */
    Q_INVOKABLE bool passStoredFocus(QQuickItem* from, QQuickItem* to) const;
    /* Lets @p control go of a press it holds, unacted: its own mouse and touch grabs dropped, a key's press cancelled
     * (a cancelled touch, which is what makes a Qt Quick control let go of one). A combo's open list closing under its
     * pressed option. */
    Q_INVOKABLE void cancelPress(QQuickItem* control) const;
    /* The control (an item declaring `inReach`) that lost the focus in this turn of the event loop, not to the
     * window leaving, and no control has taken it since: a sheet opening as its panel is disabled records it as its
     * opener. Null once that turn is over (a control the user left before is no opener). */
    Q_INVOKABLE QQuickItem* focusLostThisTurn() const;
    /* @p item was given the stored focus of a window that is away (a sheet's hand-back), which delivers it no
     * focus-in: the gate follows it from now on, as it does a control that takes the focus. */
    Q_INVOKABLE void followStoredFocus(QQuickItem* item);
    /* The item with the keyboard in @p item's window: its active focus item, or, with the window away (its root
     * holding no active focus), the item its focus scopes would hand the focus back to on its return. Null for none
     * or the window root. */
    Q_INVOKABLE QQuickItem* focusItemOf(QQuickItem* item) const;
    /* Whether a mouse button is down somewhere in the window: what is under it is not to move then. */
    Q_INVOKABLE static bool mouseDown();

    bool
    focusVisible() const {
        return m_focus_visible;
    }

    bool eventFilter(QObject* watched, QEvent* event) override;

  Q_SIGNALS:
    /* @p item, with the focus, turned unreachable, took the focus while unreachable, or is losing it while
     * unreachable or disabled. */
    void strayed(QQuickItem* item);
    /* @p item, composing a word, is losing the focus to its window leaving: the word is to be finished now, before
     * the item ends its edit. */
    void finishComposing(QQuickItem* item);
    /* A key's release (not a repeat) was taken from an unreachable control: what notes the key's held press forgets
     * it. */
    void releaseTaken(int key);
    /* The control with the focus was destroyed with it (a row its model took away); @p root is its window's root. */
    void focusVanished(QQuickItem* root);
    /* @p item lost the focus (not to the window leaving), told once that change has settled. */
    void focusLeft(QQuickItem* item);
    /* The input modality changed: a pointer press after keys, or a key press after a pointer. */
    void focusVisibleChanged();

  private Q_SLOTS:
    /* The control with the focus changed its reachability. */
    void recheck();

  private:
    explicit PressGate(QObject* parent = nullptr);
    bool focusInReach() const;
    bool focusHeld() const;
    void setFocusItem(QQuickItem* item, int index);
    void filterFocus(QQuickItem* item, const QEvent* event);
    bool filterClosed(QEvent* event);
    void noteModality(const QEvent* event);

    /* The control with the focus (kept while its window is away), its `inReach` property index, its last
     * reachability, and whether it was composing a word as it turned unreachable (the one commit still to let
     * through). */
    QPointer<QQuickItem> m_focus;
    QPointer<QQuickItem> m_lost_this_turn;
    int m_focus_index = -1;
    bool m_focus_in_reach = true;
    bool m_composing = false;
    /* A composing control losing the focus disabled under it: its commit goes through the closed gate. */
    bool m_closing = false;
    /* The input modality: the last press a pointer's (false) or a key's (true). */
    bool m_focus_visible = true;
    QMetaObject::Connection m_watch;
    QMetaObject::Connection m_watch_enabled;
    QMetaObject::Connection m_watch_destroyed;
};
} // namespace dsd_qt

#endif // DSD_NEO_UI_QT_KEY_GATE_H_
