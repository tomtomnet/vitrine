// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QObject>
#include <QStringList>

class QProcess;
class QTimer;

/*
 * Builds the guest tools from the app, as StackBuilder builds Vitrine's
 * QEMU: the packages of guest/ in a Fedora container (guest/build-rpms.sh,
 * rootless podman), one after the other, then the medium the VMs install
 * them from (guest/build-medium.sh), where GuestTools::medium() finds it.
 * Each Fedora release (GuestTools::releases()) has its packages and medium,
 * built in a container of that release: a run builds one release's.
 *
 * Only the packages whose sources changed since their last build are built
 * again, by the scripts' notion: the hash of their inputs (inputsHash()),
 * which a package's build records in its folder and the medium's manifest
 * records for each package on it.  Mesa and KWin take up to the container's
 * memory cap: before each, the build waits until that much memory is free,
 * or until told to go on anyway.  A failed or stopped build keeps the last
 * good packages and medium.  One build at a time, and none while Vitrine's
 * QEMU builds: both take a lot of memory.
 */
class GuestToolsBuilder : public QObject
{
    Q_OBJECT

public:
    enum class State {
        NoSources,      // no guest/ to build from
        NotBuilt,       // no medium
        Outdated,       // a medium made from other sources than guest/'s
        UpToDate,
    };

    /* A step of a build: a package of build-rpms.sh, or the medium */
    struct Step {
        QString name;           // tools, mesa, kwin, medium
        QString text;           // "building Mesa 26.2.3"
        bool heavy = false;     // takes up to the container's memory cap
    };

    /* A line of the scripts' output */
    struct Line {
        enum Kind {
            Other,
            Building,       // vitrine-build: building: PACKAGE (log: FILE)
            Phase,          // vitrine-build: phase: WHAT
            Section,        // rpmbuild's: Executing(%build), Processing files
            Counted,        // [done/total]: ninja's, dnf's
            Percent,        // [ 45%]: make's (CMake)
            UpToDate,
            Built,
            Restored,       // vitrine-build: restored: DIRECTORY, the build before kept
            Downloaded,     // vitrine-build: downloaded: DIRECTORY, vitrine's published build
            Missing,
            Install,
            Warning,
            Error,
        };
        Kind kind = Other;
        int done = 0;           // Counted, Percent (total 100)
        int total = 0;
        QString text;           // after the tag; Section: build, install, files...

        static Line parse(const QString &line);
    };

    /* What a medium's manifest says of how it was made */
    struct Made {
        QDateTime built;
        /* tools, mesa, kwin (those on it), medium: the hashes of their inputs */
        QHash<QString, QString> inputs;

        static Made parse(const QByteArray &manifest);
    };

    /* What the build needs that this host lacks */
    struct Requirement {
        QString command;        // podman
        QString package;        // Fedora's: podman
    };

    /*
     * The guest/ folder: $VITRINE_GUEST_DIR, else installed with the app
     * (<prefix>/share/vitrine/guest), else the source tree's for a build
     * tree's app, else in the data folders; empty if none
     */
    static QString guestDir();
    /* build-rpms.sh's output for Fedora @release: <data>/guest-tools/rpms/fcRELEASE */
    static QString rpmsDir(const QString &release);
    /* Its downloads, kept for the next build: <cache>/guest-build/fcRELEASE */
    static QString cacheDir(const QString &release);
    /* The medium build-medium.sh makes for @release, where GuestTools::medium() reads it */
    static QString mediumImage(const QString &release);
    /* The manifest beside @image */
    static QString manifestOf(const QString &image);
    /* build-flatpak.sh's output, the Mesa for Flatpak apps of every release:
       <data>/guest-tools/flatpak; and its cache, <cache>/flatpak-build */
    static QString flatpakDir();
    static QString flatpakCacheDir();

