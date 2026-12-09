// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QStringList>

#include <functional>
#include <optional>

#include "core/argsfile.h"

class GpuContexts;
class QLocalSocket;
class QTimer;
class Vm;

/*
 * The guest tools, as VMware Tools are to VMware: what a Fedora guest needs
 * to run well in vitrine (the patched virtio-gpu driver, Mesa with native
 * context, vitrine's KWin, their settings, and an agent), from a medium
 * that guest/build-rpms.sh and guest/build-medium.sh make: a FAT image with
 * a dnf repository and the installer.
 *
 * They get into a guest the first time at its next start: the runner then
 * attaches the medium and passes the guest's systemd (256 and later) a unit
 * through SMBIOS credentials, which installs them before the desktop starts
 * and restarts the guest.  Or by hand: sudo bash .../VITRINETOOL/install.
 * Afterwards the agent, on a virtio-serial port every VM gets, says how the
 * guest is doing: tools and package versions, the driver per kernel.
 */
namespace GuestTools {

/* The medium's FAT label (11 characters at most), which the guest mounts it by */
extern const char kLabel[];
/* The agent's virtio-serial port, as the guest names it */
extern const char kPortName[];
/* Its QEMU id: VSERPORT_CHANGE tells when the guest opens and closes it */
extern const char kPortId[];

/*
 * The Fedora releases the tools are made for, the oldest first: "44", "45".
 * Each has a medium of its own (guest/build-rpms.sh and build-medium.sh
 * with FEDORA_RELEASE), which the installer checks against the guest.
 */
QStringList releases();
/* The newest of them: the tools of a guest that has not said what it runs */
QString newestRelease();

/* A medium build-medium.sh made, as its manifest describes it */
struct Medium {
    QString image;          // empty: none built
    QString mediumId;       // changes with what it installs
    QString fedora;         // the release it is for
    QString tools;          // vitrine-guest-tools' version-release
    QString mesa;           // version-release, empty if none on it
    QString kwin;
    QString kwayland;       // the one that KWin is built against
    QString kpipewire;
    QString proxy;          // the nested desktop's (wl-cross-domain-proxy)
    /* in place of the guest's while it has their version: Fedora's next
       build takes their place until the next guest tools */
    QString qtbase;         // qt6-qtbase
    QString ksvg;           // kf6-ksvg
    QString kirigami;       // kf6-kirigami
    QString mutter;         // GNOME's compositor (Fedora 45's medium)
    /* the Mesa for Flatpak apps, by runtime branch: "25.08:26.2.7 26.08:26.2.6" */
    QString flatpak;
    QStringList packages;   // name-version-release.arch
    bool isValid() const { return !image.isEmpty(); }
};

/* ~/.local/share/vitrine/guest-tools: build-medium.sh's output */
QString dataDir();
/* The medium for the Fedora release @release in dataDir(), if built */
Medium medium(const QString &release);
/* The manifest (the .json beside the image), for the image @image */
Medium parseManifest(const QByteArray &json, const QString &image);

/*
 * The system a guest runs, as it says itself: os-release's ID, VERSION_ID
 * and PRETTY_NAME, through vitrine's agent (the tools in) or QEMU's guest
 * agent, qemu-ga (guest-get-osinfo).  Not known until one of them answered.
 */
struct System {
    QString id;             // fedora, arch, kde-linux...
    QString version;        // 44; none for a rolling release
    QString name;           // Fedora Linux 44 (KDE Plasma Desktop Edition)

