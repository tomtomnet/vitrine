// SPDX-License-Identifier: GPL-2.0-or-later
#include "vmrunner.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>

#include <algorithm>
#include <csignal>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#include "core/firmwarefiles.h"
#include "core/guestagent.h"
#include "core/guestshutdown.h"
#include "core/guesttools.h"
#include "core/hostgpus.h"
#include "core/hostkvm.h"
#include "core/nesteddesktop.h"
#include "core/paths.h"
#include "core/qemuinfo.h"
#include "core/qmpclient.h"
#include "core/stackbuilder.h"
#include "core/vmconfig.h"
#include "core/vmhardware.h"
#include "core/waylandsandbox.h"

static const int kPollMs = 50;
/* virtiofsd opening its socket */
static const int kHelperTimeoutMs = 10000;
/*
 * QEMU quitting before SIGTERM, then ending after it before the user is
 * asked; twice that for QEMU exiting once its QMP socket closed (its disks
 * closed already)
 */
static const int kQuitTimeoutMs = 5000;
/* The guest waiting for its screen at most (VmRunner::waitsForDisplay) */
static int displayWaitMs = 5000;
/* A nested desktop's guest that stalls in its shutdown: QEMU quits after this */
static const int kShutdownStallMs = 5 * 60 * 1000;

/* A live process, not a zombie */
static bool alive(qint64 pid)
{
    QFile stat(QString("/proc/%1/stat").arg(pid));

    if (pid <= 0 || !stat.open(QIODevice::ReadOnly)) {
        return false;
    }
    /* pid (comm) state ...: comm may hold spaces and parentheses */
    const QByteArray line = stat.readAll();
    const qsizetype paren = line.lastIndexOf(')');
    if (paren < 0 || paren + 2 >= line.size()) {
        return false;
    }
    return line[paren + 2] != 'Z' && line[paren + 2] != 'X';
}

static QStringList cmdline(qint64 pid)
{
    QFile f(QString("/proc/%1/cmdline").arg(pid));
    QStringList args;

    if (!f.open(QIODevice::ReadOnly)) {
        return args;
    }
    for (const QByteArray &arg : f.readAll().split('\0')) {
        args << QString::fromLocal8Bit(arg);
    }
    return args;
}

/* Signals @pid only if it is the process whose arguments include @marker,
   not one that got its pid since */
static void signalIfOurs(qint64 pid, const QString &marker, int sig)
{
    if (alive(pid) && cmdline(pid).contains(marker)) {
        ::kill(pid_t(pid), sig);
    }
}

/* The port of the guest agent the manager adds, for mounting the shares */
static const char kAgentPort[] = "vitrine-ga-port";

/*
 * sh -c SCRIPT TAG DIR OPTIONS TAG-AS-IN-MOUNTINFO DIR-AS-IN-FSTAB, as root
 * in the guest: mounts a shared folder where asked, unless the guest has
 * mounted it already, as systemd does at boot from the fstab.extra
 * credential.  Ends with kConfined when SELinux keeps qemu-ga from
 * mounting, as on Fedora: its commands may neither run mount nor make
 * folders in /mnt.  Before that, kTaken and what it found when the guest
 * mounts something of its own on that folder, in place of systemd's unit
 * from the credential: a unit file of the same name in /etc/systemd/system,
 * which comes before the generated one (2026-10-30, a VM with one for an
 * old share's tag), or an /etc/fstab line, which the generator reads first.
 * The confined agent may list that folder (a glob; test -e is refused) and
 * read /etc/fstab, but not read a unit or ask systemctl.
 */
static const int kConfined = 77;     // the script's exit 77
static const int kTaken = 78;        // exit 78, "unit PATH" or "fstab SOURCE" on stdout
static const char kMount[] =
    "umask 022\n"
    "while read -r line; do\n"
    "    case $line in *\" - virtiofs $3 \"*) exit 0 ;; esac\n"
    "done </proc/self/mountinfo\n"
    "mkdir -p \"$1\" && mount -t virtiofs -o \"$2\" \"$0\" \"$1\" && exit 0\n"
    "grep -qs qemu_ga_t /proc/self/attr/current || exit 1\n"
    "unit=$(systemd-escape --path --suffix=mount \"$1\" 2>/dev/null)\n"
    "for f in /etc/systemd/system/*.mount; do\n"
    "    [ -n \"$unit\" ] && [ \"${f##*/}\" = \"$unit\" ] && echo \"unit $f\" && exit 78\n"
    "done\n"
    "while read -r what where rest; do\n"
    "    case $what in \"\"|\\#*) continue ;; esac\n"
    "    [ \"$where\" = \"$4\" ] && [ \"$what\" != \"$3\" ] && echo \"fstab $what\" && exit 78\n"
    "done </etc/fstab\n"
    "exit 77\n";

/* The shares the guest mounts at start */
static QList<VmConfig::Share> sharesToMount(const ArgsFile &args)
{
    QList<VmConfig::Share> list;

    for (const VmConfig::Share &s : VmConfig::shares(args)) {
        if (!s.mount.isEmpty()) {
            list << s;
        }
    }
    return list;
}

/*
 * The port of QEMU's guest agent, qemu-ga, which most Linux guests run
 * (Fedora installs it in VMs): it mounts the shares the guest did not, on
 * any target (their virtiofs devices need PCI too), and Shut Down asks it
 * before the power button (GuestShutdown), where the target has the guest
 * tools' controller.  Not when the VM has a port of its own, which the
 * manager cannot share.
 */
static bool addsAgent(const ArgsFile &args, const QString &qemu)
{
    return (!sharesToMount(args).isEmpty() || GuestTools::hasSerialController(args, qemu)) &&
           !args.toText().contains("org.qemu.guest_agent.0");
}

/*
 * qemu-ga's port of the VM's own, which Shut Down can still ask the guest
 * agent through: the socket QEMU listens on for its chardev (a relative
 * path in the VM's folder @dir, where QEMU runs), the chardev's id, and the
 * port's own id, if it has one (VSERPORT_CHANGE tells by it when the guest
 * opens the port).  None when the chardev is no socket QEMU listens on.
 */
struct OwnAgent {
    QString socket;
    QString chardev;
    QString port;
};
static OwnAgent ownAgentSocket(const ArgsFile &args, const QString &dir)
{
    QString chardev, id;

    for (int i : args.indexesOf("device")) {
        const OptionValue port = args.valueAt(i);
        if (port.implied() == "virtserialport" && port.get("name") == "org.qemu.guest_agent.0") {
            chardev = port.get("chardev");
            id = port.get("id");
        }
    }
    for (int i : args.indexesOf("chardev")) {
        const OptionValue c = args.valueAt(i);
        if (!chardev.isEmpty() && c.get("id") == chardev && c.implied() == "socket" &&
            !c.get("path").isEmpty() && c.has("server") && c.flag("server", true)) {
            return {QDir(dir).absoluteFilePath(c.get("path")), chardev, id};
        }
    }
    return {};
}

/* As fstab and /proc/self/mountinfo write spaces and the like: \040 */
static QString mountEscape(QString s)
{
    return s.replace('\\', "\\134").replace(' ', "\\040").replace('\t', "\\011")
        .replace('\n', "\\012");
}

static QString fstabLine(const VmConfig::Share &s)
{
    return QString("%1 %2 virtiofs %3 0 0")
        .arg(mountEscape(s.tag), mountEscape(s.mount), s.readonly ? "ro,nofail" : "nofail");
}

/*
 * QEMU starts paused (-S) until the screen of the VM is set: a VM shown in
 * vitrine's window, unless its own arguments start it paused or wait for
 * an incoming migration, which would then stay paused
 */
static bool pausedForDisplay(const ArgsFile &args)
{
    return VmConfig::screen(args) == VmConfig::Screen::Embedded && args.indexOf("S") < 0 &&
           args.indexOf("incoming") < 0;
}

/* The QEMU of the VM's #qemu directive, else the one in the preferences */
static QString qemuFor(const ArgsFile &args)
{
    const QString own = VmConfig::qemuBinary(args);
    return own.isEmpty() ? Paths::qemuBinary() : own;
}

/*
 * The mounts for systemd in the guest, 254 and later, which reads them from
 * SMBIOS at boot and mounts them as if they were in /etc/fstab: they need
 * no guest agent, and SELinux lets systemd mount.  Only targets with
 * -smbios get them; a QEMU named otherwise, like qemu-kvm, is taken for
 * one of the host's architecture.
 */
static QString fstabExtra(const ArgsFile &args, const QString &qemu)
{
    static const QRegularExpression target("^qemu-system-([a-z0-9_]+)");
    static const QStringList smbios{"x86_64", "i386",    "aarch64",    "arm",
                                    "riscv64", "riscv32", "loongarch64"};
    const QRegularExpressionMatch m = target.match(QFileInfo(qemu).fileName());
    QString lines;

    /* a credential of its own; isapc refuses type 11, and has no PCI for virtiofs */
    if (!smbios.contains(m.hasMatch() ? m.captured(1) : Paths::hostArch()) ||
        args.toText().contains("fstab.extra") || VmConfig::machineType(args) == "isapc") {
        return {};
    }
    for (const VmConfig::Share &s : sharesToMount(args)) {
        lines += fstabLine(s) + '\n';
    }
    return lines;
}

/*
 * The properties -global sets, of any driver, with their values:
 * DRIVER.PROPERTY=VALUE (split at the first dot, as QEMU does) or
 * driver=DRIVER,property=PROPERTY,value=VALUE
 */
static QList<std::pair<QString, QString>> globalProperties(const ArgsFile &args)
{
    QList<std::pair<QString, QString>> out;

    for (int i : args.indexesOf("global")) {
        const OptionValue g = args.valueAt(i);
        if (g.has("property")) {
            out.append({g.get("property"), g.get("value")});
        } else if (!g.items().isEmpty()) {
            out.append({g.items().first().key.section('.', 1), g.items().first().value});
        }
    }
    return out;
}

/*
 * The GPU of @gpus a rutabaga card of @args renders on: its x-render-node,
 * the card line's, else -global's (QEMU applies -global first: the line's
 * wins), else the one virglrenderer takes by itself
 */
static std::optional<HostGpu> rutabagaGpu(const ArgsFile &args, const QList<HostGpu> &gpus)
{
    if (const QString node = NestedDesktop::renderNode(args); !node.isEmpty()) {
        return HostGpus::find(gpus, node);
    }
    for (const auto &[property, value] : globalProperties(args)) {
        if (property == "x-render-node") {
            return HostGpus::find(gpus, value);
        }
    }
    return HostGpus::rendererChoice(gpus);
}

