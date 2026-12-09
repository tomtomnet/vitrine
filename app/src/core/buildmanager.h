// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QStringList>

#include "core/buildcomponents.h"
#include "core/guesttoolsbuilder.h"
#include "core/tasks.h"

class HostKdeBuilder;
class StackBuilder;

/*
 * The app's builds: the components (Builds::load()), what is built of them,
 * and the run that builds some of them, one at a time, whichever window
 * shows it.  A run takes those asked for and what they need that is not
 * built from their sources now, in build order, and after a package of the
 * guest tools their medium, which the VMs install from.  StackBuilder runs
 * host/build.sh for the host's, GuestToolsBuilder the guest's scripts
 * (which waits for memory before a heavy package), HostKdeBuilder
 * host/kde/build.sh for the host's packages, one at a time (it waits too
 * before KWin and Qt base); this follows their lines, per component.
 *
 * Each component has its log, kept beside the cache, and the durations of
 * its last builds on this machine, kept with the data.  The run is one
 * task of the app's (TaskList): its title the component building, its
 * progress the whole run's, from the components done and the compiler's
 * count of the one compiling.
 */
class BuildManager : public QObject
{
    Q_OBJECT

public:
    /* A component in a run */
    enum class State {
        Idle,           // in no run
        Queued,
        Waiting,        // for memory, before a heavy package
        Building,
        Built,
        UpToDate,       // built already: nothing done
        Restored,       // the build before brought back: nothing compiled
        Downloaded,     // vitrine's published build of the same inputs: nothing compiled
        Failed,
        Stopped,
        Skipped,        // not built: one before it failed
    };

    struct Progress {
        State state = State::Idle;
        QString phase;          // "compiling QEMU", "installing the build dependencies"
        int done = 0;           // of its counted phase; total 0 when it cannot tell
        int total = 0;
        qint64 elapsedMs = 0;
        QString error;
    };

    /* The app's */
    static BuildManager *instance();

    explicit BuildManager(QObject *parent = nullptr);
    ~BuildManager() override;

    /* Defaults: Builds::Places::defaults(), StackBuilder's,
       GuestToolsBuilder's and HostKdeBuilder's instance(), the files in
       Paths' folders */
    void setPlaces(const Builds::Places &places);
    void setBuilders(StackBuilder *stack, GuestToolsBuilder *tools, HostKdeBuilder *hostKde = nullptr);
    void setHistoryFile(const QString &path);
    void setLogDir(const QString &path);

    /*
     * The Fedora release whose guest tools (packages, medium) the
     * components are and a run builds: GuestTools::newestRelease() until
     * set (setPlaces(): its guestRelease).  Not while a run goes on, nor
     * one the tools are not made for: false then.
     */
    QString guestRelease() const;
    bool setGuestRelease(const QString &release);
    /*
     * The guest tools of the other releases, besides guestRelease()'s: the
     * newest first; none when there are no guest tools to build.  Each is
     * known by its medium, whichever release the components are of: how it
     * stands (GuestToolsBuilder::state(), read again with the components)
     * and when it was made.  The media of the releases are side by side,
     * each named by its release (GuestToolsBuilder::mediumImage()).
     */
    QStringList otherGuestReleases() const;
    GuestToolsBuilder::State guestToolsState(const QString &release) const;
    QDateTime guestToolsBuilt(const QString &release) const;
    /* The packages of Fedora @release's guest tools: those of guest/ built for it */
    QStringList guestPackages(const QString &release) const;

    QList<Builds::Component> components() const;
    /* What HostKde makes of the host package of component @id now (Builds::Places::system) */
    HostKde::Status systemStatus(const QString &id) const { return places().system.value(id); }
    Builds::Component component(const QString &id) const;
    Builds::Status status(const QString &id) const;
    /* The components and their state again: the sources may have changed */
    void refresh();

    /* What building @ids takes: them and what they need that is not built
       from their sources now, then the medium after a package; in order */
    QStringList plan(const QStringList &ids) const;
    /* What is not built from its sources now: what "Update All" builds;
       a host package only while Vitrine's is installed */
    QStringList outdated() const;