    bool isKnown() const { return !id.isEmpty(); }
    /* For the user: its name, else its id and version */
    QString displayName() const;
    bool operator==(const System &other) const = default;
};
/* qemu-ga's answer to guest-get-osinfo */
System parseOsInfo(const QJsonObject &info);
/* What the guest of the VM @vmId said it runs, the last time one of its
   agents answered; unknown if none ever did */
System system(const QString &vmId);
void setSystem(const QString &vmId, const System &system);
/*
 * The tools are for @system: the one place that says which systems they
 * are for, as their installer checks.  Fedora, at one of releases(), and
 * at the release of @medium when it is built.  (Arch may follow.)
 */
bool supports(const System &system, const Medium &medium);
/* Those systems, as the user reads them: "Fedora 44 and 45" */
QString supportedSystems();
/* The release of the tools for @system: its Fedora release when it is one
   of releases(); empty for another system, or one not known */
QString releaseFor(const System &system);
/* The release to build first: the newest of those @systems (the VMs' guests,
   as they said) run, else newestRelease() */
QString defaultRelease(const QList<System> &systems);
/*
 * The Fedora release an installation image names, by its file name or its
 * volume label: "45" of Fedora-Workstation-Live-45-1.6.x86_64.iso or of
 * Fedora-WS-Live-45-1-6; empty if it names none
 */
QString imageRelease(const QString &name);
/* The volume label of the ISO 9660 image @path; empty if it is none */
QString isoLabel(const QString &path);
/*
 * The release whose medium the VM of @args (in folder @vmDir) gets: what
 * its guest said it runs (@system: none for another system than those the
 * tools are for), else the Fedora release named by an installation image
 * it has (its CD/DVD drives' discs, by file name, then volume label: what
 * the VM was made from), else newestRelease()
 */
QString releaseOf(const System &system, const ArgsFile &args, const QString &vmDir = {});

/* What the runner adds to a VM's command line */
/* Its virtio-serial controller, for the agents' ports: on x86-64 and ARM
   machines with PCI */
bool hasSerialController(const ArgsFile &args, const QString &qemu);
/* The agent's port: there, unless the VM has it */
bool addsAgentPort(const ArgsFile &args, const QString &qemu);
/* The port, on the runner's virtio-serial controller vitrine-serial */
QStringList agentPortArgs(const QString &socket);
/* The medium, as a read-only virtio disk */
QStringList mediumArgs(const QString &image);
/* The unit that installs the tools at boot, and the multi-user.target
   drop-in that starts it, as SMBIOS credentials for the guest's systemd */
QStringList bootstrapArgs();
QByteArray bootstrapUnit();
QByteArray bootstrapDropIn();
/* The credentials can reach the guest: targets with SMBIOS type 11 */
bool canBootstrap(const ArgsFile &args, const QString &qemu);

/* What the next start of a VM brings, until it starts */
enum class Pending {
    None,
    Bootstrap,      // the medium and the bootstrap: installs at boot
    Medium,         // the medium only: the user installs by hand
};
Pending pending(const QString &vmId);
void setPending(const QString &vmId, Pending pending);

/*
 * What the VM's own screen - the virtio-gpu card's: the console's Screen
 * view for the nested desktop - shows, as the agent says (protocol 3, in its
 * status and at each change): a login screen, the text console, or neither
 * (nothing new there: the guest's console on QEMU's VGA, the Boot view, or
 * a boot splash).  Unknown: an older agent, which does not say.
 */
enum class Screen { Unknown, Nothing, Console, Login };
Screen parseScreen(const QJsonValue &value);

/* What the agent reports (its status object) */
struct Kernel {
    QString version;
    bool headers = false;
    QString driver;         // DKMS: installed, built, missing, no-headers
};
/* What the tools hold at a version that Fedora's repositories have moved
   past, as the agent found it (once a day): KDE Frameworks 6.31.0, 6.32.0 */
struct Held {
    QString what;           // KDE Frameworks, Plasma, Qt
    QString held;
    QString fedora;
};
struct Report {
    QString tools;          // vitrine-guest-tools' version-release; empty if not installed
    QString agent;
    System os;
    QString kernel;
    QList<Kernel> kernels;
    std::optional<bool> secureBoot;     // none without UEFI
    QHash<QString, QString> desktops;   // kde: 6.7.5
    bool driverPresent = true;          // a virtio GPU in the VM (older agents: assumed)
    bool driverLoaded = false;
    bool driverPatched = false;
    QString taint;
    QHash<QString, QString> driverParams;
    QStringList capsets;                // offered by the host: virgl, venus, drm...
    QHash<QString, QString> packages;   // name: version-release
    bool kwinPatched = false;
    /* Of qt6-qtbase, kf6-ksvg, kf6-kirigami and mutter, those installed:
       vitrine's build, or the guest's own (Fedora's next build, which is no
       fault) */
    QHash<QString, bool> vitrineBuilds;
    /* Fedora ahead of what the tools hold; empty from an older agent */
    QList<Held> fedoraNewer;
    QString preempt;
    bool rebootNeeded = false;
    bool installing = false;
    QString installedMedium;            // the medium id of the last install
    /* The installer's last run, recorded in the guest: the host does not hear
       the bootstrap's when the installed agent holds the port */
    QString lastMedium;
    std::optional<bool> lastOk;
    QString lastError;
    /* The install vitrine asked for at this boot: waiting, running, done,
       failed; empty when none was asked for (or an older agent) */
    QString bootstrap;
    Screen screen = Screen::Unknown;
};
Report parseReport(const QJsonObject &status);

/* The protocol of agents that answer "stats" (the guest's own counters) */
extern const int kStatsProtocol;

/* A line of the agent */
struct Message {
    enum class Type { Invalid, Hello, Status, Progress, Result, Error, Stats, Screen };
    Type type = Type::Invalid;
    qint64 id = -1;
    int protocol = 0;
    Report report;          // Hello, Status
    QString step;           // Progress
    int current = 0;
    int total = 0;
    QString command;        // Result
    bool ok = false;
    QString error;          // Result, Error
    bool rebootNeeded = false;
    QJsonObject stats;      // Stats: the guest's counters (VmStats::parseGuestCounters)
    GuestTools::Screen screen = GuestTools::Screen::Unknown;   // Screen: what it shows now
};
Message parseMessage(const QByteArray &line);
/* A command line for the agent: status, stats, install-from-medium, request-reboot, shutdown */
QByteArray commandLine(const QString &command, qint64 id);

/* How the guest is doing, for the banner (MesaNotActive comes from QEMU,
   not evaluate()) */
enum class State {
    Unknown,            // not running, or not told yet
    NotInstalled,       // no agent answered
    Pending,            // installs at the next start
    Installing,
    Failed,             // the last install failed
    RebootNeeded,
    DriverNotActive,    // tools in, the stock virtio-gpu driver runs
    MesaNotActive,      // tools in, the guest draws through virgl (from QEMU's counts)
    KwinMismatch,       // tools in, vitrine's KWin with a Plasma it is not built for
    UpdateAvailable,
    Installed,
    Unsupported,        // a guest the tools are not for
};
struct Inputs {
    bool running = false;
    Pending pending = Pending::None;
    bool bootstrapRun = false;      // this run started with the bootstrap
    bool bootstrapExpired = false;  // ... long ago: an older agent did not say
    bool agentSeen = false;         // a hello since the guest booted
    bool waited = false;            // long enough without one
    bool installing = false;
    bool failed = false;
    Report report;
    Medium medium;
    /* What the last run of the VM showed, for while it is off: NotInstalled,
       Installed (with the tools' version-release), or Unknown */
    State remembered = State::Unknown;
    QString rememberedTools;
};
State evaluate(const Inputs &in);
/* Whether two version-releases of the tools are one build: vitrine's package
   repository publishes a medium's builds with .vpN after the release */
bool sameTools(const QString &a, const QString &b);
/*
 * The VM's own screen shows something to look at - the guest's login
 * screen or its console - as its agent says.  An older agent does not say:
 * the guest's system runs with the tools in and nothing installing, so its
 * login screen comes, on its own screen in a nested-desktop boot.  False
 * while no agent answered since the guest booted.
 */
bool screenShown(const Inputs &in);
/* Why the stock driver runs, from the report */
QString driverProblem(const Report &report);
/* vitrine's KWin of the tools runs with a Plasma it is not built for: Fedora
   updated Plasma around it (6.8.2 around the tools' 6.7.5, 2026-11-01) */
bool kwinMismatch(const Report &report);
/*
 * The guest's flips wait for the host to give back the buffer shown before:
 * its driver's blob_flush_fence is 1 (any compositor), or unknown.  Not with
 * 3, vitrine's KWin's: the release goes on the buffer as a fence instead,
 * which that KWin waits for before it draws into the buffer again.
 */
bool flipsWaitForRelease(const Report &report);
/* The installer's error from its output (the agent's result) or its record */
QString failureReason(const QString &output);

}