/* KEY=on, or KEY alone, which QEMU takes for on */
static bool isOn(const OptionValue &v, const QString &key)
{
    for (const OptionValue::Item &item : v.items()) {
        if (item.bare && item.key == key) {
            return true;
        }
    }
    return v.flag(key);
}

/* A D-Bus display with OpenGL: -display dbus,gl=on (or core, es) */
static bool isGlDbusDisplay(const OptionValue &v)
{
    return v.implied() == "dbus" &&
           (isOn(v, "gl") || v.get("gl") == "core" || v.get("gl") == "es");
}

static QString shellQuote(const QStringList &args)
{
    static const QRegularExpression plain("^[A-Za-z0-9_@%+=:,./-]+$");
    QStringList out;

    for (const QString &arg : args) {
        out << (plain.match(arg).hasMatch()
                    ? arg : "'" + QString(arg).replace("'", "'\\''") + "'");
    }
    return out.join(' ');
}

struct VmRunner::Private
{
    enum class Phase {
        Idle,       // stopped, or running with QMP ready
        Helpers,    // waiting for the sockets of virtiofsd
        Devices,    // waiting for its PCI (and USB) devices to be made ready (setDevicePreparer)
        Qemu,       // waiting for QMP
        Attach,     // connecting to a QEMU started earlier
        Exiting,    // QMP closed, waiting for QEMU to end
    };
    struct Helper {
        qint64 pid;
        QString marker;
    };

    VmRunner *q;
    QString id;
    QString dir;
    State state = State::Stopped;
    Phase phase = Phase::Idle;
    QString error;
    QString busy;               // why it may not start now
    QmpClient *qmp;
    QTimer *poll;
    QTimer *killTimer;
    QElapsedTimer clock;
    ArgsFile args;              // of the run being started
    /*
     * The QEMU of the run and its command line, made once at start: the
     * preferences or `current` may change while virtiofsd starts, and the
     * log must tell what runs
     */
    QString qemu;
    QStringList command;
    bool embedded = false;      // its screen in vitrine's window: displaySocket()
    /* the nested desktop: where it shows, the socket QEMU's cross-domain
       connects to, and the sandbox socket's pipe end QEMU inherits at launch */
    NestedDesktop::Mode nested = NestedDesktop::Mode::Off;
    QString nestedSocket;
    int sandboxFd = -1;
    std::function<bool(const QString &, QString *)> nestedHost;
    DevicePreparer devicePreparer;
    quint64 devicesAsked = 0;   // the preparer's requests, the answer of the last counts
    StartCheck startCheck;
    bool refusedByCheck = false;    // the last start() refused by it
    qint64 pid = 0;             // QEMU
    QList<Helper> helpers;      // virtiofsd started for this run
    GuestAgent *agent = nullptr;    // asking what the guest runs, mounting the shares
    GuestShutdown *shutdown;        // powerdown()'s ways
    bool guestAgentPort = false;    // the run has qemu-ga's port, agentPath()
    QString guestAgentSocket;       // qemu-ga's port Shut Down uses: its socket
    QString guestAgentChardev;      // and its chardev
    QString guestAgentPortId;       // and the port's id, empty if it has none
    bool connecting = false;
    bool heldForDisplay = false;    // started paused (-S) for its screen
    bool waitingForDisplay = false; // and waiting for it now: waitsForDisplay()
    QTimer *displayTimer;
    bool suspended = false;     // Paused by the guest's own suspend (S3)
    bool stopRequested = false; // the end of the run is no failure
    bool forceRequested = false; // forceOff() was used in this run
    bool shutdownAsked = false; // powerdown() was used in this run
    QTimer *stallTimer;         // the guest's shutdown stalls: the last resort
    int stallTimeoutMs = kShutdownStallMs;
    /* forceOff()'s steps: 0 none, 1 SIGTERM sent, 2 notResponding() said */
    int killStep = 0;
    int quitTimeoutMs = kQuitTimeoutMs;

    QString runDir() const;
    QString qmpPath() const { return runDir() + "/qmp.sock"; }
    QString pidPath() const { return runDir() + "/qemu.pid"; }
    QString sharePath(qsizetype i) const { return runDir() + QString("/fs%1.sock").arg(i); }
    QString agentPath() const { return runDir() + "/qga.sock"; }
    QString toolsAgentPath() const { return runDir() + "/agent.sock"; }
    QString displayPath() const { return runDir() + "/display.sock"; }
    /* the nested desktop's socket: vitrine's (vmview), or the compositor's sandbox one */
    QString nestedPath() const { return runDir() + "/nested.sock"; }
    QString sandboxPath() const { return runDir() + "/wayland.sock"; }
    /* this run's socket for the nested desktop, else what start() makes for @mode */
    QString nestedSocketFor(NestedDesktop::Mode mode) const;
    void closeSandbox();
    /* the run's arguments, kept for the next manager's attach() */
    QString argsPath() const { return runDir() + "/run.args"; }
    QString qmpArg() const;
    QString displayArg() const;
    /* qemu-ga's chardev, on agentPath() */
    QString guestAgentArg() const;
    /* qemu-ga's port, with its chardev, on the virtio-serial controller @controller */
    QStringList guestAgentPortArgs(const QString &controller) const;
    /* Shut Down through qemu-ga: on the runner's port, or the VM's own */
    void useGuestAgent();
    /* the guest opened qemu-ga's port: its qemu-ga runs */
    void guestAgentOpen(const std::function<void(bool open)> &answer);
    /* @problems: the cards whose properties could not be read, for the log */
    QStringList commandLine(const ArgsFile &args, const QString &qemu,
                            QStringList *problems = nullptr) const;
    QString logPath() const { return dir + "/qemu.log"; }
    QString logTail(bool qemuErrors = true) const;
    qint64 runningPid() const;
    void removeRuntimeFiles() const;
    bool launch(const QString &program, const QStringList &arguments, qint64 *pid,
                QString *error, const QStringList &environment = {}) const;

    void setState(State s);
    void setSuspended(bool on);
    void fail(const QString &message);
    void cleanup();
    /* its PCI devices made ready first, if it passes some through */
    void prepareDevices();
    void launchQemu();
    void tick();
    void escalate();
    void qmpReady();
    void qmpFailed();
    void qmpClosed();
    void exited();
    void waitForDisplay();
    void endDisplayWait(bool timedOut);
    void event(const QString &name, const QJsonObject &data);
    /* QEMU quits: the guest it was asked to shut down panicked or stalls */
    void endStuckShutdown(const QString &why);
    /*
     * qemu-ga came up: what the guest runs (guestOsInfo()), then, with
     * @mount, the shares the guest did not mount, on the same connection:
     * qemu-ga's socket takes one client at a time
     */
    void guestAgentUp(bool mount);
    void mountNext(QList<VmConfig::Share> shares, QStringList mounted, QStringList problems);
    void endMounts(const QStringList &mounted, const QStringList &problems);
    void dropAgent();
    QmpClient::Callback reportErrors(const QString &command);
};

QString VmRunner::Private::runDir() const
{
    /* sun_path holds 107 bytes: leave room for the socket names */
    if ((Paths::runtimeDir() + '/' + id).toLocal8Bit().size() > 88) {
        return Paths::vmRuntimeDir(QString::fromLatin1(
            QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex().left(16)));
    }
    return Paths::vmRuntimeDir(id);
}

QString VmRunner::Private::qmpArg() const
{
    return QString("unix:%1,server=on,wait=off").arg(OptionValue::escape(qmpPath()));
}

/* The display's monitor, which only an embedded screen's run has */
QString VmRunner::Private::displayArg() const
{
    return QString("unix:%1,server=on,wait=off").arg(OptionValue::escape(displayPath()));
}

QString VmRunner::Private::guestAgentArg() const
{
    return QString("socket,id=vitrine-ga,path=%1,server=on,wait=off")
        .arg(OptionValue::escape(agentPath()));
}

QStringList VmRunner::Private::guestAgentPortArgs(const QString &controller) const
{
    return {"-chardev", guestAgentArg(),
            "-device", QString("virtio-serial-pci,id=%1").arg(controller),
            "-device", QString("virtserialport,bus=%1.0,chardev=vitrine-ga,"
                               "name=org.qemu.guest_agent.0,id=%2").arg(controller, kAgentPort)};
}

QString VmRunner::Private::nestedSocketFor(NestedDesktop::Mode mode) const
{
    if (!nestedSocket.isEmpty()) {
        return nestedSocket;
    }
    return mode == NestedDesktop::Mode::Integrated ? nestedPath() : sandboxPath();
}

void VmRunner::Private::closeSandbox()
{
    if (sandboxFd >= 0) {
        close(std::exchange(sandboxFd, -1));
    }
}

void VmRunner::Private::useGuestAgent()
{
    const OwnAgent own = ownAgentSocket(args, dir);

    guestAgentSocket = guestAgentPort ? agentPath() : own.socket;
    guestAgentChardev = guestAgentPort ? "vitrine-ga" : own.chardev;
    guestAgentPortId = guestAgentPort ? kAgentPort : own.socket.isEmpty() ? QString() : own.port;
    shutdown->setGuestAgent(guestAgentSocket,
                            [this](const auto &answer) { guestAgentOpen(answer); });
}

void VmRunner::Private::guestAgentOpen(const std::function<void(bool open)> &answer)
{
    if (!qmp->isReady()) {
        answer(true);
        return;
    }
    /* frontend-open: the port's state in the guest; unknown, qemu-ga is tried,
       but not through a QEMU whose monitor just closed: it is going away */
    qmp->execute("query-chardev", {},
                 [this, answer, label = guestAgentChardev](const QJsonValue &result,
                                                           const QString &error) {
        if (!error.isEmpty()) {
            answer(qmp->isReady());
            return;
        }
        for (const QJsonValue &chardev : result.toArray()) {
            if (chardev["label"].toString() == label) {
                answer(chardev["frontend-open"].toBool(true));
                return;
            }
        }
        answer(true);
    });
}

/*
 * The last lines of the log: with @qemuErrors, QEMU's error messages if it
 * printed some ("qemu-system-x86_64: ...", "qemu: ..."), else its other
 * lines rather than those of virtiofsd
 */
