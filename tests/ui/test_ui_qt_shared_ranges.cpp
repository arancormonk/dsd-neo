// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The ranges of Signal search in the library that the programs share: one setting, of which each edit changes the range
   that
 * was meant, and what this version cannot read stays. */

#include <QJSEngine>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <dsd-neo/app_control/library.h>
#include <utility>

#include "shared_lists.h"
#include "shared_models_checks.h"
#include "shared_profiles_checks.h"
#include "shared_settings_checks.h"
#include "signal_search_model.h"

using dsd_library::Status;
using dsd_qt::SharedLists;
using dsd_qt::SignalSearchModel;

namespace {

QVariantMap
range_named(const QString& name) {
    QVariantMap range = SignalSearchModel(nullptr, nullptr).defaultRange();
    range.insert("name", name);
    return range;
}

QJsonObject
stored_range(const QString& name) {
    return QJsonObject::fromVariantMap(range_named(name));
}

QStringList
names(const QVariantList& ranges) {
    QStringList out;
    for (const QVariant& range : ranges) {
        out.append(range.toMap().value("name").toString());
    }
    return out;
}

/* The other program, and the window after it read @p stored. */
struct Ranges {
    OtherSettings other;
    SignalSearchModel model{nullptr, nullptr};

    explicit Ranges(const QJsonArray& stored) {
        change(stored);
        SharedLists::instance()->readAgain();
    }

    void
    change(const QJsonArray& stored) {
        expect("the other program saves ranges", other.change({{"search/ranges", stored}}) == Status::Ok);
    }

    QJsonArray
    stored() {
        return other.stored().value("search/ranges").toArray();
    }

    QStringList
    storedNames() {
        return names(stored().toVariantList());
    }
};

void
test_a_default_is_only_shown() {
    Ranges r({});
    expect("a default is shown", r.model.ranges().size() == 1 && r.stored().isEmpty());
    expect("another one is added", r.model.saveRange(-1, range_named("B")).isEmpty());
    expect("without the default", r.storedNames() == QStringList("B") && names(r.model.ranges()) == QStringList("B"));
    r.model.removeRange(0);
    expect("the last one goes", r.stored().isEmpty() && r.model.ranges().isEmpty());

    Ranges edited({});
    const QVariantMap shown = edited.model.ranges().at(0).toMap();
    expect("the default is edited", edited.model.saveRange(0, range_named("Mine"), shown).isEmpty());
    expect("and is a range then", edited.storedNames() == QStringList("Mine"));
}

void
test_edits() {
    QJsonObject b = stored_range("B");
    b.insert("later", "kept");
    Ranges r({stored_range("A"), QJsonObject{{"from", "a later version"}}, b, stored_range("C")});
    expect("what can be read is shown", names(r.model.ranges()) == QStringList({"A", "B", "C"}));
    QSignalSpy told(&r.model, &SignalSearchModel::rangesChanged);
    expect("edited", r.model.saveRange(1, range_named("B2"), r.model.ranges().at(1).toMap()).isEmpty());
    expect("in its place, with what is not known", r.stored().size() == 4 && r.stored().at(2)["name"] == "B2"
                                                       && r.stored().at(2)["later"] == "kept" && told.size() == 1);
    r.model.moveRange(2, -1);
    expect("moved", names(r.model.ranges()) == QStringList({"A", "C", "B2"})
                        && r.storedNames() == QStringList({"A", "", "C", "B2"}));
    r.model.moveRange(0, 2);
    expect("over two", r.storedNames() == QStringList({"C", "", "B2", "A"}));
    r.model.moveRange(2, -2);
    expect("and back", r.storedNames() == QStringList({"A", "", "C", "B2"}));
    r.model.moveRange(0, 1);
    expect("moved down", names(r.model.ranges()) == QStringList({"C", "A", "B2"})
                             && r.storedNames() == QStringList({"C", "", "A", "B2"}));
    r.model.removeRange(1);
    expect("removed", names(r.model.ranges()) == QStringList({"C", "B2"}) && r.stored().size() == 3);
    expect("one that is not valid is not", !r.model.saveRange(-1, range_named("")).isEmpty() && r.stored().size() == 3);
}

/* As the page's switch does it: a range that was through JavaScript is the same one. */
void
test_the_switch_of_a_range() {
    Ranges r({stored_range("A"), stored_range("B")});
    QJSEngine engine;
    QJSEngine::setObjectOwnership(&r.model, QJSEngine::CppOwnership);
    engine.globalObject().setProperty("model", engine.newQObject(&r.model));
    const QJSValue said = engine.evaluate("var b = model.ranges[1];"
                                          "model.saveRange(1, Object.assign({}, b, {enabled: !b.enabled}), b)");
    const bool was = stored_range("B")["enabled"].toBool();
    expect("switched", said.toString().isEmpty() && r.stored().at(1)["enabled"].toBool() != was
                           && r.stored().at(0)["enabled"].toBool() == was);
}

/* The form was opened on B; the other program changes the list meanwhile. */
void
test_an_edit_means_the_range_it_began_with() {
    const QJsonArray ab{stored_range("A"), stored_range("B")};
    Ranges r(ab);
    const QVariantMap b = r.model.ranges().at(1).toMap();
    r.change({stored_range("B"), stored_range("N"), stored_range("A")});
    expect("refused, for the list is another",
           r.model.saveRange(1, range_named("B2"), b) == "Another program changed this too. Nothing was changed here.");
    expect("which is shown", names(r.model.ranges()) == QStringList({"B", "N", "A"}));
    expect("the same form again", r.model.saveRange(1, range_named("B2"), b).isEmpty());
    expect("changes the one it began with", r.storedNames() == QStringList({"B2", "N", "A"}));

    Ranges gone(ab);
    gone.change({stored_range("A"), stored_range("Theirs")});
    SharedLists::instance()->readAgain();
    expect("one that is another now is not overwritten",
           gone.model.saveRange(1, range_named("B2"), b)
               == "Another program changed or removed this range. Close this form and open the range again.");
    expect("nothing was saved", gone.storedNames() == QStringList({"A", "Theirs"}));
}

void
test_uncertain() {
    Ranges r({stored_range("A")});
    {
        const UncertainSaves uncertain(true);
        expect("one that is in after all is saved", r.model.saveRange(-1, range_named("B")).isEmpty());
    }
    expect("once", r.storedNames() == QStringList({"A", "B"}) && names(r.model.ranges()) == r.storedNames());
    {
        const UncertainSaves uncertain(false);
        expect("one that is not is told",
               r.model.saveRange(-1, range_named("C")) == "It was not saved. The log says why.");
    }
    expect("and not shown", names(r.model.ranges()) == QStringList({"A", "B"}));
}

/* A form of a range, with what it was opened on. */
struct Form {
    SignalSearchModel& model;
    int row;
    QVariantMap opened;
    QVariant form;