/*
 * The guest tools of one VM while it runs: connects to its agent's socket,
 * keeps the agent's report, and tells the state.
 */
class GuestToolsMonitor : public QObject
{
    Q_OBJECT

public:
    /* The one of @vm, made on first use (a child of it) */
    static GuestToolsMonitor *of(Vm *vm);

    GuestTools::State state() const;
    GuestTools::Inputs inputs() const { return m_in; }
    const GuestTools::Report &report() const { return m_in.report; }
    /* What the guest runs, as its agents said last, at this run or an
       earlier one (GuestTools::system()) */
    GuestTools::System system() const { return m_system; }
    /* The Fedora release whose tools the VM gets (GuestTools::releaseOf()):
       its guest's, else that of what the VM was made from, else the newest;
       empty for a guest the tools are not for */
    QString release() const;
    /* That release's medium, if built */
    GuestTools::Medium medium() const { return m_in.medium; }
    /*
     * The guest is known to run a system the tools are for
     * (GuestTools::supports()), or known to run another: neither while
     * none of its agents ever said
     */
    bool supported() const;
    bool unsupported() const;
    /* The agent answered since the guest booted */
    bool hasAgent() const { return m_in.agentSeen; }
    /* The VM's own screen shows the guest's login screen or console, as the
       agent says (GuestTools::screenShown()) */
    bool screenShown() const { return GuestTools::screenShown(m_in); }
    /* While installing: the installer's step */
    QString step() const { return m_step; }
    int stepCurrent() const { return m_current; }
    int stepTotal() const { return m_total; }
    /* Why the last install failed */
    QString error() const { return m_error; }
    /* The banner's text (rich text) for the state, empty when nothing to say */
    QString text() const;