QString VmRunner::Private::logTail(bool qemuErrors) const
{
    static const QRegularExpression qemuMessage("^qemu[\\w.-]*:");
    QFile f(logPath());
    QStringList lines, errors, own;

    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    if (f.size() > 16384) {
        f.seek(f.size() - 16384);
    }
    const QString prefix = QFileInfo(qemu.isEmpty() ? qemuFor(args) : qemu).fileName() + ':';
    for (const QString &line : QString::fromUtf8(f.readAll()).split('\n')) {
        const QString t = line.trimmed();
        if (t.isEmpty() || t.startsWith("vitrine:")) {
            continue;
        }
        lines << t;
        /* not QEMU's notes, such as "info: virtio-gpu-rutabaga: rendering on ..." */
        if ((t.startsWith(prefix) || qemuMessage.match(t).hasMatch()) && !t.contains(": info: ")) {
            errors << t;
        }
        /* [2026-09-25T06:16:39Z WARN  virtiofsd::limits] ... */
        if (!(t.startsWith('[') && t.contains(" virtiofsd"))) {
            own << t;
        }
    }
    const QStringList &pick = !qemuErrors ? lines
                              : !errors.isEmpty() ? errors
                              : !own.isEmpty() ? own : lines;
    return pick.mid(qMax<qsizetype>(0, pick.size() - 5)).join('\n');
}

/* The QEMU of this VM from an earlier run, if it still runs */
qint64 VmRunner::Private::runningPid() const
{
    QFile f(pidPath());

    if (!f.open(QIODevice::ReadOnly)) {
        return 0;
    }
    const qint64 found = f.readAll().trimmed().toLongLong();
    return alive(found) && cmdline(found).contains(qmpArg()) ? found : 0;
}

void VmRunner::Private::removeRuntimeFiles() const
{
    QDir rt(runDir());

    for (const QString &name : rt.entryList({"qmp.sock", "qemu.pid", "fs*.sock*", "qga.sock",
                                             "display.sock", "agent.sock", "run.args",
                                             "nested.sock", "wayland.sock"},
                                            QDir::AllEntries | QDir::System |
                                                QDir::Hidden)) {
        rt.remove(name);
    }
    QDir().rmdir(rt.path());
}

bool VmRunner::Private::launch(const QString &program, const QStringList &arguments,
                               qint64 *pid, QString *error,
                               const QStringList &environment) const
{
    QProcess p;

    if (!environment.isEmpty()) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const QString &var : environment) {
            const qsizetype eq = var.indexOf('=');
            env.insert(var.left(eq), var.mid(eq + 1));
        }
        p.setProcessEnvironment(env);
    }
    p.setProgram(program);
    p.setArguments(arguments);
    p.setWorkingDirectory(dir);
    p.setStandardInputFile(QProcess::nullDevice());
    p.setStandardOutputFile(logPath(), QIODevice::Append);
    p.setStandardErrorFile(logPath(), QIODevice::Append);
    if (!p.startDetached(pid)) {
        *error = VmRunner::tr("Cannot run %1: %2").arg(program, p.errorString());
        return false;
    }
    return true;
}

void VmRunner::Private::setState(State s)
{
    if (state != s) {
        state = s;
        emit q->stateChanged(s);
    }
}

void VmRunner::Private::setSuspended(bool on)
{
    if (suspended != on) {
        suspended = on;
        emit q->suspendedChanged(on);
    }
}

void VmRunner::Private::fail(const QString &message)
{
    cleanup();
    error = message;
    setState(State::Stopped);
    emit q->failed(message);
}

/* The run is over: QEMU is gone, or never started */
void VmRunner::Private::cleanup()
{
    poll->stop();
    killTimer->stop();
    displayTimer->stop();
    stallTimer->stop();
    shutdownAsked = false;
    phase = Phase::Idle;
    connecting = false;
    heldForDisplay = false;
    if (std::exchange(waitingForDisplay, false)) {
        emit q->waitsForDisplayChanged(false);
    }
    suspended = false;
    /* before QMP, whose failed commands would answer the request */
    shutdown->reset();
    shutdown->setGuestAgent({});
    guestAgentPort = false;
    guestAgentSocket.clear();
    guestAgentChardev.clear();
    guestAgentPortId.clear();
    qmp->disconnectFromSocket();
    for (const Helper &h : std::as_const(helpers)) {
        signalIfOurs(h.pid, h.marker, SIGTERM);
    }
    helpers.clear();
    dropAgent();
    closeSandbox();
    nested = NestedDesktop::Mode::Off;
    nestedSocket.clear();
    pid = 0;
    removeRuntimeFiles();
}

void VmRunner::Private::prepareDevices()
{
    const QStringList addresses = VmConfig::pciPassthrough(args);
    QList<std::pair<quint16, quint16>> usb;

    for (const VmConfig::UsbId &id : VmConfig::usbPassthrough(args)) {
        usb << std::pair(id.vendor, id.product);
    }
    if ((addresses.isEmpty() && usb.isEmpty()) || !devicePreparer) {
        launchQemu();
        return;
    }
    phase = Phase::Devices;
    const quint64 asked = ++devicesAsked;
    const QPointer<VmRunner> runner(q);
    const auto done = [this, runner, asked](const QString &error) {
        /* a start that ended meanwhile (Force Off), or another one since */
        if (!runner || asked != devicesAsked || phase != Phase::Devices) {
            return;
        }
        if (!error.isEmpty()) {
            fail(error);
            return;
        }
        launchQemu();
    };
    devicePreparer(addresses, VmConfig::lockedMemoryMiB(args), usb, done);
}

void VmRunner::Private::launchQemu()
{
    QString launchError;

    /* in vitrine's window: the console listens before QEMU connects */
    if (nested == NestedDesktop::Mode::Integrated &&
        (!nestedHost || !nestedHost(nestedSocket, &launchError))) {
        fail(launchError.isEmpty()
                 ? VmRunner::tr("The nested desktop shows in Vitrine's window, which cannot "
                                "serve its socket now")
                 : launchError);
        return;
    }
    /* QEMU keeps the compositor's sandbox socket listening for as long as it runs */
    if (sandboxFd >= 0) {
        fcntl(sandboxFd, F_SETFD, 0);
    }
    const bool launched = launch(command.first(), command.mid(1), &pid, &launchError,
                                 VmRunner::environment(args));
    closeSandbox();
    if (!launched) {
        fail(launchError);
        return;
    }
    phase = Phase::Qemu;
    poll->start();
    emit q->qemuLaunched(pid);
}

void VmRunner::Private::tick()
{
    switch (phase) {
    case Phase::Helpers: {
        bool listening = true;

        for (qsizetype i = 0; i < helpers.size(); i++) {
            if (!alive(helpers[i].pid)) {
                fail(VmRunner::tr("virtiofsd stopped:\n%1").arg(logTail(false)));
                return;
            }
            listening &= QFileInfo::exists(sharePath(i));
        }
        if (listening) {
            poll->stop();
            prepareDevices();
        } else if (clock.elapsed() > kHelperTimeoutMs) {
            fail(VmRunner::tr("virtiofsd did not open its socket:\n%1").arg(logTail(false)));
        }
        break;
    }
    case Phase::Qemu: {
        QFile pidFile(pidPath());

        /* the pid file tells the right process if QEMU daemonizes */
        if (pidFile.open(QIODevice::ReadOnly)) {
            const qint64 filePid = pidFile.readAll().trimmed().toLongLong();
            if (filePid > 0) {
                pid = filePid;
            }
        }
        if (!alive(pid)) {
            if (stopRequested) {
                cleanup();
                setState(State::Stopped);
            } else {
                const QString tail = logTail();
                fail(tail.isEmpty() ? VmRunner::tr("QEMU stopped") : tail);
            }
            return;
        }
        if (!connecting && QFileInfo::exists(qmpPath())) {
            connecting = true;
            qmp->connectToSocket(qmpPath());
        }
        break;
    }
    case Phase::Exiting:
        if (!alive(pid)) {
            exited();
        } else if (forceRequested && clock.elapsed() > 2 * quitTimeoutMs && killStep < 2) {
            /*
             * Forced off, its monitor closed, and it runs on: stuck on its
             * way out, or still writing.  Not killed: the user decides.
             * Without Force Off (the guest shut down, say) it is waited
             * for, quietly: QEMU may take long to write a large disk.
             * Never Stopped while it runs: a new start would find its disks
             * locked.
             */
            killTimer->stop();
            killStep = 2;
            emit q->notResponding();
        }
        break;
    default:
        poll->stop();
        break;
    }
}

/*
 * QEMU did not quit: SIGTERM, which it takes as a request to shut down
 * (its disks flushed and closed); still there after that, the user is
 * asked.  Never SIGKILL here: what QEMU had not written yet - a qcow2
 * image's cached metadata among it - would be lost.
 */
void VmRunner::Private::escalate()
{
    if (!alive(pid)) {
        return;
    }
    if (killStep == 0) {
        killStep = 1;
        signalIfOurs(pid, qmpArg(), SIGTERM);
        killTimer->start(quitTimeoutMs);
    } else if (killStep == 1) {
        killStep = 2;
        emit q->notResponding();
    }
}

void VmRunner::Private::qmpReady()
{
    const bool found = phase == Phase::Attach;

    poll->stop();
    phase = Phase::Idle;
    connecting = false;
    qmp->execute("query-status", {}, [this](const QJsonValue &result, const QString &err) {
        if (err.isEmpty() && state != State::Stopping) {
            const QString status = result["status"].toString();
            setSuspended(status == "suspended");
            /* paused by vitrine for its screen, not yet run (also after a restart) */
            if (heldForDisplay && status == "prelaunch") {
                waitForDisplay();
                return;
            }
            heldForDisplay = false;
            setState(result["running"].toBool() ? State::Running : State::Paused);
        }
    });
    /* a guest that booted before: what it runs, if its qemu-ga is up (the
       vitrine that started it mounted the shares) */
    if (found && !guestAgentSocket.isEmpty()) {
        guestAgentOpen([this](bool open) {
            if (open && !agent) {
                guestAgentUp(false);
            }
        });
    }
}

/* Starting, until displayReady() or the time is up */
void VmRunner::Private::waitForDisplay()
{
    setState(State::Starting);
    waitingForDisplay = true;
    displayTimer->start(displayWaitMs);
    emit q->waitsForDisplayChanged(true);
}