    bool isRunning() const { return m_running; }
    /* Builds plan(@ids); @clean: the host's build trees from nothing */
    void build(const QStringList &ids, bool clean = false);
    void buildOutdated();
    /* Stops the component building; those after it are not built */
    void cancel();
    /* A heavy package waiting for memory: goes on now */
    void proceed();
    bool isWaiting() const;
    /* Then: what is free, and what the build needs (its cap, and what must
       stay free for the host) */
    qint64 availableMiB() const;
    qint64 neededMiB() const;

    /* Of the run going on, or of the last one */
    QStringList queue() const { return m_queue; }
    QString current() const { return m_current; }
    Progress progress(const QString &id) const;
    /* What to show of the run: the component building, else the one that
       failed, else the last one */
    QString focus() const;
    /* The component's log: of the run, else the one kept of its last build */
    QString log(const QString &id) const;
    /* Its last durations on this machine, ms, the newest last */
    QList<qint64> durations(const QString &id) const;
    /* Why the last run failed; empty if it did not */
    QString error() const { return m_error; }
    /* The run's in the app's tasks, until seen; null if none */
    Task *task() const { return m_task; }

    /* The build cache: the sources and build trees, the downloads, the
       compiler cache; what is built is elsewhere, and stays */
    QStringList cacheDirs() const;
    void setCacheDirs(const QStringList &dirs) { m_cacheDirs = dirs; }
    /* Removes them, unless a build runs, here or from a terminal (the
       scripts' locks); false, and why, if not all of it went */
    bool clearCache(QString *error);

signals:
    void runStarted();
    /* @error is empty when all was built */
    void runFinished(const QString &error);
    /* A component's state, phase or progress */
    void progressChanged(const QString &id);
    /* The statuses were worked out again */
    void statusChanged();
    /* Another guest release (setGuestRelease()): other components, statusChanged() follows */
    void guestReleaseChanged();
    void output(const QString &id, const QString &text);

private:
    /* The run's next part: the host's components, or the guest's */
    void nextPart();
    void startHost(const QStringList &ids);
    void startGuest(const QStringList &ids);
    void startSystem(const QStringList &ids);
    /* The builder a component's part runs in: 0 host, 1 guest, 2 system */
    int partOf(const QString &id) const;
    bool runsPart(int part) const;
    Builds::Places places() const;
    void partFinished(const QString &error, bool stopped);
    void finishRun(const QString &error, bool stopped);

    void setCurrent(const QString &id);
    void setState(const QString &id, State state);
    void componentDone(const QString &id, State state);
    void append(const QString &id, const QString &text);
    void saveLog(const QString &id);
    void record(const QString &id, qint64 ms);
    void loadHistory() const;
    void saveHistory();
    void updateTask();

    Builds::Places m_places;
    bool m_placesSet = false;
    QString m_guestRelease;
    QPointer<StackBuilder> m_stack;
    QPointer<GuestToolsBuilder> m_tools;
    QPointer<HostKdeBuilder> m_hostKde;
    QString m_historyFile;
    QString m_logDir;
    QStringList m_cacheDirs;

    mutable bool m_loaded = false;
    mutable QList<Builds::Component> m_components;
    mutable QHash<QString, Builds::Status> m_status;
    /* each release's medium: how it stands, when it was made */
    mutable QHash<QString, GuestToolsBuilder::State> m_releaseStates;
    mutable QHash<QString, QDateTime> m_releaseBuilt;

    bool m_running = false;
    bool m_cancelled = false;
    bool m_clean = false;
    QStringList m_queue;
    QStringList m_part;             // of the queue, the part running
    QString m_current;
    QString m_logTo;                /* the component whose lines come now */
    QString m_error;
    QHash<QString, Progress> m_progress;
    QHash<QString, QElapsedTimer> m_clocks;
    QHash<QString, QString> m_logs;
    mutable QHash<QString, QList<qint64>> m_history;
    mutable bool m_historyLoaded = false;
    qint64 m_shown = 0;             // the run's progress shown, in thousandths
    QPointer<Task> m_task;
    QStringList m_connected;        // the builders followed
};