    void requestStatus();
    /*
     * The agent answers "stats" (protocol 2 and later): the guest's network
     * counters and memory, for the status bar.  requestStats() asks for
     * them, one request at a time; statsReceived() brings them.
     */
    bool reportsStats() const;
    void requestStats();
    /* The protocol of the agent's hello since the guest started, 0 if none */
    int agentProtocol() const { return m_in.agentSeen ? m_protocol : 0; }
    /* The agent installs from the medium attached to the VM */
    void installFromMedium();
    /* The agent restarts the guest */
    void requestReboot();
    /* The next start brings the medium and the bootstrap, or the medium only */
    void setPending(GuestTools::Pending pending);

signals:
    void changed();
    void installFinished(bool ok, const QString &error, bool rebootNeeded);
    /* The agent's answer to a command: install-from-medium, request-reboot, shutdown */
    void commandFinished(const QString &command, bool ok, const QString &error);
    /* The agent's answer to requestStats(), without changed() */
    void statsReceived(const QJsonObject &stats);

private:
    explicit GuestToolsMonitor(Vm *vm);
    void runnerChanged();
    void connectSocket();
    void read();
    void handle(const GuestTools::Message &m);
    void qmpEvent(const QString &name, const QJsonObject &data);
    void guestRestarted();
    /* The id the command went with */
    qint64 send(const QString &command);
    /* The guest restarted or stopped: its agent's protocol is no longer known */
    void agentGone();
    /* The runner's shutdown handler: the agent powers the guest off at once;
       @answer says whether it took the request */
    bool shutDownThroughAgent(const std::function<void(bool took)> &answer);
    void answerShutdown(bool took);
    /* What this run showed, for while the VM is off */
    void remember();
    /* What an agent said the guest runs, kept for the VM: true if it changed */
    bool setSystem(const GuestTools::System &system);
    /* The medium of release() in m_in, as it is now */
    void updateMedium();

    Vm *m_vm;
    GuestTools::System m_system;
    QLocalSocket *m_socket;
    QTimer *m_retry;
    QTimer *m_grace;
    /* the guest's 3D contexts in QEMU (x-drm-contexts, x-virgl-contexts) */
    GpuContexts *m_contexts;
    QTimer *m_poll;
    GuestTools::Inputs m_in;
    /* this run started here, with what was pending then */
    bool m_started = false;
    GuestTools::Pending m_startPending = GuestTools::Pending::None;
    QByteArray m_buffer;
    QString m_step;
    int m_current = 0;
    int m_total = 0;
    QString m_error;
    qint64 m_nextId = 1;
    int m_polls = 0;
    /* the next way, if the agent does not answer the shutdown */
    QTimer *m_shutdownFallback;
    std::function<void(bool took)> m_shutdownAnswer;
    /* an install asked for in this run (setPending()), over the tools the
       guest has: a report of those does not take it back */
    bool m_pendingAsked = false;
    /* how long an older agent's report is taken as before the bootstrap */
    QTimer *m_bootstrapTimer;
    /* the hello's protocol, 0 until one came; kept while the socket is
       connected again, as the agent is the same until the guest restarts */
    int m_protocol = 0;
    /* the stats asked and not answered yet, and when */
    qint64 m_statsId = -1;
    QElapsedTimer m_statsAsked;
    /* the agent answered stats with an error: not asked again until its next hello */
    bool m_statsRefused = false;
};