/* The guest runs, its screen set or not in time; RESUME tells it runs */
void VmRunner::Private::endDisplayWait(bool timedOut)
{
    if (!waitingForDisplay) {
        return;
    }
    waitingForDisplay = false;
    heldForDisplay = false;
    displayTimer->stop();
    /* asked to stop meanwhile */
    if (state != State::Starting) {
        emit q->waitsForDisplayChanged(false);
        return;
    }
    if (timedOut) {
        q->appendNote(VmRunner::tr("the screen did not answer within %1 s: the guest starts "
                                   "without its size and refresh rate")
                          .arg(displayWaitMs / 1000.0));
    }
    qmp->execute("cont", {}, [this](const QJsonValue &, const QString &err) {
        if (err.isEmpty() || !qmp->isReady()) {
            return;
        }
        /* not Starting for ever: what QEMU says it is */
        emit q->failed(QString("cont: %1").arg(err));
        qmp->execute("query-status", {}, [this](const QJsonValue &result, const QString &e) {
            if (e.isEmpty() && state == State::Starting) {
                setState(result["running"].toBool() ? State::Running : State::Paused);
            }
        });
    });
    emit q->waitsForDisplayChanged(false);
}

void VmRunner::Private::qmpFailed()
{
    connecting = false;
    if (phase != Phase::Attach) {
        /* while starting, tick() tries again as long as QEMU runs */
        return;
    }
    phase = Phase::Idle;
    if (alive(pid)) {
        error = VmRunner::tr("QEMU runs (process %1) but does not answer on %2")
                    .arg(pid).arg(qmpPath());
        emit q->failed(error);
    } else {
        pid = 0;
        removeRuntimeFiles();
    }
}

void VmRunner::Private::qmpClosed()
{
    killTimer->stop();
    phase = Phase::Exiting;
    setState(State::Stopping);
    clock.restart();
    poll->start();
}

void VmRunner::Private::exited()
{
    const bool expected = stopRequested;
    const QString tail = logTail();

    cleanup();
    if (expected) {
        setState(State::Stopped);
        return;
    }
    error = tail.isEmpty() ? VmRunner::tr("QEMU stopped unexpectedly")
                           : VmRunner::tr("QEMU stopped unexpectedly:\n%1").arg(tail);
    setState(State::Stopped);
    emit q->failed(error);
}

void VmRunner::Private::event(const QString &name, const QJsonObject &data)
{
    /* qemu-ga opened its port: the guest has booted */
    if (name == "VSERPORT_CHANGE") {
        const QString port = data["id"].toString();
        const bool agent = (!guestAgentPortId.isEmpty() && port == guestAgentPortId) ||
                           port == GuestTools::kPortId;
        if (!guestAgentPortId.isEmpty() && port == guestAgentPortId) {
            if (data["open"].toBool()) {
                guestAgentUp(true);
            }
            emit q->guestAgentChanged(data["open"].toBool());
        }
        /*
         * An agent's port closed while the guest was asked to shut down: it
         * is on its way.  A nested desktop's guest can stall there (its
         * display rejecting the greeter's frames): the last resort's time
         * runs from here, not from the request, which a guest may answer
         * with a question on its screen first
         */
        if (agent && !data["open"].toBool() && shutdownAsked &&
            nested != NestedDesktop::Mode::Off && !stallTimer->isActive()) {
            stallTimer->start(stallTimeoutMs);
        }
        return;
    }
    if (name == "GUEST_PANICKED") {
        q->appendNote(VmRunner::tr("the guest panicked (QEMU's action: %1)")
                          .arg(data["action"].toString()));
        if (shutdownAsked && state != State::Stopped) {
            endStuckShutdown(VmRunner::tr("the guest panicked while shutting down, as asked: "
                                          "QEMU quits"));
        }
        return;
    }
    if (name == "RESET") {
        emit q->guestReset();
        return;
    }
    if (name == "SHUTDOWN") {
        stopRequested = true;
        /* the guest shut down: whatever way the request took is done */
        shutdown->reset();
        setState(State::Stopping);
    } else if (state == State::Stopping) {
        return;
    } else if (name == "STOP" || name == "SUSPEND") {
        /* before the state: what follows it reads both */
        setSuspended(name == "SUSPEND");
        setState(State::Paused);
    } else if (name == "RESUME" || name == "WAKEUP") {
        setSuspended(false);
        setState(State::Running);
    }
}

void VmRunner::Private::endStuckShutdown(const QString &why)
{
    stallTimer->stop();
    q->appendNote(why);
    q->forceOff();
}

void VmRunner::Private::guestAgentUp(bool mount)
{
    /* the shares, through the runner's port only: a port of the VM's own may
       be some other program's business */
    const QList<VmConfig::Share> shares =
        mount && guestAgentPort ? sharesToMount(args) : QList<VmConfig::Share>();

    if (guestAgentSocket.isEmpty()) {
        return;
    }
    /* another boot of the guest: what the last one left undone goes */
    dropAgent();
    auto *asking = new GuestAgent(q);
    agent = asking;
    QObject::connect(asking, &GuestAgent::ready, q, [this, asking, shares]() {
        asking->execute("guest-get-osinfo", {},
                        [this, asking, shares](const QJsonValue &result, const QString &error) {
            if (agent != asking) {
                return;
            }
            /* qemu-ga older than 2.10 has no guest-get-osinfo */
            if (error.isEmpty()) {
                emit q->guestOsInfo(result.toObject());
            } else {
                qInfo("qemu-ga, guest-get-osinfo: %s", qPrintable(error));
            }
            /* the run may have ended meanwhile */
            if (agent != asking) {
                return;
            }
            if (shares.isEmpty()) {
                dropAgent();
            } else {
                mountNext(shares, {}, {});
            }
        });
    });
    QObject::connect(asking, &GuestAgent::failed, q, [this, asking, shares](const QString &error) {
        if (agent != asking) {
            return;
        }
        if (shares.isEmpty()) {
            qInfo("qemu-ga: %s", qPrintable(error));
            dropAgent();
        } else {
            endMounts({}, {error});
        }
    });
    asking->connectToSocket(guestAgentSocket);
}

void VmRunner::Private::mountNext(QList<VmConfig::Share> shares, QStringList mounted,
                                  QStringList problems)
{
    if (shares.isEmpty()) {
        endMounts(mounted, problems);
        return;
    }
    const VmConfig::Share share = shares.takeFirst();
    GuestAgent *mounting = agent;
    agent->exec("/bin/sh",
                {"-c", kMount, share.tag, share.mount, share.readonly ? "ro" : "rw",
                 mountEscape(share.tag), mountEscape(share.mount)},
                [=, this](const GuestAgent::ExecResult &r) mutable {
        /* dropped: the run ended, or the guest booted again */
        if (agent != mounting) {
            return;
        }
        const QString found = r.out.trimmed();
        if (!r.error.isEmpty()) {
            problems << QString("%1: %2").arg(share.mount, r.error);
        } else if (r.exitCode == kTaken && found.startsWith("unit /")) {
            const QString path = found.mid(5);
            const QString unit = path.mid(path.lastIndexOf('/') + 1);
            problems << QString("%1: %2").arg(
                share.mount,
                VmRunner::tr("the guest has a unit of its own for this folder, %1, which takes "
                             "the place of the mount vitrine passes it at boot, and SELinux "
                             "keeps the guest agent from mounting it. Remove that unit in the "
                             "guest, and the folder mounts, now and at each boot:\n"
                             "sudo systemctl disable --now %2\nsudo rm %1\n"
                             "sudo systemctl daemon-reload\nsudo systemctl start %2")
                    .arg(path, unit));
        } else if (r.exitCode == kTaken && found.startsWith("fstab ")) {
            problems << QString("%1: %2").arg(
                share.mount,
                VmRunner::tr("the guest's /etc/fstab mounts %1 on this folder, in place of the "
                             "mount vitrine passes it at boot, and SELinux keeps the guest agent "
                             "from mounting it. Remove that line from the guest's /etc/fstab, "
                             "then restart the VM.")
                    .arg(found.mid(6)));
        } else if (r.exitCode == kConfined) {
            problems << QString("%1: %2").arg(
                share.mount,
                VmRunner::tr("the guest did not mount it at boot (systemd 254 and later do), "
                             "and SELinux keeps the guest agent from mounting it. Mount it "
                             "with this line in the guest's /etc/fstab:\n%1")
                    .arg(fstabLine(share)));
        } else if (r.exitCode != 0) {
            problems << QString("%1: %2").arg(
                share.mount, r.err.trimmed().isEmpty()
                                 ? VmRunner::tr("mount ended with %1").arg(r.exitCode)
                                 : r.err.trimmed());
        } else {
            mounted << share.mount;
        }
        mountNext(shares, mounted, problems);
    });
}

void VmRunner::Private::endMounts(const QStringList &mounted, const QStringList &problems)
{
    dropAgent();
    emit q->sharesMounted(mounted, problems);
}

/* Its answers that come as it goes are void: its callbacks check it is agent */
void VmRunner::Private::dropAgent()
{
    if (GuestAgent *dropped = std::exchange(agent, nullptr)) {
        dropped->disconnect(q);
        dropped->disconnectFromSocket();
        dropped->deleteLater();
    }
}

/* Errors of QEMU, not those of the connection closing with QEMU */
QmpClient::Callback VmRunner::Private::reportErrors(const QString &command)
{
    return [this, command](const QJsonValue &, const QString &err) {
        if (!err.isEmpty() && qmp->isReady()) {
            emit q->failed(QString("%1: %2").arg(command, err));
        }
    };
}