    Form(SignalSearchModel& of, int at)
        : model(of), row(at), opened(of.ranges().value(at).toMap()), form(of.openForm()) {}

    QString
    save(const QString& name) const {
        QVariantMap range = range_named(name);
        range.insert("form", form);
        return model.saveRange(row, range, opened);
    }
};

/* A new range that nobody could tell the save of: the form adds it once, whatever it says by then. */
void
test_an_uncertain_range_again() {
    for (const bool happens : {false, true}) {
        for (const bool others : {false, true}) {
            Ranges r({stored_range("A")});
            const Form form(r.model, -1);
            {
                const UnknownSave unknown(happens);
                expect("nobody can tell", form.save("B").startsWith("The system reported an error"));
                expect("nobody can tell yet", !form.save("B").isEmpty());
            }
            if (others) {
                QJsonArray stored = r.stored();
                stored.append(stored_range("Theirs"));
                r.change(stored);
            }
            expect("again", form.save("C").isEmpty());
            expect("with what it says by now, it is there once",
                   r.storedNames()
                           == (!others   ? QStringList({"A", "C"})
                               : happens ? QStringList({"A", "C", "Theirs"})
                                         : QStringList({"A", "Theirs", "C"}))
                       && names(r.model.ranges()) == r.storedNames());
            expect("a new form is a new range", Form(r.model, -1).save("B").isEmpty() && r.storedNames().last() == "B");
        }
    }

    /* The other one fills the list meanwhile. */
    QJsonArray many;
    for (int i = 0; i < 15; ++i) {
        many.append(stored_range(QStringLiteral("R%1").arg(i)));
    }
    Ranges full(many);
    const Form last(full.model, -1);
    {
        const UnknownSave unknown(false);
        expect("nobody can tell of the last one", !last.save("B").isEmpty());
    }
    many.append(stored_range("Theirs"));
    full.change(many);
    expect("there is no room for it", last.save("B") == "Up to 16 ranges are supported."
                                          && full.storedNames().size() == 16 && full.storedNames().last() == "Theirs");
    SharedLists::instance()->readAgain();
}

/* An edit that nobody could tell the save of: what comes next begins with what is stored, whoever asks. */
void
test_a_change_after_an_uncertain_one() {
    for (const bool happens : {false, true}) {
        Ranges r({stored_range("A"), stored_range("B")});
        const QString a = happens ? "A2" : "A";
        const auto open_edit = [&r] {
            const UnknownSave unknown(true);
            const Form form(r.model, 0);
            expect("nobody can tell", !form.save("A2").isEmpty());
        };
        const Form form(r.model, 0);
        {
            const UnknownSave unknown(happens);
            expect("nobody can tell of an edit", !form.save("A2").isEmpty());
        }
        expect("another range is edited beside it",
               Form(r.model, 1).save("B2").isEmpty() && r.storedNames() == QStringList({a, "B2"}));
        expect("and the form goes on with its own",
               form.save("A3").isEmpty() && r.storedNames() == QStringList({"A3", "B2"}));
        open_edit();
        r.model.removeRange(1);
        expect("one that is where it was goes", r.storedNames() == QStringList({"A2"}));
        r.change({stored_range("A"), stored_range("B"), stored_range("C")});
        SharedLists::instance()->readAgain();
        open_edit();
        r.change({stored_range("C"), stored_range("A2"), stored_range("B")});
        r.model.removeRange(1);
        expect("no other one goes in its place", r.stored().size() == 3 && !r.model.error().isEmpty());
        expect("they are shown as they are", names(r.model.ranges()) == QStringList({"C", "A2", "B"}));
        r.model.moveRange(1, -1);
        expect("and asked for again it is done", r.storedNames() == QStringList({"A2", "C", "B"}));
    }
}

} // namespace

void
check_shared_ranges() {
    test_a_default_is_only_shown();
    test_edits();
    test_the_switch_of_a_range();
    test_an_edit_means_the_range_it_began_with();
    test_uncertain();
    test_an_uncertain_range_again();
    test_a_change_after_an_uncertain_one();
    OtherSettings last;
    expect("none are left", last.change({{"search/ranges", QJsonArray()}}) == Status::Ok);
}