    /* The packages @guestDir builds, those of its components.conf that it
       has a spec for: tools, mesa, kwin; for @release, those built for it
       (components.conf's releases=; all for none) */
    static QStringList packages(const QString &guestDir, const QString &release = {});
    /* The Version of @package's spec, "" if none */
    static QString version(const QString &guestDir, const QString &package);
    /* What build-rpms.sh's inputs_hash() prints: @package's folder, the
       build script and the keys of the packages it is built against; empty
       if a file cannot be read */
    static QString inputsHash(const QString &guestDir, const QString &package);
    /* The lines it sums up, which a build records in PACKAGE/.inputs.list:
       sha256sum's, for the files of @package's folder and the build script,
       then "dep PACKAGE HASH" for each package it is built against (its
       deps= in components.conf) */
    static QByteArray inputLines(const QString &guestDir, const QString &package);
    /* The Mesa for Flatpak apps of @guestDir (components.conf's kind=flatpak), if any */
    static QString flatpakId(const QString &guestDir);
    /* What build-flatpak.sh's inputs_lines prints: sha256sum's lines for
       build-flatpak.sh, the files of its folder and the patches its
       branches.conf names, in the C locale's order of their paths; empty if
       one cannot be read, or without it */
    static QByteArray flatpakLines(const QString &guestDir);
    static QString flatpakHash(const QString &guestDir);
    /* The inputs of the build in @flatpakDir, empty if none */
    static QString builtFlatpak(const QString &flatpakDir);
    /* What build-medium.sh records of itself */
    static QString mediumHash(const QString &guestDir);
    /* The inputs @package's last build in @rpmsDir was made from; empty if none */
    static QString builtInputs(const QString &rpmsDir, const QString &package);
    static Made made(const QString &image);
    /* Of the medium @image of @release, made of the packages built for it */
    static State state(const QString &guestDir, const QString &image, const QString &release = {});
    /* Of guestDir()'s tools for Fedora @release */
    static State releaseState(const QString &release);
    /* The steps a build takes now: the packages for @release not built from
       @guestDir's sources in @rpmsDir, the Mesa for Flatpak apps where the
       medium carries it and @flatpakDir (flatpakDir() when empty) has not it
       so, then the medium */
    static QList<Step> plan(const QString &guestDir, const QString &rpmsDir,
                            const QString &release = {}, const QString &flatpakDir = {});
    /* The step that builds @name, a package, the Mesa for Flatpak apps or "medium" */
    static Step step(const QString &guestDir, const QString &name);

    /* The commands the scripts need that are not in PATH */
    static QList<Requirement> missing();
    /* "sudo dnf install podman mtools" */
    static QString installCommand(const QList<Requirement> &missing);
    /* The memory cap of a package's container: $MEMORY as podman reads it, else 10 GiB */
    static qint64 memoryCapMiB();

    /* The app's: builds run one at a time, whichever window shows them */
    static GuestToolsBuilder *instance();

    explicit GuestToolsBuilder(QObject *parent = nullptr);
    ~GuestToolsBuilder() override;

    /* The Fedora release the next run builds for: GuestTools::newestRelease()
       unless set; a run that started keeps its own */
    QString release() const { return m_release; }
    void setRelease(const QString &release);
    /* Of the run going on, or of the last one */
    QString runRelease() const { return m_runRelease; }

    /* Defaults: guestDir(), and rpmsDir(), cacheDir(), mediumImage() of the
       run's release; /proc/meminfo */
    void setGuestDir(const QString &dir) { m_guestDir = dir; }
    void setRpmsDir(const QString &dir) { m_rpmsDir = dir; }
    void setCacheDir(const QString &dir) { m_cacheDir = dir; }
    void setMediumImage(const QString &image) { m_image = image; }
    /* Defaults: flatpakDir(), flatpakCacheDir() */
    void setFlatpakDir(const QString &dir) { m_flatpakDir = dir; }
    void setFlatpakCacheDir(const QString &dir) { m_flatpakCacheDir = dir; }
    void setMeminfo(const QString &path) { m_meminfo = path; }
    /* How often a build waiting for memory looks again */
    void setMemoryPoll(int ms);

    /* A script runs, or the build waits for memory */
    bool isRunning() const { return m_running; }
    /* The packages that are out of date, then the medium */
    void start();
    /* These steps (packages, "medium"), in this order */
    void start(const QStringList &steps);
    /* Stops the script and what it runs (the whole process group; the
       script removes its container), or the wait */
    void cancel();
    /*
     * The media the VMs install from (GuestTools::medium() of each release)
     * looked at again: mediumChanged() if one is another than the one seen
     * last.  A build of its own does it; the app, when it comes back in
     * front, for a medium made by hand meanwhile (guest/build-medium.sh).
     */
    void checkMedium();