VmRunner::VmRunner(const QString &id, const QString &dir, QObject *parent)
    : QObject(parent), d(new Private)
{
    d->q = this;
    d->id = id;
    d->dir = dir;
    d->qmp = new QmpClient(this);
    d->poll = new QTimer(this);
    d->poll->setInterval(kPollMs);
    d->killTimer = new QTimer(this);
    d->killTimer->setSingleShot(true);
    d->displayTimer = new QTimer(this);
    d->displayTimer->setSingleShot(true);
    d->stallTimer = new QTimer(this);
    d->stallTimer->setSingleShot(true);
    connect(d->stallTimer, &QTimer::timeout, this, [this]() {
        if (isActive()) {
            d->endStuckShutdown(tr("the guest did not end its shutdown within %n minute(s) of "
                                   "its agent's end: QEMU quits",
                                   nullptr, qMax(1, d->stallTimeoutMs / 60000)));
        }
    });
    d->shutdown = new GuestShutdown(this);
    d->shutdown->setPowerButton([this]() { pressPowerButton(); });
    d->shutdown->setRunning([this]() {
        return d->state != State::Stopped && d->state != State::Stopping;
    });
    connect(d->shutdown, &GuestShutdown::wayChanged, this, &VmRunner::shutdownWayChanged);
    connect(d->displayTimer, &QTimer::timeout, this, [this]() { d->endDisplayWait(true); });
    connect(d->poll, &QTimer::timeout, this, [this]() { d->tick(); });
    connect(d->killTimer, &QTimer::timeout, this, [this]() { d->escalate(); });
    connect(d->qmp, &QmpClient::ready, this, [this]() { d->qmpReady(); });
    connect(d->qmp, &QmpClient::connectionFailed, this, [this]() { d->qmpFailed(); });
    connect(d->qmp, &QmpClient::disconnected, this, [this]() { d->qmpClosed(); });
    connect(d->qmp, &QmpClient::qmpEvent, this,
            [this](const QString &name, const QJsonObject &data) { d->event(name, data); });
}

VmRunner::~VmRunner()
{
    /* QEMU runs on without the manager, but not virtiofsd waiting for a
       QEMU that will never come: its PCI devices being made ready included */
    if (d->phase == Private::Phase::Helpers || d->phase == Private::Phase::Devices) {
        d->cleanup();
    }
    /* nor paused for a screen that will not come */
    if (d->waitingForDisplay && d->qmp->isReady()) {
        d->qmp->execute("cont");
        d->qmp->flush();
    }
    /* first: the answers to a shutdown on its way go nowhere */
    delete d->shutdown;
    delete d->qmp;
    delete d;
}

VmRunner::State VmRunner::state() const
{
    return d->state;
}

bool VmRunner::isActive() const
{
    return d->state != State::Stopped;
}

bool VmRunner::isSuspended() const
{
    return d->state == State::Paused && d->suspended;
}

QString VmRunner::errorString() const
{
    return d->error;
}

QString VmRunner::busy() const
{
    return d->busy;
}

void VmRunner::setBusy(const QString &why)
{
    d->busy = why;
}

QString VmRunner::logPath() const
{
    return d->logPath();
}

void VmRunner::appendNote(const QString &text) const
{
    QFile log(d->logPath());
    QByteArray lines;

    for (const QString &line : text.split('\n')) {
        lines += ("vitrine: " + line + '\n').toUtf8();
    }
    /* QEMU appends to it at the same time: the lines in one write, at the end */
    if (log.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Unbuffered)) {
        log.write(lines);
    }
}

QStringList VmRunner::commandLine(const ArgsFile &args) const
{
    /* the QEMU resolved once: `current` may switch to a new build meanwhile */
    return d->commandLine(args, qemuFor(args));
}

/*
 * What @args set that @qemu lacks, where vitrine's QEMU has more than
 * others: the virtio-gpu cards and their properties (native context, the
 * vblank timing), the properties of -global and those of the accelerators
 * (honor-guest-pat), and the network backends (passt, which new VMs take
 * as vitrine's QEMU has it).  Asked from @qemu, a few milliseconds each,
 * and kept; what it does not answer about counts as there, for QEMU to
 * report.
 */
static QStringList lacking(const ArgsFile &args, const QString &qemu)
{
    static const QStringList cards = {
        "virtio-vga-gl", "virtio-gpu-gl-pci", "virtio-gpu-gl", "virtio-gpu-gl-device",
        "virtio-vga",    "virtio-gpu-pci",    "virtio-gpu",    "virtio-gpu-device",
        /* the nested desktop's: x-drm, x-virgl2 and the others are the research's */
        "virtio-gpu-rutabaga-pci", "virtio-gpu-rutabaga", "virtio-gpu-rutabaga-device",
        "virtio-vga-rutabaga",
    };
    QStringList out;
    const auto add = [&out](const QString &name) {
        if (!out.contains(name)) {
            out << name;
        }
    };
    /* the keys of @v but @skip that @known lacks; a bare key is KEY=on, noKEY KEY=off */
    const auto check = [&add](const OptionValue &v, const QStringList &known,
                              const QStringList &skip) {
        for (const OptionValue::Item &item : v.items()) {
            if (item.key.isEmpty() || skip.contains(item.key) || known.contains(item.key) ||
                (item.bare && item.key.startsWith("no") && known.contains(item.key.mid(2)))) {
                continue;
            }
            add(item.key);
        }
    };

    for (int i : args.indexesOf("device")) {
        const OptionValue v = args.valueAt(i);
        const QString driver = v.implied().isEmpty() ? v.get("driver") : v.implied();
        QString error;

        if (!cards.contains(driver)) {
            continue;
        }
        const QStringList known = QemuInfo::probeProperties(qemu, driver, &error);
        if (!error.isEmpty()) {
            continue;
        }
        /* QEMU answers nothing for a device it lacks */
        if (known.isEmpty()) {
            add(driver);
            continue;
        }
        /* qdev's own, which are no properties */
        check(v, known, {"driver", "bus", "id"});
    }
    for (int i : args.indexesOf("global")) {
        const OptionValue g = args.valueAt(i);
        QString driver, property, error;

        if (g.has("property")) {
            driver = g.get("driver");
            property = g.get("property");
        } else if (!g.items().isEmpty()) {
            /* DRIVER.PROPERTY=VALUE, split at the first dot as QEMU does */
            driver = g.items().first().key.section('.', 0, 0);
            property = g.items().first().key.section('.', 1);
        }
        if (driver.isEmpty() || property.isEmpty()) {
            continue;
        }
        /* nothing for an abstract type such as virtio-gpu-base: not known */
        const QStringList known = QemuInfo::probeProperties(qemu, driver, &error);
        if (error.isEmpty() && !known.isEmpty() && !known.contains(property)) {
            add(property);
        }
    }
    for (int i : args.indexesOf("accel")) {
        const OptionValue v = args.valueAt(i);
        const QString accel = v.implied().isEmpty() ? v.get("accel") : v.implied();
        QString error;

        if (accel.isEmpty() || v.items().size() < 2) {
            continue;
        }
        const QStringList known = QemuInfo::probeObjectProperties(qemu, accel + "-accel", &error);
        if (error.isEmpty() && !known.isEmpty()) {
            check(v, known, {"accel"});
        }
    }
    for (const char *option : {"netdev", "nic"}) {
        for (int i : args.indexesOf(option)) {
            const OptionValue v = args.valueAt(i);
            const QString type = v.implied().isEmpty() ? v.get("type") : v.implied();
            QString error;

            if (type.isEmpty() || type == "none") {
                continue;
            }
            const QStringList known = QemuInfo::probeList(qemu, "netdev", &error);
            if (error.isEmpty() && !known.isEmpty() && !known.contains(type)) {
                add(type);
            }
        }
    }
    return out;
}

bool VmRunner::needsQemuBuild(const ArgsFile &args, QString *why)
{
    QString system;
    QStringList lacks;

    if (!VmConfig::qemuBinary(args).isEmpty() || !Paths::customQemuBinary().isEmpty() ||
        !Paths::stackQemu().isEmpty()) {
        return false;
    }
    system = Paths::defaultQemuBinary();
    if (system.isEmpty()) {
        if (why) {
            *why = tr("Vitrine's QEMU is not built yet, and %1 is not in PATH: build it with "
                      "File > Builds, or choose a QEMU in the preferences")
                       .arg(Paths::qemuSystemName());
        }
        return true;
    }
    lacks = lacking(args, system);
    if (lacks.isEmpty()) {
        return false;
    }
    if (why) {
        *why = tr("This VM uses %1, which the system's QEMU lacks: build Vitrine's QEMU with "
                  "File > Builds, or choose another QEMU in the preferences")
                   .arg(lacks.join(", "));
    }
    return true;
}

