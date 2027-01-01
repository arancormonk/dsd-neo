// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The config file's entries as rows of the window (config_entries_model.h): read on a thread of its own, kept in their
 * place while the file has the same ones, and started by the path and the profile as they are in the file. */

#include <QAbstractItemModel>
#include <QByteArray>
#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVariant>
#include <Qt>
#include <cstdio>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/config.h>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "config_entries_model.h"
#include "decoder_host.h"

using dsd_qt::ConfigEntriesModel;
using dsd_session::ConfigEntry;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* What the config file has, which a look on another thread takes. */
class File {
  public:
    void
    set(std::vector<ConfigEntry> entries) {
        const std::lock_guard<std::mutex> lock(m_lock);
        m_entries = std::move(entries);
    }

    std::vector<ConfigEntry>
    read() {
        const std::lock_guard<std::mutex> lock(m_lock);
        m_reads++;
        m_elsewhere = QThread::currentThread() != QCoreApplication::instance()->thread();
        return m_entries;
    }

    int
    reads() {
        const std::lock_guard<std::mutex> lock(m_lock);
        return m_reads;
    }

    bool
    elsewhere() {
        const std::lock_guard<std::mutex> lock(m_lock);
        return m_elsewhere;
    }

  private:
    std::mutex m_lock;
    std::vector<ConfigEntry> m_entries;
    int m_reads = 0;
    bool m_elsewhere = false;
};

ConfigEntry
entry(const char* profile, dsdneoUserInputSource source, dsdneoUserDecodeMode mode, const char* refusal = "") {
    ConfigEntry out;
    out.path = "/home/user/caf\xE9/config.ini"; /* no UTF-8: the host gets the bytes */
    out.profile = profile;
    out.source = source;
    out.mode = mode;
    out.refusal = refusal;
    return out;
}

/* Runs the event loop until the look that was asked for is in. */
void
settle(ConfigEntriesModel& model, File& file, int reads) {
    QElapsedTimer timer;
    timer.start();
    while (file.reads() < reads && timer.elapsed() < 20000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    expect("it was read", file.reads() == reads);
    bool told = false;
    /* What the look posted is before this. */
    QMetaObject::invokeMethod(&model, [&told] { told = true; }, Qt::QueuedConnection);
    while (!told && timer.elapsed() < 20000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
}

QString
text(const ConfigEntriesModel& model, int row, const char* role) {
    const auto roles = model.roleNames();
    return model.data(model.index(row), roles.key(role)).toString();
}

class Host : public dsd_qt::DecoderHost {
  public:
    std::string path;
    std::string profile;
    bool accepts = true;

    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return {};
    }

    bool
    start(const QStringList& /*argv*/) override {
        return false;
    }

    bool
    startConfig(const std::string& config_path, const std::string& config_profile) override {
        path = config_path;
        profile = config_profile;
        return accepts;
    }

    void
    stop() override {}
};

void
test_rows() {
    File file;
    file.set({entry("", DSDCFG_INPUT_RTLTCP, DSDCFG_MODE_P25P1), entry("Car", DSDCFG_INPUT_UNSET, DSDCFG_MODE_DMR),
              entry("Sound", DSDCFG_INPUT_PULSE, DSDCFG_MODE_UNSET),
              entry("Old", DSDCFG_INPUT_UNSET, DSDCFG_MODE_UNSET, "an included file is not there")});
    ConfigEntriesModel model([&file] { return file.read(); });
    expect("none before it is read", model.rowCount() == 0 && model.fileName().isEmpty());
    int changes = 0;
    QStringList changed;
    QObject::connect(&model, &ConfigEntriesModel::countChanged, &model, [&changes] { changes++; });
    QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                     [&](const QModelIndex& from) { changed.append(text(model, from.row(), "name")); });
    model.refresh();
    settle(model, file, 1);
    expect("read elsewhere", file.elsewhere());
    expect("as the terminal's list has them",
           model.names() == QStringList({"config.ini", "config.ini:Car", "config.ini:Sound", "config.ini:Old"})
               && model.fileName() == "config.ini" && changes == 1);
    expect("what each is", text(model, 0, "detail") == QString::fromUtf8("P25 \xC2\xB7 RTL-TCP")
                               && text(model, 1, "detail") == "DMR" && text(model, 2, "detail") == "Sound card"
                               && text(model, 3, "detail").isEmpty());
    expect("why not",
           text(model, 0, "refusal").isEmpty() && text(model, 3, "refusal") == "an included file is not there");

    Host host;
    expect("started by what the file has", model.start("config.ini:Car", &host) && host.profile == "Car"
                                               && host.path == "/home/user/caf\xE9/config.ini");
    host.accepts = false;
    expect("or not", !model.start("config.ini", &host) && host.profile.empty() && !model.start("config.ini:Van", &host)
                         && !model.start("config.ini", nullptr) && model.entry("config.ini:Van").isEmpty());

    ConfigEntry silent = entry("Sound", DSDCFG_INPUT_SOAPY, DSDCFG_MODE_UNSET);
    silent.silent = true;
    /* The same entries stay where they are, and only what is another one by now is told. */
    file.set({entry("", DSDCFG_INPUT_RTLTCP, DSDCFG_MODE_P25P1),
              entry("Car", DSDCFG_INPUT_UNSET, DSDCFG_MODE_UNSET, "a key has no value"), silent,
              entry("Old", DSDCFG_INPUT_FILE, DSDCFG_MODE_TETRA)});
    model.refresh();
    settle(model, file, 2);
    expect("in place", changes == 1 && changed == QStringList({"config.ini:Car", "config.ini:Sound", "config.ini:Old"})
                           && text(model, 1, "refusal") == "a key has no value"
                           && text(model, 2, "detail") == QString::fromUtf8("SoapySDR \xC2\xB7 No sound")
                           && text(model, 3, "refusal").isEmpty());

    /* Two names that a screen shows alike are two rows. */
    file.set({entry("a\tb", DSDCFG_INPUT_UNSET, DSDCFG_MODE_DMR), entry("a\\tb", DSDCFG_INPUT_UNSET, DSDCFG_MODE_YSF)});
    model.refresh();
    settle(model, file, 3);
    host.accepts = true;
    expect("shown alike", text(model, 0, "name") == text(model, 1, "name"));
    for (const int row : {0, 1}) {
        expect("each is started itself",
               model.start(text(model, row, "entryId"), &host) && host.profile == (row == 0 ? "a\tb" : "a\\tb"));
    }

    /* Another look that is asked for while one runs comes after it. */
    file.set({});
    model.refresh();
    model.refresh();
    settle(model, file, 5);
    expect("gone", model.rowCount() == 0 && changes == 3 && model.fileName().isEmpty());
}

void
test_no_rows() {
    ConfigEntriesModel none{ConfigEntriesModel::Read()};
    none.refresh();
    QCoreApplication::processEvents();
    expect("nothing is read on the window's own lists", none.rowCount() == 0);

    File file;
    {
        ConfigEntriesModel gone([&file] { return file.read(); });
        gone.refresh();
    }
    expect("its end waits for the look", file.reads() == 1);
    QCoreApplication::processEvents();
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    test_rows();
    test_no_rows();
    return g_failures == 0 ? 0 : 1;
}