    /* Waiting for memory before a heavy package */
    bool isWaiting() const;
    /* Then: what is free, and what the package needs (its cap, and what
       must stay free for the host) */
    qint64 availableMiB() const { return m_available; }
    qint64 neededMiB() const { return m_needed; }
    /* Goes on without waiting for it */
    void proceed();

    /* Of the build running, or of the last one */
    QString log() const { return m_log; }
    QList<Step> steps() const { return m_plan; }
    /* 1-based; 0 before the first */
    int step() const { return m_index + 1; }
    QString stepText() const { return m_index >= 0 ? m_plan.value(m_index).text : QString(); }
    /* What the step does now: "installing the build dependencies", "compiling" */
    QString phase() const { return m_phase; }
    /* The step compiles (rpmbuild's %build), its progress the compiler's */
    bool isCompiling() const { return m_counting == Counting::Compile; }
    /* "step 2 of 4: building Mesa 26.2.3 (compiling, 35%)", the phase's
       percent only with @percent; "starting" before the first step */
    QString progressText(bool percent = true) const;
    /* The phase's progress; total 0 when unknown */
    int progressDone() const { return m_done; }
    int progressTotal() const { return m_total; }
    /* What is missing for the build, and the command installing it */
    QStringList missingCommands() const { return m_missing; }
    QString missingInstall() const { return m_install; }
    QStringList warnings() const { return m_warnings; }
    /* The last build ended with Stop */
    bool wasStopped() const { return m_stopped; }
    /* Why the last build failed; empty if it ended well or was stopped */
    QString error() const { return m_failure; }

signals:
    void started();
    void stepStarted(int step, int total, const QString &text);
    void phaseChanged(const QString &text);
    /* The output, as it comes */
    void output(const QString &text);
    /* Of the phase: ninja's [done/total], make's percents, dnf's counts */
    void progress(int done, int total);
    /* It waits for memory, or no longer does, or what is free changed */
    void waitingChanged();
    /* @error is empty on success */
    void finished(const QString &error);
    /* After a build that ended well: a new medium */
    void built();
    /* A medium is another than the one seen last (checkMedium()), or gone */
    void mediumChanged();
    /* A package of a step is there: built, the build before it brought back
       (@restored), or vitrine's published build of its inputs downloaded
       (@downloaded: guest/published.sh) */
    void packageDone(const QString &package, bool restored, bool downloaded);

private:
    enum class Counting { None, Dnf, Compile };

    void begin(const QList<Step> &plan);
    void next();
    void checkMemory();
    void run();
    void readOutput();
    void handleLine(const QString &line);
    void setPhase(const QString &text, Counting counting);
    void signalGroup(int signal);
    void stepDone(int code, bool crashed);
    void finish(const QString &error, bool stopped = false);
    void append(const QString &text);

    QString m_guestDir;
    QString m_release;
    QString m_runRelease;
    QString m_rpmsDir;
    QString m_cacheDir;
    QString m_image;
    QString m_flatpakDir;
    QString m_flatpakCacheDir;
    QString m_meminfo;

    bool m_running = false;
    QList<Step> m_plan;
    int m_index = -1;
    QString m_guest;            // of the build running
    QProcess *m_process = nullptr;
    qint64 m_pid = 0;
    bool m_cancelled = false;
    bool m_stopped = false;
    QTimer *m_memoryTimer;
    /* The ids of the media seen last (checkMedium()), by release; empty for none */
    QHash<QString, QString> m_media;
    qint64 m_available = 0;
    qint64 m_needed = 0;
    QString m_partial;          // a line not ended yet
    QString m_log;
    QString m_phase;
    Counting m_counting = Counting::None;
    int m_done = 0;
    int m_total = 0;
    QStringList m_missing;
    QString m_install;
    QStringList m_warnings;
    QString m_error;            // the scripts' last error line
    QString m_failure;
    bool m_restored = false;    // the step's package was brought back, not built
    bool m_downloaded = false;  // the step's package was downloaded, not built
    /* the step runs guest/published.sh --no-build first: vitrine's published
       build, else status 3 and then the build (after the memory wait) */
    bool m_tryPublished = false;
};