QStringList VmRunner::Private::commandLine(const ArgsFile &args, const QString &qemu,
                                          QStringList *problems) const
{
    const QList<VmConfig::Share> shares = VmConfig::shares(args);
    QStringList command{qemu};

    /* honor-guest-pat=on, which QEMU refuses where KVM cannot do it, as auto there */
    QString patNote;
    ArgsFile hostArgs = HostKvm::withHostPat(args, HostKvm::canHonorGuestPat, &patNote);
    if (!patNote.isEmpty() && problems) {
        *problems << patNote;
    }
    const auto propertiesOf = [&qemu, problems](const QString &driver) {
        QString error;
        const QStringList names = QemuInfo::probeProperties(qemu, driver, &error);
        if (!error.isEmpty() && problems) {
            *problems << VmRunner::tr("cannot read the properties of %1 from %2 (%3): it runs "
                                      "without those vitrine computes, such as %4")
                             .arg(driver, qemu, error,
                                  NestedDesktop::isRutabagaCard(driver)
                                      ? VmRunner::tr("the GPU it renders on")
                                      : VmRunner::tr("its swap targets"));
        }
        return names;
    };
    /* the GPU of a rutabaga card that chose none: the desktop's, with several (Automatic) */
    const bool rutabaga = hostArgs.indexOfDevice(NestedDesktop::isRutabagaCard) >= 0;
    const QString automatic = rutabaga ? HostGpus::automaticNode() : QString();
    /* the nested desktop's socket and the words its guest session reads at boot */
    if (const NestedDesktop::Mode mode = NestedDesktop::mode(args);
        mode != NestedDesktop::Mode::Off) {
        const QString name = VmConfig::name(args);
        const QString label = name.isEmpty() ? id : name;
        /* the guest's KWin imports the apps' windows where the card's GPU gains from it */
        const std::optional<HostGpu> gpu =
            rutabagaGpu(withRenderNode(hostArgs, automatic, propertiesOf), HostGpus::list());
        const bool guestImport = NestedDesktop::guestImportGains(gpu);
        const ArgsFile withImport =
            NestedDesktop::withRunArgs(hostArgs, nestedSocketFor(mode), label);
        hostArgs = NestedDesktop::withRunArgs(hostArgs, nestedSocketFor(mode), label, guestImport);
        if (problems && gpu && hostArgs.toText() != withImport.toText()) {
            const QString what =
                gpu->driver == "amdgpu"
                    ? VmRunner::tr("an AMD GPU with %1 GiB of its own memory").arg(gpu->vram >> 30)
                    : VmRunner::tr("a dedicated Intel GPU");
            *problems << VmRunner::tr("the nested desktop's KWin uploads the apps' "
                                      "shared-memory windows instead of importing them (no "
                                      "crosvm_desktop_guest_dmabuf=1): the card renders on %1, "
                                      "%2, which would read them over PCIe at each frame")
                             .arg(gpu->name(), what);
        }
    }
    if (rutabaga) {
        hostArgs = withRenderNode(hostArgs, automatic, propertiesOf);
    }
    /* the GPU of QEMU's EGL, which the main line's 3D follows: Automatic's, as above */
    const QList<int> displays = hostArgs.indexesOf("display");
    if (std::any_of(displays.cbegin(), displays.cend(),
                    [&hostArgs](int i) { return isGlDbusDisplay(hostArgs.valueAt(i)); })) {
        hostArgs = withDisplayRenderNode(hostArgs, HostGpus::displayNode());
    }
    /* egl-headless's: the card's GPU, else Automatic's (with several GPUs) */
    if (std::any_of(displays.cbegin(), displays.cend(),
                    [&hostArgs](int i) { return hostArgs.valueAt(i).implied() == "egl-headless"; })) {
        hostArgs = withHeadlessRenderNode(hostArgs, HostGpus::displayNode());
    }
    hostArgs = withRefcountCache(hostArgs, dir);
    hostArgs = withDirectDisks(hostArgs, dir);
    /* the NAT network's passt: Vitrine's, with its fix */
    hostArgs = withPasstPath(hostArgs, StackBuilder::passtFor(qemu));
    command += withComputedProperties(hostArgs, propertiesOf).argv();
    for (qsizetype i = 0; i < shares.size(); i++) {
        command << "-chardev"
                << QString("socket,id=vitrine-fs%1,path=%2")
                       .arg(QString::number(i), OptionValue::escape(sharePath(i)))
                << "-device"
                << QString("vhost-user-fs-pci,queue-size=1024,chardev=vitrine-fs%1,tag=%2")
                       .arg(QString::number(i), OptionValue::escape(shares[i].tag));
    }
    /* systemd in the guest mounts the shares at boot, else qemu-ga does */
    const QString fstab = fstabExtra(args, qemu);
    if (!fstab.isEmpty()) {
        command << "-smbios"
                << "type=11,value=io.systemd.credential.binary:fstab.extra=" +
                       QString::fromLatin1(fstab.toUtf8().toBase64());
    }
    /* qemu-ga's port, first on the runner's controller for a VM with shares
       to mount, where it always was; else after the guest tools' agent */
    const bool guestAgent = addsAgent(args, qemu);
    const bool guestAgentFirst = guestAgent && !sharesToMount(args).isEmpty();
    if (guestAgentFirst) {
        command += guestAgentPortArgs("vitrine-serial");
    }
    if (VmConfig::screen(args) == VmConfig::Screen::Embedded) {
        /* a second -qmp; -mon is deprecated */
        command << "-qmp" << displayArg();
    }
    if (pausedForDisplay(args)) {
        command << "-S";
    }
    /* the guest tools' agent, on qemu-ga's controller if there is one */
    if (GuestTools::addsAgentPort(args, qemu)) {
        if (!guestAgentFirst) {
            command << "-device" << "virtio-serial-pci,id=vitrine-serial";
        }
        command += GuestTools::agentPortArgs(toolsAgentPath());
    }
    /*
     * Else qemu-ga's port on a controller of its own, after the agent's: a
     * running state saved before the runner added it (a snapshot) still
     * loads, which a port more on the agent's controller would keep QEMU
     * from (its ports no longer match the state's)
     */
    if (guestAgent && !guestAgentFirst) {
        command += guestAgentPortArgs("vitrine-ga-serial");
    }
    /* the guest tools asked for: the medium of the guest's Fedora release (as
       it said, else of what the VM was made from), and the unit that
       installs them at boot */
    const GuestTools::Pending tools = GuestTools::pending(id);
    const QString release = GuestTools::releaseOf(GuestTools::system(id), args, dir);
    const GuestTools::Medium medium =
        release.isEmpty() ? GuestTools::Medium() : GuestTools::medium(release);
    if (tools != GuestTools::Pending::None && medium.isValid() &&
        GuestTools::canBootstrap(args, qemu)) {
        command += GuestTools::mediumArgs(medium.image);
        if (tools == GuestTools::Pending::Bootstrap) {
            command += GuestTools::bootstrapArgs();
        }
    }
    command << "-qmp" << qmpArg() << "-pidfile" << pidPath();
    return command;
}

ArgsFile VmRunner::withRefcountCache(const ArgsFile &args, const QString &dir)
{
    static const QStringList own = {"cache-size", "l2-cache-size", "refcount-cache-size"};
    const QDir base(dir);
    ArgsFile out = args;
    QHash<QString, QString> files;  // a -blockdev driver=file's filename, by node-name

    auto takes = [](const OptionValue &v) {
        return !v.flag("readonly") && !v.flag("read-only") && !v.flag("snapshot") &&
               std::none_of(own.cbegin(), own.cend(), [&v](const QString &k) { return v.has(k); });
    };
    auto path = [&base](const QString &file) {
        return file.isEmpty() ? QString() : base.absoluteFilePath(file);
    };
    for (int i : args.indexesOf("blockdev")) {
        const OptionValue v = args.valueAt(i);
        if (v.get("driver") == "file" && v.has("node-name")) {
            files.insert(v.get("node-name"), v.get("filename"));
        }
    }
    for (int i : args.indexesOf("drive")) {
        OptionValue v = out.valueAt(i);
        if (v.get("format") == "qcow2" && v.get("if") != "pflash" && !v.get("file").isEmpty() &&
            takes(v)) {
            v.set("refcount-cache-size", VmConfig::refcountCacheSize(path(v.get("file"))));
            out.setValueAt(i, v);
        }
    }
    for (int i : args.indexesOf("blockdev")) {
        OptionValue v = out.valueAt(i);
        if (v.get("driver") == "qcow2" && takes(v)) {
            const QString file = v.has("file.filename") ? v.get("file.filename")
                                                        : files.value(v.get("file"));
            v.set("refcount-cache-size", VmConfig::refcountCacheSize(path(file)));
            out.setValueAt(i, v);
        }
    }
    return out;
}

ArgsFile VmRunner::withDirectDisks(const ArgsFile &args, const QString &dir,
                                   const std::function<DiskInfo::DirectIo(const QString &)> &direct)
{
    static const QStringList own = {"cache", "cache.direct", "cache.no-flush", "aio"};
    const QDir base(dir);
    ArgsFile out = args;

    for (int i : args.indexesOf("drive")) {
        OptionValue v = out.valueAt(i);
        const QString file = v.get("file");
        if (file.isEmpty() || v.get("if") == "pflash" || v.get("media") == "cdrom" ||
            v.flag("readonly") || v.flag("read-only") || v.flag("snapshot") ||
            std::any_of(own.cbegin(), own.cend(), [&v](const QString &k) { return v.has(k); })) {
            continue;
        }
        if (direct(base.absoluteFilePath(file)) == DiskInfo::DirectIo::Direct) {
            v.set("cache", "none");
            out.setValueAt(i, v);
        }
    }
    return out;
}

ArgsFile VmRunner::withComputedProperties(
    const ArgsFile &args, const std::function<QStringList(const QString &driver)> &propertiesOf)
{
    static const QStringList cards = {
        "virtio-vga-gl", "virtio-gpu-gl-pci", "virtio-gpu-gl", "virtio-gpu-gl-device",
    };
    const bool kde = VmConfig::guest(args).desktop == "kde";
    const bool embedded = VmConfig::screen(args) == VmConfig::Screen::Embedded;
    const std::pair<QString, QString> computed[] = {
        /*
         * The frames of a burst are swapped this long before the vblank
         * that shows them: the host's KWin takes a frame ~3.9 ms before
         * its vblank at 240 Hz; KDE's commits in the guest are steady
         * enough for 4.5 ms, other desktops keep a margin of 6 ms.  GNOME's
         * Mutter takes the frames it composites at its frame clock's
         * dispatch, the vblank less the longest update it expects: 3.6 ms
         * before at 240 Hz on an Arc Pro B50 at rest, 5.6-6.2 ms under a
         * light GPU load, 5-7 ms on a Radeon 780M, which triple-buffers.
         * At 6 ms 95-100 % of the frames of vitrine's view were on time on
         * both; at 3.7 ms most of the 780M's came a refresh late (the
         * research's drags of 2026-11-09, lgd3 and bfs2).  The spells of
         * half rate a GNOME guest had at 6 ms in vitrine's window, from its
         * driver's flip grace, are gone with guest tools 0.1.0-40 (bfg2)
         */
        {"x-vblank-swap-target", kde ? "4500" : "6000"},
        /*
         * Those that go to the screen as they are (zero copy) need no
         * copy before the host takes them, but must come before the
         * host compositor's frame start (3.5 ms had the fewest late
         * frames); the D-Bus display's frames take one hop more, the
         * client's commit, worth 1 ms
         */
        {"x-vblank-swap-target-zc", embedded ? "4500" : "3500"},
    };
    ArgsFile out = args;
    QStringList global;

    /*
     * Those the user sets with -global: QEMU applies them when it creates
     * the card, and the -device line's own after, which would win.  Any
     * driver counts, as the card's inner device and parent types take them
     * too, and only vitrine's virtio-gpu has these properties.
     */
    for (const auto &[property, value] : globalProperties(args)) {
        global << property;
    }
    for (int i : out.indexesOf("device")) {
        OptionValue v = out.valueAt(i);
        QStringList known;
        bool changed = false;

        if (!cards.contains(v.implied())) {
            continue;
        }
        known = propertiesOf(v.implied());
        for (const auto &[key, value] : computed) {
            if (!v.has(key) && !global.contains(key) && known.contains(key)) {
                v.set(key, value);
                changed = true;
            }
        }
        if (changed) {
            out.setValueAt(i, v);
        }
    }
    return out;
}

ArgsFile VmRunner::withRenderNode(
    const ArgsFile &args, const QString &node,
    const std::function<QStringList(const QString &driver)> &propertiesOf)
{
    ArgsFile out = args;

    /* nor where -global sets it: QEMU applies it first, and the card line's own would win */
    for (const auto &[property, value] : globalProperties(args)) {
        if (property == "x-render-node") {
            return out;
        }
    }
    if (node.isEmpty()) {
        return out;
    }
    for (int i : out.indexesOf("device")) {
        OptionValue v = out.valueAt(i);

        if (!NestedDesktop::isRutabagaCard(v.implied()) || v.has("x-render-node") ||
            !propertiesOf(v.implied()).contains("x-render-node")) {
            continue;
        }
        v.set("x-render-node", node);
        out.setValueAt(i, v);
    }
    return out;
}

ArgsFile VmRunner::withDisplayRenderNode(const ArgsFile &args, const QString &node)
{
    ArgsFile out = args;

    if (node.isEmpty()) {
        return out;
    }
    for (int i : out.indexesOf("display")) {
        OptionValue v = out.valueAt(i);
        if (isGlDbusDisplay(v) && !v.has("rendernode")) {
            v.set("rendernode", node);
            out.setValueAt(i, v);
        }
    }
    return out;
}

ArgsFile VmRunner::withHeadlessRenderNode(const ArgsFile &args, const QString &node)
{
    ArgsFile out = args;
    /* the card's GPU first: its scanouts are imported where they are made */
    const QString card = NestedDesktop::renderNode(args);
    const QString chosen = card.isEmpty() ? node : card;

    if (chosen.isEmpty()) {
        return out;
    }
    for (int i : out.indexesOf("display")) {
        OptionValue v = out.valueAt(i);
        if (v.implied() == "egl-headless" && !v.has("rendernode")) {
            v.set("rendernode", chosen);
            out.setValueAt(i, v);
        }
    }
    return out;
}

ArgsFile VmRunner::withPasstPath(const ArgsFile &args, const QString &passt)
{
    ArgsFile out = args;

    if (passt.isEmpty()) {
        return out;
    }
    for (const char *option : {"netdev", "nic"}) {
        for (int i : out.indexesOf(option)) {
            const QString text = out.lines[i].value.trimmed();

            /* QAPI's JSON: {"type": "passt", "id": "net0", ...} */
            if (text.startsWith('{')) {
                QJsonObject netdev = QJsonDocument::fromJson(text.toUtf8()).object();
                if (netdev.value("type").toString() == "passt" && !netdev.contains("path")) {
                    netdev.insert("path", passt);
                    out.setValueAt(i, QString::fromUtf8(
                                          QJsonDocument(netdev).toJson(QJsonDocument::Compact)));
                }
                continue;
            }
            OptionValue v = out.valueAt(i);
            const QString type = v.implied().isEmpty() ? v.get("type") : v.implied();
            if (type == "passt" && !v.has("path")) {
                v.set("path", passt);
                out.setValueAt(i, v);
            }
        }
    }
    return out;
}

QString VmRunner::renderNodeProblem(const ArgsFile &args)
{
    /* each path chosen, and whether its card asks for the native context */
    QList<std::pair<QString, bool>> chosen;

    for (int i : args.indexesOf("device")) {
        const OptionValue v = args.valueAt(i);
        if (NestedDesktop::isRutabagaCard(v.implied()) && v.has("x-render-node")) {
            chosen.append({v.get("x-render-node"), isOn(v, "x-drm")});
        }
    }
    for (const auto &[property, value] : globalProperties(args)) {
        if (property == "x-render-node") {
            chosen.append({value, false});
        }
    }
    if (chosen.isEmpty()) {
        return {};
    }
    const QList<HostGpu> gpus = HostGpus::list();
    for (const auto &[path, nativeContext] : chosen) {
        switch (HostGpus::pathState(path)) {
        case HostGpus::PathState::Missing:
            return tr("The GPU chosen for this VM is not on this computer (%1): choose another "
                      "GPU, or Automatic, in its Display settings.")
                .arg(HostGpus::describe(path));
        case HostGpus::PathState::NotRenderNode:
            return tr("The GPU chosen for this VM is not a GPU's render node (%1): choose a "
                      "GPU, or Automatic, in its Display settings.")
                .arg(path);
        case HostGpus::PathState::RenderNode:
            break;
        }
        /* virglrenderer would not start, and QEMU would only say that rutabaga failed */
        const std::optional<HostGpu> gpu = HostGpus::find(gpus, path);
        if (nativeContext && gpu && !gpu->hasNativeContext()) {
            return tr("The GPU chosen for this VM, %1, has no native context in Vitrine's QEMU "
                      "(its driver: %2), which the nested desktop's card needs: choose another "
                      "GPU, or Automatic, in its Display settings.")
                .arg(gpu->name(), gpu->driver.isEmpty() ? tr("none") : gpu->driver);
        }
    }
    return {};
}

/*
 * QEMU's SDL window as the research launcher runs it: input read at the
 * refresh rate while it has the focus, and for a KDE guest, in full screen,
 * the guest's buffers go to the screen as they are (its driver must hold
 * them, else QEMU copies them, as other QEMUs ignore the variables).  The
 * flips of other guests wait for the buffer on the screen (blob_flush_fence
 * 1, where vitrine's KWin waits for its readers itself), which a full
 * screen scanned out gives back only after the compositor's next flip:
 * half rate at 240 Hz in vitrine's view (the research, 2026-11-08).  They
 * get copies, as the research's GNOME VM does (VM_ZERO_COPY=0).  A VM's
 * "#env NAME=0" turns each off in Vitrine's QEMU, and its "#env
 * QEMU_SDL_ZERO_COPY=1" on.
 */
static const QStringList kSdlEnvironment = {"QEMU_SDL_POLL_FOCUSED=1"};
static const QStringList kSdlZeroCopy = {"QEMU_SDL_ZERO_COPY=1", "QEMU_SDL_ZC_TILED=explicit"};

/*
 * Every QEMU: no real-time from RTKit for its PipeWire audio.  QEMU has no
 * capability (CAP_SYS_NICE) of its own, so PipeWire's module-rt asks RTKit,
 * or the realtime portal, for its audio thread, and for that sets the whole
 * process's RLIMIT_RTTIME to RTKit's RTTimeUSecMax: 200 ms, soft and hard.
 * Once vitrine-helper has made the threads of the VM in front real-time, a
 * vCPU that runs 200 ms without sleeping - any busy guest - has the kernel
 * SIGKILL QEMU, which ends without a word in its log.  The threads'
 * scheduling is the helper's alone: in front, the audio thread is real-time
 * with the others.  PipeWire takes the variable's presence, whatever its
 * value, for off.
 */
static const char kNoRtkit[] = "DISABLE_RTKIT=1";

QStringList VmRunner::environment(const ArgsFile &args)
{
    QStringList env{kNoRtkit};

    if (VmConfig::screen(args) == VmConfig::Screen::OwnWindow &&
        VmConfig::graphics(args).display != "gtk") {
        env += kSdlEnvironment;
        if (VmConfig::guest(args).desktop == "kde") {
            env += kSdlZeroCopy;
        }
    }
    env += NestedDesktop::environment(args);
    for (const VmConfig::EnvVar &var : VmConfig::environment(args)) {
        env.removeIf([&var](const QString &s) { return s.startsWith(var.name + '='); });
        env << var.name + '=' + var.value;
    }
    return env;
}

QString VmRunner::nestedSocket() const
{
    return isActive() && d->nested == NestedDesktop::Mode::Integrated ? d->nestedSocket
                                                                     : QString();
}

void VmRunner::setDevicePreparer(const DevicePreparer &prepare)
{
    d->devicePreparer = prepare;
}

void VmRunner::setStartCheck(const StartCheck &check)
{
    d->startCheck = check;
}

bool VmRunner::refusedByCheck() const
{
    return d->refusedByCheck;
}

void VmRunner::setNestedHost(const std::function<bool(const QString &, QString *)> &serve)
{
    d->nestedHost = serve;
}

QString VmRunner::agentSocket() const
{
    return isActive() ? d->toolsAgentPath() : QString();
}

QString VmRunner::guestAgentSocket() const
{
    return isActive() ? d->guestAgentSocket : QString();
}

QStringList VmRunner::shellAssignments(const QStringList &environment)
{
    QStringList out;

    for (const QString &var : environment) {
        const qsizetype eq = var.indexOf('=');
        out << (eq < 0 ? shellQuote({var}) : var.left(eq + 1) + shellQuote({var.mid(eq + 1)}));
    }
    return out;
}

bool VmRunner::waitsForDisplay() const
{
    return d->waitingForDisplay;
}

void VmRunner::displayReady()
{
    d->endDisplayWait(false);
}

void VmRunner::setDisplayWait(int ms)
{
    displayWaitMs = ms;
}

QString VmRunner::displaySocket() const
{
    return isActive() && d->embedded ? d->displayPath() : QString();
}

ArgsFile VmRunner::runArgs() const
{
    return d->args;
}

void VmRunner::start(const ArgsFile &args)
{
    const QString qemu = qemuFor(args);
    const QList<VmConfig::Share> shares = VmConfig::shares(args);
    QString virtiofsd;

    if (isActive() || d->phase != Private::Phase::Idle) {
        return;
    }
    /* left running by an earlier run of the manager: with its own arguments */
    if (d->runningPid() > 0) {
        attach(args);
        return;
    }

    d->error.clear();
    d->refusedByCheck = false;
    d->stopRequested = false;
    d->forceRequested = false;
    d->shutdownAsked = false;
    d->killStep = 0;
    d->args = args;
    d->qemu = qemu;
    d->command.clear();
    d->embedded = VmConfig::screen(args) == VmConfig::Screen::Embedded;
    d->nested = NestedDesktop::mode(args);
    d->nestedSocket.clear();
    d->closeSandbox();
    d->heldForDisplay = pausedForDisplay(args);
    if (!d->busy.isEmpty()) {
        d->fail(d->busy);
        return;
    }
    if (QString why; needsQemuBuild(args, &why)) {
        d->fail(why);
        return;
    }
    if (qemu.isEmpty() || !QFileInfo(qemu).isExecutable()) {
        d->fail(VmConfig::qemuBinary(args).isEmpty()
                    ? tr("QEMU was not found: set its path in the preferences")
                    : tr("%1 was not found: it is the QEMU of this VM, from the #qemu line "
                         "of its arguments").arg(qemu));
        return;
    }
    /* the GPU the VM chose, before QEMU refuses it in its own words */
    if (const QString problem = renderNodeProblem(args); !problem.isEmpty()) {
        d->fail(problem);
        return;
    }
    /* what another running VM has: two QEMUs would race for it */
    if (const QString why = d->startCheck ? d->startCheck(args) : QString(); !why.isEmpty()) {
        d->refusedByCheck = true;
        d->fail(why);
        return;
    }
    if (!shares.isEmpty()) {
        virtiofsd = Paths::virtiofsd();
        if (!VmConfig::hasSharedMemory(args)) {
            d->fail(tr("Shared folders need the guest memory to be shared with "
                       "virtiofsd: turn it on in the Shared Folders settings"));
            return;
        }
        if (virtiofsd.isEmpty()) {
            d->fail(tr("Shared folders need virtiofsd, which is not installed "
                       "(sudo dnf install virtiofsd)"));
            return;
        }
        for (const VmConfig::Share &s : shares) {
            if (s.tag.isEmpty()) {
                d->fail(tr("The shared folder %1 has no tag").arg(s.path));
                return;
            }
            if (!QFileInfo(s.path).isDir()) {
                d->fail(tr("The shared folder %1 does not exist").arg(s.path));
                return;
            }
        }
    }

    /* firmware copies that were deleted: new ones from the templates they came from */
    QStringList remade;
    for (const FirmwareFiles::File &f : FirmwareFiles::list(args, d->dir)) {
        QString error;
        if (QFileInfo::exists(f.path)) {
            continue;
        }
        remade << (FirmwareFiles::recreate(f, &error)
                       ? tr("%1 was missing: a new copy of %2").arg(f.name(), f.templatePath)
                       : tr("%1 is missing: %2").arg(f.name(), error));
    }

    d->removeRuntimeFiles();
    /* what this run is, for a manager that finds it running: vm.args may
       say otherwise by then (the settings apply at the next start) */
    QSaveFile runArgs(d->argsPath());
    if (!runArgs.open(QIODevice::WriteOnly) || runArgs.write(args.toText().toUtf8()) < 0 ||
        !runArgs.commit()) {
        d->fail(tr("Cannot write %1: %2").arg(d->argsPath(), runArgs.errorString()));
        return;
    }
    QFile log(d->logPath());
    if (!log.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        d->fail(tr("Cannot write %1: %2").arg(d->logPath(), log.errorString()));
        return;
    }
    const QStringList environment = VmRunner::environment(args);
    QStringList problems;
    /*
     * The nested desktop's socket: vitrine's own in its window, which the
     * console serves at launch; else the compositor's, one it treats as a
     * sandbox's if it can, which then listens from now on
     */
    if (d->nested == NestedDesktop::Mode::Integrated) {
        d->nestedSocket = d->nestedPath();
    } else if (d->nested == NestedDesktop::Mode::OwnWindow) {
        const QString compositor = NestedDesktop::compositorSocket();
        QString why;

        if (compositor.isEmpty()) {
            d->fail(tr("The nested desktop needs a Wayland desktop: this session has no "
                       "WAYLAND_DISPLAY"));
            return;
        }
        d->sandboxFd = WaylandSandbox::listen(compositor, d->sandboxPath(), "org.vitrine.vm",
                                              d->id, &why);
        if (d->sandboxFd >= 0) {
            d->nestedSocket = d->sandboxPath();
        } else {
            d->nestedSocket = compositor;
            problems << tr("the nested desktop connects to the compositor's own socket, not "
                           "a sandboxed one: %1").arg(why);
        }
    }
    /* what launchQemu() runs, after virtiofsd if any */
    d->command = d->commandLine(args, qemu, &problems);
    log.write(QString("vitrine: %1 %2%3\n")
                  .arg(QDateTime::currentDateTime().toString(Qt::ISODate),
                       environment.isEmpty()
                           ? QString() : shellAssignments(environment).join(' ') + ' ',
                       shellQuote(d->command))
                  .toUtf8());
    const QStringList notes = remade + problems;
    for (const QString &line : notes) {
        log.write(("vitrine: " + line + '\n').toUtf8());
    }
    log.close();

    d->guestAgentPort = addsAgent(args, qemu);
    d->useGuestAgent();
    d->setState(State::Starting);
    d->clock.start();
    for (qsizetype i = 0; i < shares.size(); i++) {
        QStringList arguments{"--socket-path=" + d->sharePath(i),
                              "--shared-dir=" + shares[i].path,
                              "--cache=" + shares[i].cache};
        qint64 pid = 0;
        QString launchError;

        if (shares[i].readonly) {
            arguments << "--readonly";
        }
        if (!d->launch(virtiofsd, arguments, &pid, &launchError)) {
            d->fail(launchError);
            return;
        }
        d->helpers << Private::Helper{pid, arguments.first()};
    }
    if (shares.isEmpty()) {
        d->prepareDevices();
    } else {
        d->phase = Private::Phase::Helpers;
        d->poll->start();
    }
}

void VmRunner::attach(const ArgsFile &args)
{
    if (isActive() || d->phase != Private::Phase::Idle) {
        return;
    }
    const qint64 pid = d->runningPid();
    if (pid <= 0) {
        d->args = args;
        d->removeRuntimeFiles();
        return;
    }
    /*
     * The run's own arguments, not vm.args: the shares to mount, what the
     * window offers.  A QEMU started by a vitrine that did not keep them has
     * vm.args.  Whether its screen can show here is what its command line
     * says, the display's -qmp: reading the arguments again with this
     * vitrine's rules may not give the answer the one that started it had.
     */
    const QStringList running = cmdline(pid);
    QFile runArgs(d->argsPath());
    if (runArgs.open(QIODevice::ReadOnly)) {
        d->args = ArgsFile::parse(QString::fromUtf8(runArgs.readAll()));
    } else {
        d->args = args;
    }
    d->embedded = running.contains(d->displayArg());
    /* in vitrine's window: the console serves the socket again (a session
       of the guest started from now on comes back to it) */
    d->nested = NestedDesktop::Mode::Off;
    d->nestedSocket.clear();
    for (const QString &arg : running) {
        if (arg.contains("wayland-socket-path=" + OptionValue::escape(d->nestedPath()))) {
            d->nested = NestedDesktop::Mode::Integrated;
            d->nestedSocket = d->nestedPath();
        } else if (arg.contains("wayland-socket-path=") &&
                   d->nested == NestedDesktop::Mode::Off) {
            d->nested = NestedDesktop::Mode::OwnWindow;
        }
    }
    d->guestAgentPort = running.contains(d->guestAgentArg());
    d->useGuestAgent();
    /* still paused for its screen when the vitrine that started it ended */
    d->heldForDisplay = d->embedded && running.contains("-S") && d->args.indexOf("S") < 0;
    d->pid = pid;
    /* the binary it runs, not the one the preferences may name now */
    d->qemu = running.value(0);
    d->command.clear();
    d->error.clear();
    d->stopRequested = false;
    d->forceRequested = false;
    d->shutdownAsked = false;
    d->killStep = 0;
    d->phase = Private::Phase::Attach;
    d->connecting = true;
    d->qmp->connectToSocket(d->qmpPath());
}

void VmRunner::pause()
{
    if (d->qmp->isReady()) {
        d->qmp->execute("stop", {}, d->reportErrors("stop"));
    }
}

void VmRunner::resume()
{
    if (d->qmp->isReady()) {
        d->qmp->execute("cont", {}, d->reportErrors("cont"));
    }
}

void VmRunner::powerdown()
{
    if (isActive()) {
        d->shutdownAsked = true;
        d->shutdown->start();
    }
}

GuestShutdown::Way VmRunner::shutdownWay() const
{
    return d->shutdown->way();
}

void VmRunner::pressPowerButton()
{
    if (d->qmp->isReady()) {
        d->qmp->execute("system_powerdown", {}, d->reportErrors("system_powerdown"));
    }
}

void VmRunner::setShutdownHandler(const GuestShutdown::Asker &handler)
{
    d->shutdown->setToolsAgent(handler);
}

void VmRunner::reset()
{
    if (d->qmp->isReady()) {
        d->qmp->execute("system_reset", {}, d->reportErrors("system_reset"));
    }
}

void VmRunner::forceOff()
{
    if (d->phase == Private::Phase::Helpers || d->phase == Private::Phase::Devices) {
        /* QEMU is not running yet */
        d->stopRequested = true;
        d->cleanup();
        d->setState(State::Stopped);
        return;
    }
    if (!isActive()) {
        return;
    }
    d->forceRequested = true;
    if (d->killStep == 2) {
        /* said already, and the user chose to wait: asked again */
        if (alive(d->pid)) {
            emit notResponding();
        }
        return;
    }
    if (d->killTimer->isActive()) {
        /* quit or SIGTERM sent: the steps go on */
        return;
    }
    d->stopRequested = true;
    if (d->phase == Private::Phase::Exiting) {
        /* its monitor closed and it runs on: SIGTERM, then the user */
        d->escalate();
        return;
    }
    d->setState(State::Stopping);
    if (d->qmp->isReady()) {
        d->qmp->execute("quit");
        d->killTimer->start(d->quitTimeoutMs);
    } else {
        /* still starting: no QMP to ask QEMU to quit */
        d->escalate();
    }
}

void VmRunner::killQemu()
{
    if (!isActive() || d->phase == Private::Phase::Helpers || !alive(d->pid)) {
        return;
    }
    d->stopRequested = true;
    d->killTimer->stop();
    appendNote(tr("QEMU killed (SIGKILL) at the user's request: it did not respond"));
    /* its end follows as any other: the monitor closes, or the poll sees it */
    signalIfOurs(d->pid, d->qmpArg(), SIGKILL);
}

void VmRunner::setQuitTimeout(int ms)
{
    d->quitTimeoutMs = ms;
}

void VmRunner::setShutdownStallTimeout(int ms)
{
    d->stallTimeoutMs = ms;
}

qint64 VmRunner::pid() const
{
    return isActive() ? d->pid : 0;
}

QmpClient *VmRunner::qmp() const
{
    return isActive() ? d->qmp : nullptr;
}

void VmRunner::sendKeys(const QStringList &keys, const std::function<void(const QString &)> &done)
{
    QmpClient *client = qmp();
    QJsonArray list;

    if (!client) {
        if (done) {
            done(tr("the VM is not running"));
        }
        return;
    }
    for (const QString &key : keys) {
        list << QJsonObject{{"type", "qcode"}, {"data", key}};
    }
    client->execute("send-key", {{"keys", list}},
                    [done](const QJsonValue &, const QString &error) {
        if (done) {
            done(error);
        }
    });
}
