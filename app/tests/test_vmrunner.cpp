// SPDX-License-Identifier: GPL-2.0-or-later
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <cerrno>
#include <csignal>
#include <utility>

#include <sys/sysmacros.h>
#include <unistd.h>

#include "core/diskinfo.h"
#include "core/hostgpus.h"
#include "core/paths.h"
#include "core/qmpclient.h"
#include "core/vmconfig.h"
#include "core/vmrunner.h"
#include "core/vmtemplate.h"
#include "fakegpus.h"

/* Runs $VITRINE_TEST_QEMU, else the qemu-system-x86_64 in PATH, headless */
static QString testQemu()
{
    const QString env = qEnvironmentVariable("VITRINE_TEST_QEMU");
    return env.isEmpty() ? QStandardPaths::findExecutable("qemu-system-x86_64") : env;
}

static const char kHeadless[] = "-machine q35\n-m 128\n-nodefaults\n-display none\n";

static QString read(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

/*
 * Dead and waiting to be reaped, or reaped: once true it stays true.  The
 * stat first, then kill: the kernel unhashes the pid before it drops
 * /proc/PID, so a stat that no longer reads means kill fails too, while
 * the other way round a zombie reaped between the two looked alive.
 */
static bool gone(qint64 pid)
{
    const QString stat = read(QString("/proc/%1/stat").arg(pid));
    if (stat.contains(") Z") || stat.contains(") X")) {
        return true;
    }
    return ::kill(pid_t(pid), 0) != 0 && errno == ESRCH;
}

/* A process's real-time time limit (RLIMIT_RTTIME), "soft hard" as
   /proc/PID/limits has it: "unlimited unlimited", "200000 200000" */
/*
 * Whether a PipeWire client here finds its server: the socket in the first of
 * PIPEWIRE_RUNTIME_DIR, XDG_RUNTIME_DIR and USERPROFILE that is set, as
 * PipeWire looks for it (ctest gives each test an XDG_RUNTIME_DIR of its own)
 */
static bool pipewireReachable()
{
    for (const char *var : {"PIPEWIRE_RUNTIME_DIR", "XDG_RUNTIME_DIR", "USERPROFILE"}) {
        const QString dir = qEnvironmentVariable(var);
        if (!dir.isEmpty()) {
            const QString remote = qEnvironmentVariable("PIPEWIRE_REMOTE", "pipewire-0");
            return QFileInfo::exists(remote.startsWith('/') ? remote : dir + '/' + remote);
        }
    }
    return false;
}

static QString realtimeTimeout(qint64 pid)
{
    static const QRegularExpression line("^Max realtime timeout\\s+(\\S+)\\s+(\\S+)",
                                         QRegularExpression::MultilineOption);
    const QRegularExpressionMatch m = line.match(read(QString("/proc/%1/limits").arg(pid)));
    return m.hasMatch() ? m.captured(1) + ' ' + m.captured(2) : QString();
}

/*
 * Starts a stand-in for a QEMU found running, and waits until it runs its
 * program: waitForStarted() may return while the kernel still sets the
 * program up (a vfork'ed child lets its parent go at exec), and a runner
 * that reads /proc/PID/cmdline then finds it empty - a QEMU found running
 * wrote its pid file long after its exec
 */
static bool startStandIn(QProcess &process, const QString &program, const QStringList &arguments)
{
    process.start(program, arguments);
    if (!process.waitForStarted()) {
        return false;
    }
    const QString path = QString("/proc/%1/cmdline").arg(process.processId());
    QElapsedTimer clock;
    clock.start();
    while (!read(path).contains(arguments.last()) && clock.elapsed() < 5000) {
        QThread::msleep(5);
    }
    return read(path).contains(arguments.last());
}

/*
 * Ends a stand-in started in a process group of its own, with what it
 * started.  Only while QProcess still runs it: its pid, then, is that
 * group's (processId() is 0 once it finished, and kill(0) would hit the
 * test's own group).
 */
static void stopGroup(QProcess &process)
{
    const pid_t group = pid_t(process.processId());

    if (process.state() != QProcess::NotRunning && group > 0) {
        ::kill(-group, SIGKILL);
    }
    process.waitForFinished();
}

/* QEMU's end of QMP: answers every command, query-status with @status,
   cont with RESUME; events on demand; the commands it got in @commands */
class FakeMonitor : public QObject
{
public:
    explicit FakeMonitor(const QString &path)
    {
        QLocalServer::removeServer(path);
        m_server.listen(path);
        connect(&m_server, &QLocalServer::newConnection, this, [this]() {
            QLocalSocket *peer = m_server.nextPendingConnection();
            m_peers << peer;
            connect(peer, &QLocalSocket::readyRead, this, [this, peer]() { read(peer); });
            peer->write(R"({"QMP": {"version": {"qemu": {"major": 11}}, "capabilities": []}})"
                        "\n");
        });
    }
    QString status = "running";
    QStringList commands;
    /* each command's arguments, as @commands */
    QList<QJsonObject> arguments;
    /* to every monitor connection */
    void event(const QString &name, const QJsonObject &data = {})
    {
        for (QLocalSocket *peer : std::as_const(m_peers)) {
            if (peer->state() == QLocalSocket::ConnectedState) {
                peer->write(QJsonDocument(QJsonObject{{"event", name}, {"data", data}})
                                .toJson(QJsonDocument::Compact) + '\n');
            }
        }
    }
    void close()
    {
        for (QLocalSocket *peer : std::as_const(m_peers)) {
            peer->disconnectFromServer();
        }
    }

private:
    void read(QLocalSocket *peer)
    {
        QByteArray &buffer = m_buffers[peer];
        buffer += peer->readAll();
        qsizetype nl;
        while ((nl = buffer.indexOf('\n')) >= 0) {
            const QJsonObject command = QJsonDocument::fromJson(buffer.left(nl)).object();
            QJsonObject reply{{"return", QJsonObject()}, {"id", command["id"]}};
            buffer.remove(0, nl + 1);
            commands << command["execute"].toString();
            arguments << command["arguments"].toObject();
            if (command["execute"] == "query-status") {
                reply["return"] = QJsonObject{{"running", status == "running"}, {"status", status}};
            } else if (command["execute"] == "cont") {
                /* as QEMU: the event before the answer */
                status = "running";
                event("RESUME");
            }
            peer->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
        }
    }

    QLocalServer m_server;
    QList<QLocalSocket *> m_peers;
    QHash<QLocalSocket *, QByteArray> m_buffers;
};

/*
 * qemu-ga behind QEMU's socket: answers guest-sync, guest-get-osinfo with
 * @osInfo, and runs any program at once, successfully; the commands it got
 * (guest-sync aside), each with the number of its connection
 */
class FakeQga : public QObject
{
public:
    explicit FakeQga(const QString &path)
    {
        QLocalServer::removeServer(path);
        m_server.listen(path);
        connect(&m_server, &QLocalServer::newConnection, this, [this]() {
            QLocalSocket *peer = m_server.nextPendingConnection();
            const int connection = ++connections;
            connect(peer, &QLocalSocket::readyRead, this,
                    [this, peer, connection]() { read(peer, connection); });
        });
    }
    QJsonObject osInfo{{"id", "fedora"}, {"version-id", "44"},
                       {"pretty-name", "Fedora Linux 44 (KDE Plasma Desktop Edition)"}};
    /* what guest-exec-status answers, and the arguments of each guest-exec */
    QJsonObject execStatus{{"exited", true}, {"exitcode", 0}};
    QList<QJsonObject> execArgs;
    QList<std::pair<int, QString>> commands;
    int connections = 0;

    QStringList executed() const
    {
        QStringList names;
        for (const auto &[connection, name] : commands) {
            names << name;
        }
        return names;
    }

private:
    void read(QLocalSocket *peer, int connection)
    {
        QByteArray &buffer = m_buffers[peer];
        buffer += peer->readAll();
        for (qsizetype nl; (nl = buffer.indexOf('\n')) >= 0;) {
            QByteArray line = buffer.left(nl);
            buffer.remove(0, nl + 1);
            line = line.mid(line.lastIndexOf('\xff') + 1);
            const QJsonObject m = QJsonDocument::fromJson(line).object();
            QJsonValue result = QJsonObject();

            if (m["execute"] == "guest-sync-delimited") {
                peer->write("\xff" + QJsonDocument(QJsonObject{{"return", m["arguments"]["id"]}})
                                         .toJson(QJsonDocument::Compact) + '\n');
                continue;
            }
            commands << std::pair(connection, m["execute"].toString());
            if (m["execute"] == "guest-get-osinfo") {
                result = osInfo;
            } else if (m["execute"] == "guest-exec") {
                execArgs << m["arguments"].toObject();
                result = QJsonObject{{"pid", 42}};
            } else if (m["execute"] == "guest-exec-status") {
                result = execStatus;
            }
            peer->write(QJsonDocument(QJsonObject{{"return", result}, {"id", m["id"]}})
                            .toJson(QJsonDocument::Compact) + '\n');
        }
    }

    QLocalServer m_server;
    QHash<QLocalSocket *, QByteArray> m_buffers;
};

class TestVmRunner : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir tmp;
    QString id;
    QString runDir;
    int count = 0;

    /* A stand-in for virtiofsd */
    QString script(const QString &name, const QByteArray &body)
    {
        const QString path = tmp.filePath(name);
        QFile f(path);
        if (f.open(QIODevice::WriteOnly)) {
            f.write("#!/bin/sh\n" + body + "\n");
            f.close();
        }
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                         QFileDevice::ExeOwner);
        return path;
    }

    qint64 qemuPid() const
    {
        return read(runDir + "/qemu.pid").trimmed().toLongLong();
    }

private slots:
    void initTestCase()
    {
        if (!QFileInfo(testQemu()).isExecutable()) {
            QSKIP("no QEMU build, set VITRINE_TEST_QEMU");
        }
        QStandardPaths::setTestModeEnabled(true);
        Paths::setQemuBinary(testQemu());
        /* a host without GPUs, not this computer's: command lines as with one */
        FakeGpus(tmp.filePath("no-gpus")).use();
    }

    void cleanupTestCase()
    {
        Paths::setQemuBinary({});
        Paths::setVirtiofsd({});
        HostGpus::setRoots("/sys", "/dev");
        HostGpus::setDesktopDevice(std::nullopt);
    }

    void init()
    {
        id = QString("vitrine-test-%1-%2").arg(QCoreApplication::applicationPid()).arg(++count);
        runDir = QFileInfo(VmRunner(id, tmp.path()).commandLine({}).last()).absolutePath();
        Paths::setVirtiofsd({});
    }

    void cleanup()
    {
        /* whatever a failed test left running */
        const qint64 pid = qemuPid();
        if (pid > 0) {
            ::kill(pid_t(pid), SIGKILL);
        }
        QDir().rmdir(runDir);
    }

    void commandLine()
    {
        const VmRunner runner(id, tmp.path());
        const QStringList command = runner.commandLine(
            ArgsFile::parse("-m 1G\n#share tag=pub,path=/home/x\n# note\n"));

        QCOMPARE(command.size(), 23);
        QCOMPARE(command[0], testQemu());
        QCOMPARE(command.mid(1, 2), QStringList({"-m", "1G"}));
        QCOMPARE(command[3], "-chardev");
        QCOMPARE(command[4], "socket,id=vitrine-fs0,path=" + runDir + "/fs0.sock");
        QCOMPARE(command[5], "-device");
        QCOMPARE(command[6], "vhost-user-fs-pci,queue-size=1024,chardev=vitrine-fs0,tag=pub");
        /* the guest tools' agent (test_guesttools), then qemu-ga's port (agentPort) */
        QCOMPARE(command.mid(7, 2), QStringList({"-device", "virtio-serial-pci,id=vitrine-serial"}));
        QCOMPARE(command.mid(13, 2), QStringList({"-chardev", "socket,id=vitrine-ga,path=" + runDir +
                                                                 "/qga.sock,server=on,wait=off"}));
        QCOMPARE(command[19], "-qmp");
        QCOMPARE(command[20], "unix:" + runDir + "/qmp.sock,server=on,wait=off");
        QCOMPARE(command[21], "-pidfile");
        QCOMPARE(command[22], runDir + "/qemu.pid");
        QVERIFY(runDir.toLocal8Bit().size() < 90);
    }

    /* the view attaches to the D-Bus display through a monitor of its own */
    void displayMonitor()
    {
        const VmRunner runner(id, tmp.path());
        const QStringList embedded =
            runner.commandLine(ArgsFile::parse("-m 1G\n-display dbus,p2p=yes,gl=on\n"));
        const QStringList sdl = runner.commandLine(ArgsFile::parse("-m 1G\n-display sdl,gl=on\n"));
        const QStringList bus = runner.commandLine(ArgsFile::parse("-m 1G\n-display dbus\n"));
        const QString monitor = "unix:" + runDir + "/display.sock,server=on,wait=off";

        QCOMPARE(embedded.mid(embedded.indexOf("-qmp"), 2), QStringList({"-qmp", monitor}));
        QVERIFY(!sdl.contains(monitor));
        QVERIFY(!bus.contains(monitor));
        QCOMPARE(runner.displaySocket(), "");   // not running
    }

    /*
     * A VM shown in vitrine's window starts paused until its screen is set
     * (waitsForDisplay), unless its own arguments start it paused or wait
     * for a migration
     */
    void pausedForDisplay()
    {
        const VmRunner runner(id, tmp.path());
        auto paused = [&runner](const QString &args) {
            return runner.commandLine(ArgsFile::parse("-m 1G\n" + args)).count("-S");
        };

        QCOMPARE(paused("-display dbus,p2p=yes,gl=on\n"), 1);
        QCOMPARE(paused("-display dbus,p2p=yes,gl=on\n-S\n"), 1);
        QCOMPARE(paused("-display dbus,p2p=yes,gl=on\n-incoming defer\n"), 0);
        QCOMPARE(paused("-display sdl,gl=on\n"), 0);
        QCOMPARE(paused("-display none\n"), 0);
    }

    /* The swap targets of the 3D card, where vm.args leaves them out */
    void computedProperties()
    {
        QStringList asked;
        auto props = [&](const QStringList &known) {
            return [&asked, known](const QString &driver) {
                asked << driver;
                return known;
            };
        };
        auto computed = [&](const QString &args, const QStringList &known = {
                                "blob", "x-vblank-swap-target", "x-vblank-swap-target-zc"}) {
            return VmRunner::withComputedProperties(ArgsFile::parse(args), props(known)).toText();
        };

        /* KDE in QEMU's window */
        QCOMPARE(computed("#guest linux,desktop=kde\n-device virtio-gpu-gl-pci,blob=on\n"
                          "-display sdl,gl=on\n"),
                 "#guest linux,desktop=kde\n-device virtio-gpu-gl-pci,blob=on,"
                 "x-vblank-swap-target=4500,x-vblank-swap-target-zc=3500\n"
                 "-display sdl,gl=on\n");
        QCOMPARE(asked, QStringList({"virtio-gpu-gl-pci"}));
        /* another desktop, or none known, in vitrine's window */
        QCOMPARE(computed("#guest linux,desktop=gnome\n-device virtio-vga-gl\n"
                          "-display dbus,p2p=yes,gl=on\n"),
                 "#guest linux,desktop=gnome\n-device virtio-vga-gl,"
                 "x-vblank-swap-target=6000,x-vblank-swap-target-zc=4500\n"
                 "-display dbus,p2p=yes,gl=on\n");
        /* GNOME in QEMU's window, KDE in vitrine's */
        QCOMPARE(computed("#guest linux,desktop=gnome\n-device virtio-vga-gl\n"
                          "-display sdl,gl=on\n"),
                 "#guest linux,desktop=gnome\n-device virtio-vga-gl,"
                 "x-vblank-swap-target=6000,x-vblank-swap-target-zc=3500\n"
                 "-display sdl,gl=on\n");
        QCOMPARE(computed("#guest linux,desktop=kde\n-device virtio-vga-gl\n"
                          "-display dbus,p2p=yes,gl=on\n"),
                 "#guest linux,desktop=kde\n-device virtio-vga-gl,"
                 "x-vblank-swap-target=4500,x-vblank-swap-target-zc=4500\n"
                 "-display dbus,p2p=yes,gl=on\n");
        QCOMPARE(computed("-device virtio-vga-gl\n"),
                 "-device virtio-vga-gl,x-vblank-swap-target=6000,"
                 "x-vblank-swap-target-zc=3500\n");
        /* the user's values win */
        QCOMPARE(computed("#guest linux,desktop=kde\n"
                          "-device virtio-gpu-gl-pci,x-vblank-swap-target-zc=0\n"),
                 "#guest linux,desktop=kde\n-device virtio-gpu-gl-pci,"
                 "x-vblank-swap-target-zc=0,x-vblank-swap-target=4500\n");
        /* and those of -global, in either form, which QEMU would apply first */
        QCOMPARE(computed("-device virtio-gpu-gl-pci\n"
                          "-global virtio-gpu-gl-pci.x-vblank-swap-target=5000\n"),
                 "-device virtio-gpu-gl-pci,x-vblank-swap-target-zc=3500\n"
                 "-global virtio-gpu-gl-pci.x-vblank-swap-target=5000\n");
        QCOMPARE(computed("-global driver=virtio-gpu-gl-device,property=x-vblank-swap-target-zc,"
                          "value=0\n-device virtio-vga-gl\n"),
                 "-global driver=virtio-gpu-gl-device,property=x-vblank-swap-target-zc,"
                 "value=0\n-device virtio-vga-gl,x-vblank-swap-target=6000\n");
        /* a QEMU without them, or one whose properties are not known */
        QCOMPARE(computed("-device virtio-gpu-gl-pci,blob=on\n", {"blob"}),
                 "-device virtio-gpu-gl-pci,blob=on\n");
        QCOMPARE(computed("-device virtio-gpu-gl-pci\n", {}), "-device virtio-gpu-gl-pci\n");
        QCOMPARE(computed("-device virtio-gpu-gl-pci\n", {"x-vblank-swap-target"}),
                 "-device virtio-gpu-gl-pci,x-vblank-swap-target=6000\n");
        /* other cards: QEMU not even asked */
        asked.clear();
        QCOMPARE(computed("-device virtio-vga\n-device VGA\n-m 1G\n"),
                 "-device virtio-vga\n-device VGA\n-m 1G\n");
        QVERIFY(asked.isEmpty());
    }

    /* The QEMU of the VM tells which properties its card has */
    void computedOnCommandLine()
    {
        const VmRunner runner(id, tmp.path());
        const QString fork = script("fork-qemu", "case \"$2\" in\n"
                                                 "virtio-gpu-gl-pci,help) cat <<EOF\n"
                                                 "virtio-gpu-gl-pci options:\n"
                                                 "  blob=<bool>            - on/off (default: off)\n"
                                                 "  x-vblank-swap-target-zc=<uint32> -  (default: 0)\n"
                                                 "  x-vblank-swap-target=<uint32> -  (default: 6000)\n"
                                                 "EOF\n;;\nesac");
        const QString plain = script("plain-qemu", "echo 'virtio-gpu-gl-pci options:'\n"
                                                   "echo '  blob=<bool>            - on/off'");
        const QString vm = "-device virtio-gpu-gl-pci,blob=on\n#guest linux,desktop=kde\n"
                           "-display dbus,p2p=yes,gl=on\n";

        QCOMPARE(runner.commandLine(ArgsFile::parse("#qemu " + fork + "\n" + vm)).mid(1, 2),
                 QStringList({"-device", "virtio-gpu-gl-pci,blob=on,x-vblank-swap-target=4500,"
                                         "x-vblank-swap-target-zc=4500"}));
        QCOMPARE(runner.commandLine(ArgsFile::parse("#qemu " + plain + "\n" + vm)).mid(1, 2),
                 QStringList({"-device", "virtio-gpu-gl-pci,blob=on"}));
        QCOMPARE(runner.commandLine(ArgsFile::parse("#qemu /nonexistent/qemu\n" + vm)).mid(1, 2),
                 QStringList({"-device", "virtio-gpu-gl-pci,blob=on"}));
    }

    /*
     * Automatic: the desktop's GPU on the rutabaga cards that chose none,
     * where the VM's QEMU has x-render-node; nothing with one GPU
     */
    void renderNode()
    {
        QStringList asked;
        auto props = [&asked](const QStringList &known) {
            return [&asked, known](const QString &driver) {
                asked << driver;
                return known;
            };
        };
        const QStringList rutabaga = {"cross-domain", "x-drm", "x-render-node"};
        auto with = [&](const QString &args, const QString &node,
                        const QStringList &known) {
            return VmRunner::withRenderNode(ArgsFile::parse(args), node, props(known)).toText();
        };
        const QString card = "-vga none\n-device virtio-vga-rutabaga,x-drm=on,cross-domain=on\n";
        const QString node = "/dev/dri/renderD129";

        QCOMPARE(with(card, node, rutabaga),
                 "-vga none\n-device virtio-vga-rutabaga,x-drm=on,cross-domain=on,"
                 "x-render-node=/dev/dri/renderD129\n");
        QCOMPARE(asked, QStringList({"virtio-vga-rutabaga"}));
        /* one GPU: as it is, QEMU not even asked */
        asked.clear();
        QCOMPARE(with(card, "", rutabaga), card);
        QVERIFY(asked.isEmpty());
        /* the VM's choice stays */
        const QString chosen = "-device virtio-vga-rutabaga,cross-domain=on,"
                               "x-render-node=/dev/dri/by-path/pci-0000:7a:00.0-render\n";
        QCOMPARE(with(chosen, node, rutabaga), chosen);
        /* and -global's, in either form, which QEMU gives the card first */
        for (const QString &global :
             {QString("-global virtio-gpu-rutabaga-device.x-render-node=/dev/dri/renderD128\n"),
              QString("-global driver=virtio-vga-rutabaga,property=x-render-node,"
                      "value=/dev/dri/renderD128\n")}) {
            QCOMPARE(with(card + global, node, rutabaga), card + global);
        }
        /* a QEMU without it, or whose properties are not known */
        QCOMPARE(with(card, node, {"cross-domain", "x-drm"}), card);
        QCOMPARE(with(card, node, {}), card);
        /* the two cards of before: the rutabaga one; other cards: not asked */
        const QString twoCards = "-vga std\n-device virtio-gpu-rutabaga-pci,cross-domain=on\n";
        QCOMPARE(with(twoCards, node, rutabaga),
                 "-vga std\n-device virtio-gpu-rutabaga-pci,cross-domain=on,"
                 "x-render-node=/dev/dri/renderD129\n");
        asked.clear();
        QCOMPARE(with("-device virtio-vga-gl\n", node, rutabaga), "-device virtio-vga-gl\n");
        QVERIFY(asked.isEmpty());
    }

    /* The D-Bus display with OpenGL draws the screen on the desktop's GPU, with several */
    void displayRenderNode()
    {
        const QString node = "/dev/dri/renderD129";
        auto with = [](const QString &args, const QString &node) {
            return VmRunner::withDisplayRenderNode(ArgsFile::parse(args), node).toText();
        };

        QCOMPARE(with("-display dbus,p2p=yes,gl=on\n", node),
                 "-display dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD129\n");
        QCOMPARE(with("-display dbus,gl=core\n", node),
                 "-display dbus,gl=core,rendernode=/dev/dri/renderD129\n");
        /* one GPU */
        QCOMPARE(with("-display dbus,p2p=yes,gl=on\n", ""), "-display dbus,p2p=yes,gl=on\n");
        /* the VM's own */
        QCOMPARE(with("-display dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD128\n", node),
                 "-display dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD128\n");
        /* no OpenGL, no EGL; other displays */
        for (const char *display : {"-display dbus,p2p=yes\n", "-display dbus,p2p=yes,gl=off\n",
                                    "-display sdl,gl=on\n", "-display egl-headless\n",
                                    "-m 1G\n"}) {
            QCOMPARE(with(display, node), QString(display));
        }
    }

    /* egl-headless (a 3D card without a window): the card's GPU, else Automatic's; without one,
       QEMU took the first render node /dev/dri listed, an iGPU's beside the GPU */
    void headlessRenderNode()
    {
        const QString automatic = "/dev/dri/renderD129";
        auto with = [](const QString &args, const QString &node) {
            return VmRunner::withHeadlessRenderNode(ArgsFile::parse(args), node).toText();
        };
        /* a rutabaga card's own GPU before Automatic's */
        QCOMPARE(with("-device virtio-vga-rutabaga,x-render-node=/dev/dri/renderD128\n-display egl-headless\n",
                      automatic),
                 "-device virtio-vga-rutabaga,x-render-node=/dev/dri/renderD128\n"
                 "-display egl-headless,rendernode=/dev/dri/renderD128\n");
        /* virgl's card renders in the display's EGL: Automatic's GPU for both */
        QCOMPARE(with("-device virtio-vga-gl\n-display egl-headless\n", automatic),
                 "-device virtio-vga-gl\n-display egl-headless,rendernode=/dev/dri/renderD129\n");
        /* the VM's own */
        QCOMPARE(with("-device virtio-vga-gl\n-display egl-headless,rendernode=/dev/dri/renderD128\n", automatic),
                 "-device virtio-vga-gl\n-display egl-headless,rendernode=/dev/dri/renderD128\n");
        /* one GPU: nothing to choose */
        QCOMPARE(with("-device virtio-vga-gl\n-display egl-headless\n", ""),
                 "-device virtio-vga-gl\n-display egl-headless\n");
        /* other displays: not this one's */
        for (const char *display : {"-display dbus,p2p=yes,gl=on\n", "-display sdl,gl=on\n", "-display none\n"}) {
            QCOMPARE(with(QString("-device virtio-vga-gl\n") + display, automatic),
                     QString("-device virtio-vga-gl\n") + display);
        }
    }

    /* Vitrine's passt on each passt network without a path of its own */
    void passtPath()
    {
        const QString passt = "/s/passt/0123456789abcdef/bin/passt";
        auto with = [](const QString &args, const QString &passt) {
            return VmRunner::withPasstPath(ArgsFile::parse(args), passt).toText();
        };

        /* the New VM dialog's, and its other forms */
        QCOMPARE(with("-netdev passt,id=net0,vhost-user=on,tcp-ports=127.0.0.1/2222:22\n"
                      "-device virtio-net-pci,netdev=net0\n",
                      passt),
                 "-netdev passt,id=net0,vhost-user=on,tcp-ports=127.0.0.1/2222:22,path=" + passt +
                     "\n-device virtio-net-pci,netdev=net0\n");
        QCOMPARE(with("-netdev type=passt,id=net0\n", passt),
                 "-netdev type=passt,id=net0,path=" + passt + '\n');
        QCOMPARE(with("-nic passt,model=e1000e\n", passt),
                 "-nic passt,model=e1000e,path=" + passt + '\n');
        QCOMPARE(with("-netdev passt,id=a\n-netdev passt,id=b,path=/opt/passt\n", passt),
                 "-netdev passt,id=a,path=" + passt + "\n-netdev passt,id=b,path=/opt/passt\n");
        /* QEMU's ,, for a comma in the path */
        QCOMPARE(with("-netdev passt,id=net0\n", "/a,b/passt"),
                 "-netdev passt,id=net0,path=/a,,b/passt\n");
        /* none built: as it was, for the passt of PATH */
        QCOMPARE(with("-netdev passt,id=net0\n", ""), "-netdev passt,id=net0\n");
        /* other networks, and the VM's own passt */
        for (const char *args : {"-netdev passt,id=net0,path=/opt/passt\n",
                                 "-netdev user,id=net0,hostfwd=tcp::2222-:22\n", "-nic user\n",
                                 "-nic none\n", "-netdev tap,id=t0,ifname=tap0\n", "-m 1G\n",
                                 "-netdev {\"type\":\"user\",\"id\":\"net0\"}\n",
                                 "-netdev {\"type\":\"passt\",\"id\":\"net0\",\"path\":\"/opt/passt\"}\n"}) {
            QCOMPARE(with(args, passt), QString(args));
        }
        /* QAPI's JSON */
        const ArgsFile json = VmRunner::withPasstPath(
            ArgsFile::parse("-netdev {\"type\":\"passt\",\"id\":\"net0\",\"vhost-user\":true,"
                            "\"tcp-ports\":[{\"str\":\"127.0.0.1/2222:22\"}]}\n"),
            passt);
        const QJsonObject netdev =
            QJsonDocument::fromJson(json.lines[json.indexOf("netdev")].value.toUtf8()).object();
        QCOMPARE(netdev.value("path").toString(), passt);
        QCOMPARE(netdev.value("id").toString(), "net0");
        QVERIFY(netdev.value("vhost-user").toBool());
        QCOMPARE(netdev.value("tcp-ports").toArray().first()["str"].toString(),
                 "127.0.0.1/2222:22");
    }

    /* The passt of Vitrine's stack, at start, not in the VM's arguments */
    void passtOnCommandLine()
    {
        const QString stack = Paths::stackDir();
        const QString library = stack + "/passt/0123456789abcdef";
        QVERIFY(!QFileInfo::exists(stack + "/current"));
        const auto cleanup = qScopeGuard([&stack] {
            QFile::remove(stack + "/current");
            QDir(stack + "/fedcba9876543210").removeRecursively();
            QDir(stack + "/passt").removeRecursively();
        });
        const auto write = [](const QString &path, const QByteArray &data) {
            QFile f(path);
            return QDir().mkpath(QFileInfo(path).absolutePath()) &&
                   f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
        };
        const ArgsFile args = ArgsFile::parse(
            "-netdev passt,id=net0,vhost-user=on\n-device virtio-net-pci,netdev=net0\n");
        const VmRunner runner(id, tmp.path());
        const auto netdev = [&runner, &args]() {
            const QStringList command = runner.commandLine(args);
            return command.value(command.indexOf("-netdev") + 1);
        };

        /* no stack: QEMU runs the passt of PATH */
        QCOMPARE(netdev(), "passt,id=net0,vhost-user=on");
        /* a build of an older Vitrine, without passt */
        QVERIFY(write(stack + "/fedcba9876543210/share/vitrine/stack.conf", "STAMP=" +
                                                                                QByteArray(64, 'f') +
                                                                                '\n'));
        QVERIFY(QFile::link("fedcba9876543210", stack + "/current"));
        QCOMPARE(netdev(), "passt,id=net0,vhost-user=on");
        /* one with it: its passt, for the QEMU of PATH too */
        QVERIFY(write(stack + "/fedcba9876543210/share/vitrine/stack.conf",
                      "STAMP=" + QByteArray(64, 'f') + "\nPASST_PREFIX=" + library.toUtf8() + '\n'));
        QVERIFY(write(library + "/bin/passt", "#!/bin/sh\n"));
        QVERIFY(QFile::setPermissions(library + "/bin/passt",
                                      QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        /* its folder without its manifest: a build that did not end */
        QCOMPARE(netdev(), "passt,id=net0,vhost-user=on");
        QVERIFY(write(library + "/share/vitrine/passt.conf", "KEY=" + QByteArray(64, 'e') + '\n'));
        QCOMPARE(netdev(), "passt,id=net0,vhost-user=on,path=" + library + "/bin/passt");
        QCOMPARE(args.toText(),
                 "-netdev passt,id=net0,vhost-user=on\n-device virtio-net-pci,netdev=net0\n");
    }

    /*
     * The command line on a fake host: with one GPU as it was; with two,
     * Automatic and the display on the desktop's GPU, the VM's choice kept,
     * the display on the desktop's GPU whatever the card renders on
     */
    void gpusOnCommandLine()
    {
        QTemporaryDir hosts;
        const VmRunner runner(id, tmp.path());
        const QString rutabagaQemu =
            script("rutabaga-qemu", "case \"$2\" in\n"
                                    "virtio-vga-rutabaga,help) cat <<EOF\n"
                                    "virtio-vga-rutabaga options:\n"
                                    "  cross-domain=<bool>    - on/off (default: off)\n"
                                    "  x-drm=<bool>           - on/off (default: off)\n"
                                    "  x-render-node=<str>\n"
                                    "EOF\n;;\nesac");
        const QString olderQemu =
            script("older-rutabaga-qemu", "case \"$2\" in\n"
                                          "virtio-vga-rutabaga,help) cat <<EOF\n"
                                          "virtio-vga-rutabaga options:\n"
                                          "  cross-domain=<bool>    - on/off (default: off)\n"
                                          "  x-drm=<bool>           - on/off (default: off)\n"
                                          "EOF\n;;\nesac");
        const QString nested = "-vga none\n-device virtio-vga-rutabaga,x-drm=on,cross-domain=on\n"
                               "-display dbus,p2p=yes,gl=on\n";
        const QString mainLine = "-device virtio-vga-gl,blob=on\n-display dbus,p2p=yes,gl=on\n";
        /* the VM's card and display, as QEMU gets them */
        auto lines = [&runner](const QString &qemu, const QString &args) {
            const QStringList c =
                runner.commandLine(ArgsFile::parse("#qemu " + qemu + "\n" + args));
            return QStringList(
                {c.value(c.indexOf("-device") + 1), c.value(c.indexOf("-display") + 1)});
        };
        const auto restore = qScopeGuard([this]() {
            FakeGpus(tmp.filePath("no-gpus")).use();
            HostGpus::setDesktopDevice(std::nullopt);
        });

        /* one GPU: as it was */
        FakeGpus laptop(hosts.filePath("laptop"));
        laptop.laptop();
        laptop.use();
        QCOMPARE(lines(rutabagaQemu, nested),
                 QStringList({"virtio-vga-rutabaga,x-drm=on,cross-domain=on,wayland-socket-path=" +
                                  runDir + "/nested.sock",
                              "dbus,p2p=yes,gl=on"}));
        QCOMPARE(lines(rutabagaQemu, mainLine),
                 QStringList({"virtio-vga-gl,blob=on", "dbus,p2p=yes,gl=on"}));

        /* two: the desktop's, by boot_vga (the AMD iGPU), then the compositor's (the B50) */
        FakeGpus desktop(hosts.filePath("desktop"));
        desktop.desktop();
        desktop.use();
        QCOMPARE(lines(rutabagaQemu, nested),
                 QStringList({"virtio-vga-rutabaga,x-drm=on,cross-domain=on,wayland-socket-path=" +
                                  runDir + "/nested.sock,x-render-node=/dev/dri/renderD128",
                              "dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD128"}));
        HostGpus::setDesktopDevice(makedev(226, 0));
        QCOMPARE(lines(rutabagaQemu, nested),
                 QStringList({"virtio-vga-rutabaga,x-drm=on,cross-domain=on,wayland-socket-path=" +
                                  runDir + "/nested.sock,x-render-node=/dev/dri/renderD129",
                              "dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD129"}));
        /* the main line: the display alone */
        QCOMPARE(lines(rutabagaQemu, mainLine),
                 QStringList({"virtio-vga-gl,blob=on",
                              "dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD129"}));
        /* the VM's choice: kept, the display on the desktop's all the same */
        QString chosen = nested;
        chosen.replace("cross-domain=on\n",
                       "cross-domain=on,x-render-node=/dev/dri/by-path/pci-0000:7a:00.0-render\n");
        QCOMPARE(lines(rutabagaQemu, chosen),
                 QStringList({"virtio-vga-rutabaga,x-drm=on,cross-domain=on,"
                              "x-render-node=/dev/dri/by-path/pci-0000:7a:00.0-render,"
                              "wayland-socket-path=" + runDir + "/nested.sock",
                              "dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD129"}));
        /* a QEMU without x-render-node: the card as it was */
        QCOMPARE(lines(olderQemu, nested),
                 QStringList({"virtio-vga-rutabaga,x-drm=on,cross-domain=on,wayland-socket-path=" +
                                  runDir + "/nested.sock",
                              "dbus,p2p=yes,gl=on,rendernode=/dev/dri/renderD129"}));
        /* -global's choice */
        QCOMPARE(lines(rutabagaQemu, nested + "-global virtio-vga-rutabaga.x-render-node="
                                              "/dev/dri/renderD128\n")
                     .first(),
                 "virtio-vga-rutabaga,x-drm=on,cross-domain=on,wayland-socket-path=" + runDir +
                     "/nested.sock");
        /* SDL's window: the card only */
        QString sdl = nested;
        sdl.replace("dbus,p2p=yes,gl=on", "sdl");
        QCOMPARE(lines(rutabagaQemu, sdl).last(), "sdl");
    }

    /*
     * The guest's KWin imports the apps' shared-memory windows (the word
     * crosvm_desktop_guest_dmabuf=1) but where the card renders on an AMD
     * GPU with 4 GiB or more of its own memory: Automatic's GPU, the VM's
     * choice, -global's, else the renderer's own.  The card keeps its
     * x-guest-dmabuf; the run's log says why the word is not there.
     */
    void guestImportOnCommandLine()
    {
        QTemporaryDir hosts;
        const QString qemu =
            script("import-qemu", "case \"$2\" in\n"
                                  "virtio-vga-rutabaga,help) cat <<EOF\n"
                                  "virtio-vga-rutabaga options:\n"
                                  "  cross-domain=<bool>    - on/off (default: off)\n"
                                  "  x-drm=<bool>           - on/off (default: off)\n"
                                  "  x-guest-dmabuf=<bool>  - on/off (default: on)\n"
                                  "  x-render-node=<str>\n"
                                  "EOF\n;;\nesac");
        const QString nested = "#qemu " + qemu + "\n-vga none\n"
                               "-device virtio-vga-rutabaga,x-drm=on,cross-domain=on,"
                               "x-guest-dmabuf=on\n-display dbus,p2p=yes,gl=on\n";
        const VmRunner runner(id, tmp.path());
        /* fw_cfg's words have the import's; the card its x-guest-dmabuf=on */
        const auto imports = [&runner](const QString &args) {
            const QStringList c = runner.commandLine(ArgsFile::parse(args));
            const QString words = c.value(c.indexOf("-fw_cfg") + 1);
            if (!words.contains("string=crosvm_desktop=1") ||
                !c.value(c.indexOf("-device") + 1).contains("x-guest-dmabuf=on")) {
                return std::optional<bool>();
            }
            return std::optional<bool>(words.contains("crosvm_desktop_guest_dmabuf=1"));
        };
        const auto restore = qScopeGuard([this]() {
            FakeGpus(tmp.filePath("no-gpus")).use();
            HostGpus::setDesktopDevice(std::nullopt);
        });

        /* the laptop's APU */
        FakeGpus laptop(hosts.filePath("laptop"));
        laptop.laptop();
        laptop.use();
        QCOMPARE(imports(nested), true);

        /* an RX 6900 XT, the firmware's screen, beside the processor's own GPU */
        FakeGpus amd(hosts.filePath("amd"));
        amd.gpu("0000:03:00.0", "0x1002", "0x73bf", "amdgpu", true, 0, 128);
        amd.vram("0000:03:00.0", 16LL << 30);
        amd.gpu("0000:7a:00.0", "0x1002", "0x164e", "amdgpu", false, 1, 129);
        amd.vram("0000:7a:00.0", 512LL << 20);
        amd.use();
        /* Automatic: the desktop's, the 6900 XT */
        QCOMPARE(imports(nested), false);
        /* the VM's choice, or -global's: the iGPU */
        QString chosen = nested;
        chosen.replace("x-guest-dmabuf=on\n",
                       "x-guest-dmabuf=on,x-render-node=/dev/dri/by-path/pci-0000:7a:00.0-render\n");
        QCOMPARE(imports(chosen), true);
        QCOMPARE(imports(nested + "-global virtio-vga-rutabaga.x-render-node=/dev/dri/renderD129\n"),
                 true);
        /* the card line's choice before -global's, as QEMU applies them */
        QCOMPARE(imports(chosen + "-global virtio-vga-rutabaga.x-render-node=/dev/dri/renderD128\n"),
                 true);

        /* an Arc Pro B50 beside the processor's AMD GPU, the firmware's screen */
        FakeGpus desktop(hosts.filePath("desktop"));
        desktop.desktop();
        desktop.use();
        QCOMPARE(imports(nested), true);
        /* the desktop on the B50: Automatic takes it */
        HostGpus::setDesktopDevice(makedev(226, 0));
        QCOMPARE(imports(nested), false);
        HostGpus::setDesktopDevice(std::nullopt);
        QString b50 = nested;
        b50.replace("x-guest-dmabuf=on\n",
                    "x-guest-dmabuf=on,x-render-node=/dev/dri/by-path/pci-0000:03:00.0-render\n");
        QCOMPARE(imports(b50), false);

        /* Intel's GPU in the processor, alone: the renderer's choice */
        FakeGpus intel(hosts.filePath("intel"));
        intel.gpu("0000:00:02.0", "0x8086", "0x7d51", "xe", true, 0, 128);
        intel.use();
        QCOMPARE(imports(nested), true);

        /* the 6900 XT alone, with a QEMU that takes no x-render-node: the renderer's choice */
        FakeGpus one(hosts.filePath("one"));
        one.gpu("0000:03:00.0", "0x1002", "0x73bf", "amdgpu", true, 0, 128);
        one.vram("0000:03:00.0", 16LL << 30);
        one.use();
        QString older = nested;
        older.replace(qemu, script("older-import-qemu",
                                   "case \"$2\" in\n"
                                   "virtio-vga-rutabaga,help) cat <<EOF\n"
                                   "virtio-vga-rutabaga options:\n"
                                   "  cross-domain=<bool>    - on/off (default: off)\n"
                                   "  x-drm=<bool>           - on/off (default: off)\n"
                                   "  x-guest-dmabuf=<bool>  - on/off (default: on)\n"
                                   "EOF\n;;\nesac"));
        QCOMPARE(imports(older), false);

        /* the run's log says why, a run on the laptop nothing */
        const auto logOf = [this](const QString &args) {
            VmRunner run(id, tmp.path());
            run.start(ArgsFile::parse(args));
            [&run]() { QTRY_COMPARE(run.state(), VmRunner::State::Stopped); }();
            return read(run.logPath());
        };
        const QString note = "vitrine: the nested desktop's KWin uploads the apps' shared-memory "
                             "windows instead of importing them (no "
                             "crosvm_desktop_guest_dmabuf=1): the card renders on ";
        amd.use();
        QString log = logOf(nested);
        QVERIFY2(log.contains(note) && log.contains(", an AMD GPU with 16 GiB of its own memory, "
                                                    "which would read them over PCIe at each "
                                                    "frame\n"),
                 qPrintable(log));
        desktop.use();
        HostGpus::setDesktopDevice(makedev(226, 0));
        log = logOf(nested);
        QVERIFY2(log.contains(note) && log.contains(", a dedicated Intel GPU, which would read them "
                                                    "over PCIe at each frame\n"),
                 qPrintable(log));
        HostGpus::setDesktopDevice(std::nullopt);
        laptop.use();
        log = logOf(nested);
        QVERIFY2(log.startsWith("vitrine: ") && !log.contains(note), qPrintable(log));
    }

    /*
     * A GPU chosen that cannot be used here: the VM does not start, and says
     * why in plain words, before QEMU would in its own
     */
    void renderNodeProblems()
    {
        QTemporaryDir hosts;
        FakeGpus host(hosts.path());
        host.laptop();
        host.gpu("0000:01:00.0", "0x10de", "0x2684", "nvidia", false, 0, 129);
        host.use();
        const auto restore = qScopeGuard([this]() { FakeGpus(tmp.filePath("no-gpus")).use(); });
        auto problem = [](const QString &args) {
            return VmRunner::renderNodeProblem(ArgsFile::parse(args));
        };
        const QString card = "-device virtio-vga-rutabaga,x-drm=on,cross-domain=on,x-render-node=";

        QCOMPARE(problem("-device virtio-vga-rutabaga,x-drm=on,cross-domain=on\n"), "");
        QCOMPARE(problem(card + "/dev/dri/by-path/pci-0000:65:00.0-render\n"), "");
        QCOMPARE(problem(card + "/dev/dri/renderD128\n"), "");
        QCOMPARE(problem(card + "/dev/dri/by-path/pci-0000:03:00.0-render\n"),
                 "The GPU chosen for this VM is not on this computer (PCI 03:00.0): choose "
                 "another GPU, or Automatic, in its Display settings.");
        QCOMPARE(problem("-global virtio-vga-rutabaga.x-render-node=/dev/dri/renderD200\n"),
                 "The GPU chosen for this VM is not on this computer (/dev/dri/renderD200): "
                 "choose another GPU, or Automatic, in its Display settings.");
        QVERIFY(problem(card + "/dev/dri/card1\n").contains("is not a GPU's render node"));
        /* a GPU without native context, for a card that asks for it */
        const QString nvidia = problem(card + "/dev/dri/renderD129\n");
        QVERIFY2(nvidia.contains("has no native context in Vitrine's QEMU (its driver: nvidia)"),
                 qPrintable(nvidia));
        QCOMPARE(problem("-device virtio-vga-rutabaga,cross-domain=on,"
                         "x-render-node=/dev/dri/renderD129\n"),
                 "");

        /* start() refuses it, QEMU never run */
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);
        runner.start(ArgsFile::parse(QByteArray(kHeadless) + card.toUtf8() +
                                     "/dev/dri/by-path/pci-0000:03:00.0-render\n"));
        QCOMPARE(failed.size(), 1);
        QVERIFY(failed[0][0].toString().contains("is not on this computer"));
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
        QCOMPARE(runner.pid(), 0);
    }

    /* A QEMU that could not answer once, e.g. on a host short of memory, is
       asked again; the run's log says what its card went without */
    void failedProbesAreNotKept()
    {
        VmRunner runner(id, tmp.path());
        const QByteArray once = tmp.filePath("answered-once").toUtf8();
        const QString qemu = script("flaky-qemu", "case \"$2\" in\n"
                                                  "*,help)\n"
                                                  "  [ -e " + once + " ] || { : > " + once + "; "
                                                  "echo 'out of memory' >&2; exit 1; }\n"
                                                  "  echo 'virtio-gpu-gl-pci options:'\n"
                                                  "  echo '  x-vblank-swap-target=<uint32>'\n"
                                                  "  exit 0 ;;\n"
                                                  "esac\n"
                                                  "exit 1");
        const ArgsFile args = ArgsFile::parse("#qemu " + qemu + "\n-device virtio-gpu-gl-pci\n");

        QFile::remove(QString::fromUtf8(once));
        runner.start(args);
        QTRY_COMPARE(runner.state(), VmRunner::State::Stopped);
        const QString log = read(runner.logPath());
        QVERIFY2(log.contains("vitrine: cannot read the properties of virtio-gpu-gl-pci from " +
                              qemu + " (out of memory)"),
                 qPrintable(log));
        QCOMPARE(runner.commandLine(args).mid(1, 2),
                 QStringList({"-device", "virtio-gpu-gl-pci,x-vblank-swap-target=6000"}));
    }

    /* QEMU's environment: no RTKit, the SDL window's settings (zero copy for
       KDE guests), then #env */
    void environment()
    {
        QCOMPARE(VmRunner::environment(ArgsFile::parse("#guest linux,desktop=kde\n"
                                                       "-display sdl,gl=on\n")),
                 QStringList({"DISABLE_RTKIT=1", "QEMU_SDL_POLL_FOCUSED=1",
                              "QEMU_SDL_ZERO_COPY=1", "QEMU_SDL_ZC_TILED=explicit"}));
        QCOMPARE(VmRunner::environment(ArgsFile::parse(
                     "#guest linux,desktop=kde\n-display sdl,gl=on\n"
                     "#env QEMU_SDL_ZERO_COPY=0\n#env A=b\n")),
                 QStringList({"DISABLE_RTKIT=1", "QEMU_SDL_POLL_FOCUSED=1",
                              "QEMU_SDL_ZC_TILED=explicit", "QEMU_SDL_ZERO_COPY=0", "A=b"}));
        /* other guests, or none known: copies, unless the VM asks */
        QCOMPARE(VmRunner::environment(ArgsFile::parse("#guest linux,desktop=gnome\n"
                                                       "-display sdl,gl=on\n")),
                 QStringList({"DISABLE_RTKIT=1", "QEMU_SDL_POLL_FOCUSED=1"}));
        QCOMPARE(VmRunner::environment(ArgsFile::parse("-display sdl,gl=on\n")),
                 QStringList({"DISABLE_RTKIT=1", "QEMU_SDL_POLL_FOCUSED=1"}));
        QCOMPARE(VmRunner::environment(ArgsFile::parse("#guest linux,desktop=gnome\n"
                                                       "-display sdl,gl=on\n"
                                                       "#env QEMU_SDL_ZERO_COPY=1\n")),
                 QStringList({"DISABLE_RTKIT=1", "QEMU_SDL_POLL_FOCUSED=1",
                              "QEMU_SDL_ZERO_COPY=1"}));
        QCOMPARE(VmRunner::environment(ArgsFile::parse("-display dbus,p2p=yes,gl=on\n")),
                 QStringList({"DISABLE_RTKIT=1"}));
        QCOMPARE(VmRunner::environment(ArgsFile::parse("-display gtk\n#env A=b\n")),
                 QStringList({"DISABLE_RTKIT=1", "A=b"}));
    }

    /* The environment as the log and Show Command Line print it: a shell
       must take it as assignments, with the values QEMU gets */
    void environmentForAShell()
    {
        const QStringList env = VmRunner::environment(ArgsFile::parse(
            "-display gtk\n#env PULSE_PROP=media.role=game application.name=vm\n"
            "#env EMPTY=\n#env TILDE=~/x\n#env QUOTE=it's $HOME\n#env PLAIN=1\n"));
        const QStringList assignments = VmRunner::shellAssignments(env);

        QCOMPARE(assignments,
                 QStringList({"DISABLE_RTKIT=1",
                              "PULSE_PROP='media.role=game application.name=vm'", "EMPTY=''",
                              "TILDE='~/x'", "QUOTE='it'\\''s $HOME'", "PLAIN=1"}));
        QProcess sh;
        sh.start("/bin/sh", {"-c", assignments.join(' ') +
                                       " printenv PULSE_PROP EMPTY TILDE QUOTE PLAIN"});
        QVERIFY(sh.waitForFinished(10000));
        QCOMPARE(sh.exitCode(), 0);
        QCOMPARE(QString::fromUtf8(sh.readAllStandardOutput()),
                 "media.role=game application.name=vm\n\n~/x\nit's $HOME\n1\n");
    }

    /*
     * The port of the guest agent, qemu-ga, for Shut Down and the shares to
     * mount: every VM with PCI on x86-64 and ARM gets it, unless it has its
     * own.  First on the guest tools' controller with shares to mount, as it
     * always was; else on a controller of its own after the agent's, so that
     * a running state saved without it still loads
     */
    void agentPort()
    {
        const VmRunner runner(id, tmp.path());
        const QStringList plain = runner.commandLine(ArgsFile::parse("-m 1G\n"));
        const QStringList mount = runner.commandLine(
            ArgsFile::parse("-m 1G\n#share tag=pub,path=/home/x,mount=/mnt/pub\n"));
        const QStringList noMount = runner.commandLine(
            ArgsFile::parse("-m 1G\n#share tag=pub,path=/home/x\n"));
        const QStringList own = runner.commandLine(ArgsFile::parse(
            "-m 1G\n#share tag=pub,path=/home/x,mount=/mnt/pub\n"
            "-device virtserialport,chardev=ga,name=org.qemu.guest_agent.0\n"));
        const QString chardev = "socket,id=vitrine-ga,path=" + runDir + "/qga.sock,server=on,wait=off";
        const QString first = "virtserialport,bus=vitrine-serial.0,chardev=vitrine-ga,"
                              "name=org.qemu.guest_agent.0,id=vitrine-ga-port";
        const QString after = "virtserialport,bus=vitrine-ga-serial.0,chardev=vitrine-ga,"
                              "name=org.qemu.guest_agent.0,id=vitrine-ga-port";
        auto count = [](const QStringList &command, const QString &what) {
            return command.filter(what).size();
        };

        for (const QStringList &command : {plain, mount, noMount}) {
            QVERIFY(command.contains(chardev));
            QCOMPARE(count(command, "name=org.qemu.guest_agent.0"), 1);
            QCOMPARE(count(command, "name=org.vitrine.agent.0"), 1);
        }
        QVERIFY(mount.contains(first));
        QCOMPARE(count(mount, "virtio-serial-pci"), 1);
        for (const QStringList &command : {plain, noMount}) {
            QVERIFY(command.contains(after));
            QCOMPARE(count(command, "virtio-serial-pci"), 2);
            QVERIFY(command.indexOf("virtio-serial-pci,id=vitrine-ga-serial") >
                    command.indexOf(command.filter("name=org.vitrine.agent.0").first()));
        }
        /* -smbios more, a controller less */
        QCOMPARE(mount.size(), noMount.size());
        QVERIFY(!own.join(' ').contains("vitrine-ga"));
        QCOMPARE(count(own, "virtio-serial-pci,id=vitrine-serial"), 1);
        /* no PCI, or a target without the controller: neither port */
        for (const QString &args : {QString("-machine isapc\n"), QString("-machine microvm\n"),
                                    QString("#qemu /opt/qemu/bin/qemu-system-ppc64\n")}) {
            const QStringList command = runner.commandLine(ArgsFile::parse(args));
            QCOMPARE(count(command, "virtio-serial-pci"), 0);
            QVERIFY(!command.contains(chardev));
        }
        /* but qemu-ga's for shares to mount, on any target, as always */
        const QStringList ppc = runner.commandLine(ArgsFile::parse(
            "#qemu /opt/qemu/bin/qemu-system-ppc64\n#share tag=pub,path=/home/x,mount=/mnt/pub\n"));
        QVERIFY(ppc.contains(first));
        QCOMPARE(count(ppc, "virtio-serial-pci"), 1);
        QCOMPARE(count(ppc, "name=org.vitrine.agent.0"), 0);
        QCOMPARE(runner.guestAgentSocket(), "");    // not running
    }

    /*
     * Shut Down asks qemu-ga through the VM's own port when it has one: the
     * socket QEMU listens on, a relative path in the VM's folder.  Closed in
     * the guest (no guest here): the power button at once, not after
     * qemu-ga's silence
     */
    void ownGuestAgent()
    {
        using Way = GuestShutdown::Way;
        auto *runner = new VmRunner(id, tmp.path());
        QList<Way> ways;
        connect(runner, &VmRunner::shutdownWayChanged, this, [&ways](Way way) { ways << way; });
        const QString socket = tmp.filePath(id + "-ga.sock");
        const auto removeSocket = qScopeGuard([&socket]() { QFile::remove(socket); });

        runner->start(ArgsFile::parse(QString(kHeadless) +
                                      "-chardev socket,id=myga,path=" + id +
                                      "-ga.sock,server=on,wait=off\n"
                                      "-device virtio-serial-pci\n"
                                      "-device virtserialport,chardev=myga,"
                                      "name=org.qemu.guest_agent.0\n"));
        QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Running, 20000);
        QCOMPARE(runner->guestAgentSocket(), socket);
        QVERIFY(QFileInfo::exists(socket));
        QVERIFY(!read(runner->logPath()).contains("vitrine-ga"));

        QElapsedTimer clock;
        clock.start();
        runner->powerdown();
        QTRY_COMPARE(runner->shutdownWay(), Way::PowerButton);
        QVERIFY2(clock.elapsed() < 2000, qPrintable(QString::number(clock.elapsed())));
        QCOMPARE(ways, QList<Way>{Way::PowerButton});

        runner->forceOff();
        QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Stopped, 15000);
        QCOMPARE(runner->guestAgentSocket(), "");
        QCOMPARE(runner->shutdownWay(), Way::None);
        delete runner;
    }

    /*
     * What the guest runs, from qemu-ga: asked for a guest found running
     * whose agent's port is open, and at each boot, as qemu-ga opens its
     * port, before the shares are mounted on the same connection (QEMU's
     * socket takes one client at a time)
     */
    void guestOsInfo()
    {
        const QString share = tmp.filePath(id + "-share");
        QVERIFY(QDir().mkpath(share));
        const ArgsFile args = ArgsFile::parse(QString("-machine q35\n#share tag=pub,path=%1,"
                                                      "mount=/mnt/pub\n").arg(share));
        const QStringList command = VmRunner(id, tmp.path()).commandLine(args);
        const QString chardev = "socket,id=vitrine-ga,path=" + runDir + "/qga.sock,server=on,"
                                "wait=off";
        QVERIFY(command.contains(chardev));
        FakeMonitor monitor(runDir + "/qmp.sock");
        FakeQga qga(runDir + "/qga.sock");
        QProcess qemu;
        /* the QEMU of a vitrine that added qemu-ga's port, found running */
        QVERIFY(startStandIn(qemu, FAKE_QEMU, {"-chardev", chardev, "-qmp",
                                               command[command.size() - 3]}));
        QFile pid(runDir + "/qemu.pid"), kept(runDir + "/run.args");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemu.processId()) + '\n');
        pid.close();
        QVERIFY(kept.open(QIODevice::WriteOnly));
        kept.write(args.toText().toUtf8());
        kept.close();
        const auto end = qScopeGuard([&]() {
            qemu.kill();
            qemu.waitForFinished();
        });

        VmRunner runner(id, tmp.path());
        QList<QJsonObject> said;
        QSignalSpy mounted(&runner, &VmRunner::sharesMounted);
        connect(&runner, &VmRunner::guestOsInfo, this,
                [&said](const QJsonObject &info) { said << info; });
        runner.attach(args);
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        QCOMPARE(runner.guestAgentSocket(), runDir + "/qga.sock");
        /* found running: asked, the shares left as they are */
        QTRY_COMPARE(said.size(), 1);
        QCOMPARE(said.first()["id"].toString(), "fedora");
        QCOMPARE(said.first()["version-id"].toString(), "44");
        QCOMPARE(qga.executed(), QStringList{"guest-get-osinfo"});
        QTest::qWait(100);
        QVERIFY(mounted.isEmpty());

        /* the guest booted again: asked again, then the shares, on one connection */
        qga.osInfo = QJsonObject{{"id", "arch"}, {"pretty-name", "Arch Linux"}};
        monitor.event("VSERPORT_CHANGE", {{"id", "vitrine-ga-port"}, {"open", true}});
        QTRY_COMPARE(mounted.size(), 1);
        QCOMPARE(mounted.first().at(0).toStringList(), QStringList{"/mnt/pub"});
        QCOMPARE(said.size(), 2);
        QCOMPARE(said.last()["id"].toString(), "arch");
        QCOMPARE(qga.executed(), QStringList({"guest-get-osinfo", "guest-get-osinfo",
                                              "guest-exec", "guest-exec-status"}));
        QCOMPARE(qga.commands[1].first, qga.commands[3].first);
        QCOMPARE(qga.connections, 2);
        /* another port's opening (the guest tools' agent's): no question */
        monitor.event("VSERPORT_CHANGE", {{"id", "vitrine-agent-port"}, {"open", true}});
        QTest::qWait(200);
        QCOMPARE(said.size(), 2);
        QCOMPARE(qga.connections, 2);
    }

    /*
     * The guest mounts something of its own on a share's folder, which takes
     * the place of systemd's unit from the credential, and SELinux keeps
     * qemu-ga from mounting it: the problem says what to remove (2026-10-30)
     */
    void shareTakenInGuest()
    {
        const QString share = tmp.filePath(id + "-share");
        QVERIFY(QDir().mkpath(share));
        const ArgsFile args = ArgsFile::parse(QString("-machine q35\n#share tag=pub,path=%1,"
                                                      "mount=/mnt/my pub\n").arg(share));
        const QStringList command = VmRunner(id, tmp.path()).commandLine(args);
        const QString chardev = "socket,id=vitrine-ga,path=" + runDir + "/qga.sock,server=on,"
                                "wait=off";
        QVERIFY(command.contains(chardev));
        FakeMonitor monitor(runDir + "/qmp.sock");
        FakeQga qga(runDir + "/qga.sock");
        QProcess qemu;
        QVERIFY(startStandIn(qemu, FAKE_QEMU, {"-chardev", chardev, "-qmp",
                                               command[command.size() - 3]}));
        QFile pid(runDir + "/qemu.pid"), kept(runDir + "/run.args");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemu.processId()) + '\n');
        pid.close();
        QVERIFY(kept.open(QIODevice::WriteOnly));
        kept.write(args.toText().toUtf8());
        kept.close();
        const auto end = qScopeGuard([&]() {
            qemu.kill();
            qemu.waitForFinished();
        });
        VmRunner runner(id, tmp.path());
        QSignalSpy mounted(&runner, &VmRunner::sharesMounted);
        runner.attach(args);
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        /* each boot (qemu-ga opens its port): the script ends as given */
        auto boot = [&](int code, const QByteArray &out) {
            qga.execStatus = QJsonObject{{"exited", true}, {"exitcode", code},
                                         {"out-data", QString::fromLatin1(out.toBase64())}};
            const qsizetype before = mounted.size();
            monitor.event("VSERPORT_CHANGE", {{"id", "vitrine-ga-port"}, {"open", true}});
            if (!QTest::qWaitFor([&]() { return mounted.size() > before; })) {
                return QStringList{"no answer"};
            }
            return mounted.last().at(1).toStringList();
        };

        /* a unit file for the folder: its path, and how to remove it */
        QStringList problems = boot(78, "unit /etc/systemd/system/mnt-my\\x20pub.mount\n");
        QCOMPARE(problems.size(), 1);
        QVERIFY2(problems.first().startsWith("/mnt/my pub: the guest has a unit of its own for "
                                             "this folder, /etc/systemd/system/"
                                             "mnt-my\\x20pub.mount, which takes the place"),
                 qPrintable(problems.first()));
        QVERIFY2(problems.first().endsWith("\nsudo systemctl disable --now mnt-my\\x20pub.mount\n"
                                           "sudo rm /etc/systemd/system/mnt-my\\x20pub.mount\n"
                                           "sudo systemctl daemon-reload\n"
                                           "sudo systemctl start mnt-my\\x20pub.mount"),
                 qPrintable(problems.first()));
        QVERIFY(mounted.last().at(0).toStringList().isEmpty());
        /* the script's arguments: the tag and the folder as mountinfo and fstab write them */
        const QJsonArray arg = qga.execArgs.last()["arg"].toArray();
        QCOMPARE(arg.size(), 7);
        QCOMPARE(arg[2].toString(), "pub");
        QCOMPARE(arg[3].toString(), "/mnt/my pub");
        QCOMPARE(arg[5].toString(), "pub");
        QCOMPARE(arg[6].toString(), "/mnt/my\\040pub");

        /* an /etc/fstab line for the folder with another source */
        problems = boot(78, "fstab host_share\n");
        QCOMPARE(problems.size(), 1);
        QVERIFY2(problems.first().startsWith("/mnt/my pub: the guest's /etc/fstab mounts "
                                             "host_share on this folder"),
                 qPrintable(problems.first()));

        /* nothing found: SELinux alone, with the line for a guest's fstab */
        problems = boot(77, "");
        QCOMPARE(problems.size(), 1);
        QVERIFY2(problems.first().contains("SELinux keeps the guest agent from mounting it. "
                                           "Mount it with this line in the guest's /etc/fstab:\n"
                                           "pub /mnt/my\\040pub virtiofs nofail 0 0"),
                 qPrintable(problems.first()));

        /* mounted */
        problems = boot(0, "");
        QVERIFY(problems.isEmpty());
        QCOMPARE(mounted.last().at(0).toStringList(), QStringList{"/mnt/my pub"});
    }

    /*
     * The Send Key menu's combinations: QMP's send-key with QEMU's key
     * names, whatever shows the VM's screen (2026-10-30: the menu was off
     * for a VM in QEMU's own window); while stopped, an error at once
     */
    void sendKeys()
    {
        const ArgsFile args = ArgsFile::parse("-machine q35\n-display sdl\n");
        const QStringList command = VmRunner(id, tmp.path()).commandLine(args);
        FakeMonitor monitor(runDir + "/qmp.sock");
        QProcess qemu;
        QVERIFY(startStandIn(qemu, FAKE_QEMU, {"-qmp", command[command.size() - 3]}));
        QFile pid(runDir + "/qemu.pid"), kept(runDir + "/run.args");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemu.processId()) + '\n');
        pid.close();
        QVERIFY(kept.open(QIODevice::WriteOnly));
        kept.write(args.toText().toUtf8());
        kept.close();
        const auto end = qScopeGuard([&]() {
            qemu.kill();
            qemu.waitForFinished();
        });
        VmRunner runner(id, tmp.path());
        runner.attach(args);
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);

        QString error = "no answer";
        runner.sendKeys({"ctrl", "alt", "f3"}, [&error](const QString &e) { error = e; });
        QTRY_COMPARE(error, QString());
        const qsizetype i = monitor.commands.lastIndexOf("send-key");
        QVERIFY(i >= 0);
        QCOMPARE(monitor.arguments[i]["keys"].toArray(),
                 QJsonArray({QJsonObject{{"type", "qcode"}, {"data", "ctrl"}},
                             QJsonObject{{"type", "qcode"}, {"data", "alt"}},
                             QJsonObject{{"type", "qcode"}, {"data", "f3"}}}));

        VmRunner stopped(id + "-stopped", tmp.path());
        QString why;
        stopped.sendKeys({"ctrl", "alt", "f3"}, [&why](const QString &e) { why = e; });
        QVERIFY(!why.isEmpty());
    }

    /*
     * A refcount cache for the whole file on writable qcow2 images, for
     * savevm, loadvm and delvm: QEMU's 4 blocks flushed a large, scattered
     * image for nearly every cluster of a snapshot (2026-10-30)
     */
    void refcountCache()
    {
        const QString dir = tmp.filePath("refcount");
        QVERIFY(QDir().mkpath(dir));
        QFile big(dir + "/big.qcow2");
        /* 600 GiB of file, sparse: 18.75 MiB of refcounts */
        QVERIFY(big.open(QIODevice::WriteOnly) && big.resize(600LL << 30));
        big.close();
        const ArgsFile args = ArgsFile::parse(
            "-drive file=disk.qcow2,format=qcow2,if=none,id=disk0,discard=unmap\n"
            "-drive file=big.qcow2,format=qcow2,if=virtio\n"
            "-drive file=raw.img,format=raw,if=virtio\n"
            "-drive file=base.qcow2,format=qcow2,if=virtio,readonly=on\n"
            "-drive file=temp.qcow2,format=qcow2,if=virtio,snapshot=on\n"
            "-drive file=own.qcow2,format=qcow2,if=virtio,cache-size=8M\n"
            "-drive file=own.qcow2,format=qcow2,if=virtio,refcount-cache-size=1M\n"
            "-drive if=pflash,format=qcow2,unit=1,file=OVMF_VARS_4M.qcow2\n"
            "-blockdev driver=file,node-name=f0,filename=big.qcow2\n"
            "-blockdev driver=qcow2,node-name=q0,file=f0\n"
            "-blockdev driver=qcow2,node-name=q1,file.driver=file,file.filename=disk.qcow2\n"
            "-blockdev driver=qcow2,node-name=q2,file=f0,read-only=on\n");
        const QStringList lines = VmRunner::withRefcountCache(args, dir).toText().split('\n');
        QCOMPARE(lines.value(0), "-drive file=disk.qcow2,format=qcow2,if=none,id=disk0,"
                                 "discard=unmap,refcount-cache-size=16M");
        QCOMPARE(lines.value(1), "-drive file=big.qcow2,format=qcow2,if=virtio,"
                                 "refcount-cache-size=19M");
        /* not raw, not read-only or temporary, not one with a cache of its own, not the
           firmware's */
        for (int i = 2; i <= 8; i++) {
            QCOMPARE(lines.value(i), args.toText().split('\n').value(i));
        }
        /* a -blockdev's file, by its node or in its options */
        QCOMPARE(lines.value(9),
                 "-blockdev driver=qcow2,node-name=q0,file=f0,refcount-cache-size=19M");
        QCOMPARE(lines.value(10), "-blockdev driver=qcow2,node-name=q1,file.driver=file,"
                                  "file.filename=disk.qcow2,refcount-cache-size=16M");
        QCOMPARE(lines.value(11), "-blockdev driver=qcow2,node-name=q2,file=f0,read-only=on");

        /* in the command line QEMU gets; vm.args is left as it is */
        const QStringList command = VmRunner(id, dir).commandLine(
            ArgsFile::parse("-m 1G\n-drive file=big.qcow2,format=qcow2,if=virtio\n"));
        /* and cache=none where its file system writes it with O_DIRECT (withDirectDisks()) */
        const QString direct =
            DiskInfo::directIo(dir + "/big.qcow2") == DiskInfo::DirectIo::Direct ? ",cache=none" : "";
        QVERIFY2(command.contains("file=big.qcow2,format=qcow2,if=virtio,refcount-cache-size=19M" + direct),
                 qPrintable(command.join(' ')));
    }

    /*
     * cache=none on the writable disk images whose file O_DIRECT writes past
     * the page cache: not a btrfs file with copy-on-write, nor one O_DIRECT
     * cannot open; a disk that says its own cache, the firmware's, a CD, a
     * read-only or temporary one keep their line
     */
    void directDisks()
    {
        const QString dir = tmp.filePath("direct");
        QVERIFY(QDir().mkpath(dir));
        const ArgsFile args = ArgsFile::parse(
            "-drive file=disk.qcow2,format=qcow2,if=none,id=disk0,discard=unmap\n"
            "-drive file=/elsewhere/raw.img,format=raw,if=virtio\n"
            "-drive file=cow.qcow2,format=qcow2,if=virtio\n"
            "-drive file=fuse.qcow2,format=qcow2,if=virtio\n"
            "-drive file=disk.qcow2,format=qcow2,if=virtio,cache=writeback\n"
            "-drive file=disk.qcow2,format=qcow2,if=virtio,cache.direct=off\n"
            "-drive file=disk.qcow2,format=qcow2,if=virtio,aio=threads\n"
            "-drive if=pflash,format=qcow2,unit=1,file=OVMF_VARS_4M.qcow2\n"
            "-drive file=setup.iso,media=cdrom\n"
            "-drive file=base.qcow2,format=qcow2,if=virtio,readonly=on\n"
            "-drive file=temp.qcow2,format=qcow2,if=virtio,snapshot=on\n"
            "-drive if=none,id=empty\n"
            "-blockdev driver=file,node-name=f0,filename=disk.qcow2\n");
        QStringList asked;
        const QStringList lines =
            VmRunner::withDirectDisks(args, dir, [&asked](const QString &path) {
                asked << path;
                const QString name = QFileInfo(path).fileName();
                return name == "cow.qcow2"    ? DiskInfo::DirectIo::Buffered
                       : name == "fuse.qcow2" ? DiskInfo::DirectIo::Refused
                                              : DiskInfo::DirectIo::Direct;
            }).toText().split('\n');
        const QStringList before = args.toText().split('\n');
        QCOMPARE(lines.value(0),
                 "-drive file=disk.qcow2,format=qcow2,if=none,id=disk0,discard=unmap,cache=none");
        QCOMPARE(lines.value(1), "-drive file=/elsewhere/raw.img,format=raw,if=virtio,cache=none");
        for (int i = 2; i < before.size(); i++) {
            QCOMPARE(lines.value(i), before.value(i));
        }
        /* the files, relative to the VM's folder; only those that could take it */
        QCOMPARE(asked, QStringList({dir + "/disk.qcow2", "/elsewhere/raw.img", dir + "/cow.qcow2",
                                     dir + "/fuse.qcow2"}));
    }

    /* systemd in the guest mounts what it reads from SMBIOS, as if in /etc/fstab */
    void fstabCredential()
    {
        const VmRunner runner(id, tmp.path());
        auto fstab = [&runner](const QString &args) {
            const QStringList command = runner.commandLine(ArgsFile::parse(args));
            const QString prefix = "type=11,value=io.systemd.credential.binary:fstab.extra=";
            QStringList found;

            for (qsizetype i = 1; i < command.size(); i++) {
                if (command[i - 1] == "-smbios" && command[i].startsWith(prefix)) {
                    found << QString::fromUtf8(
                        QByteArray::fromBase64(command[i].mid(prefix.size()).toLatin1()));
                }
            }
            return found.isEmpty() ? QString("none") : found.join("+");
        };

        QCOMPARE(fstab("#share tag=pub,path=/home/x,mount=/mnt/pub\n"
                       "#share tag=docs,path=/home/y,readonly=on,mount=/home/me/My docs\n"
                       "#share tag=other,path=/home/z\n"),
                 "pub /mnt/pub virtiofs nofail 0 0\n"
                 "docs /home/me/My\\040docs virtiofs ro,nofail 0 0\n");
        /* with an agent of its own too */
        QCOMPARE(fstab("#share tag=pub,path=/home/x,mount=/mnt/pub\n"
                       "-device virtserialport,chardev=ga,name=org.qemu.guest_agent.0\n"),
                 "pub /mnt/pub virtiofs nofail 0 0\n");
        QCOMPARE(fstab("#share tag=pub,path=/home/x\n"), "none");
        /* its own credential */
        QCOMPARE(fstab("#share tag=pub,path=/home/x,mount=/mnt/pub\n"
                       "-smbios type=11,value=io.systemd.credential:fstab.extra=a /b none bind\n"),
                 "none");
        /* targets without -smbios */
        QCOMPARE(fstab("#qemu /opt/qemu/bin/qemu-system-ppc64\n"
                       "#share tag=pub,path=/home/x,mount=/mnt/pub\n"), "none");
        QCOMPARE(fstab("#qemu /opt/qemu/bin/qemu-system-aarch64\n"
                       "#share tag=pub,path=/home/x,mount=/mnt/pub\n"),
                 "pub /mnt/pub virtiofs nofail 0 0\n");
        QCOMPARE(fstab("-machine isapc\n#share tag=pub,path=/home/x,mount=/mnt/pub\n"), "none");
    }

    void longIdsKeepShortSockets()
    {
        const VmRunner runner(QString(100, 'x'), tmp.path());
        const QStringList command = runner.commandLine({});
        const QString socket = command.at(command.indexOf("-qmp") + 1).mid(5).section(',', 0, 0);

        QVERIFY(socket.endsWith("/qmp.sock"));
        QVERIFY(socket.toLocal8Bit().size() < 100);
        QVERIFY(!socket.contains("xxxxxxxxxx"));
        QDir().rmdir(QFileInfo(socket).absolutePath());
    }

    void lifecycle()
    {
        const ArgsFile args = ArgsFile::parse(kHeadless);
        auto *runner = new VmRunner(id, tmp.path());
        QSignalSpy failed(runner, &VmRunner::failed);

        QVERIFY(!runner->qmp());
        runner->start(args);
        QCOMPARE(runner->state(), VmRunner::State::Starting);
        QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Running, 20000);
        QVERIFY(runner->qmp() && runner->qmp()->isReady());
        QVERIFY(read(runner->logPath()).startsWith("vitrine: "));
        QVERIFY(qemuPid() > 0);
        QCOMPARE(read(runDir + "/run.args"), args.toText());

        runner->pause();
        QTRY_COMPARE(runner->state(), VmRunner::State::Paused);
        runner->resume();
        QTRY_COMPARE(runner->state(), VmRunner::State::Running);
        runner->reset();
        QTest::qWait(200);
        QCOMPARE(runner->state(), VmRunner::State::Running);
        QCOMPARE(failed.size(), 0);

        /* the manager quits, the VM runs on, the next manager finds it, with
           the arguments it runs with, whatever vm.args says now */
        const ArgsFile edited = ArgsFile::parse("-display dbus,p2p=yes,gl=on\n");
        delete runner;
        runner = new VmRunner(id, tmp.path());
        runner->attach(edited);
        QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Running, 10000);
        QCOMPARE(runner->runArgs().toText(), args.toText());
        QCOMPARE(runner->displaySocket(), "");
        /* one started by a vitrine that did not keep them: what it serves */
        delete runner;
        QVERIFY(QFile::remove(runDir + "/run.args"));
        runner = new VmRunner(id, tmp.path());
        runner->attach(edited);
        QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Running, 10000);
        QCOMPARE(runner->displaySocket(), "");
        delete runner;
        /* kept again: start() on the QEMU found running takes them over
           vm.args, and they go with the other runtime files when it stops */
        QFile kept(runDir + "/run.args");
        QVERIFY(kept.open(QIODevice::WriteOnly));
        kept.write(args.toText().toUtf8());
        kept.close();
        runner = new VmRunner(id, tmp.path());
        QSignalSpy failed2(runner, &VmRunner::failed);
        runner->start(edited);
        QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Running, 10000);
        QCOMPARE(runner->runArgs().toText(), args.toText());
        QCOMPARE(runner->displaySocket(), "");
        QVERIFY(QFileInfo::exists(runDir + "/run.args"));

        const qint64 pid = qemuPid();
        runner->forceOff();
        QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Stopped, 15000);
        QCOMPARE(failed2.size(), 0);
        QVERIFY(!runner->qmp());
        QVERIFY(!QFileInfo::exists(runDir + "/qmp.sock"));
        QVERIFY(!QFileInfo::exists(runDir + "/qemu.pid"));
        QVERIFY(!QFileInfo::exists(runDir + "/run.args"));
        QVERIFY(gone(pid));
        delete runner;
    }

    /* What vitrine finds out later goes at the end of the log, as notes */
    void appendNote()
    {
        VmRunner runner(id, tmp.path());
        QFile log(runner.logPath());
        QVERIFY(log.open(QIODevice::WriteOnly | QIODevice::Truncate));
        log.write("vitrine: started\nqemu-system-x86_64: a line of QEMU's\n");
        log.close();
        runner.appendNote("the first\nthe second");
        QCOMPARE(read(runner.logPath()),
                 QString("vitrine: started\nqemu-system-x86_64: a line of QEMU's\n"
                         "vitrine: the first\nvitrine: the second\n"));
        QVERIFY(QFile::remove(runner.logPath()));
    }

    /*
     * A nested desktop's guest asked to shut down can panic at the very end
     * of its poweroff, or stall on its way: QEMU quits on GUEST_PANICKED
     * (its pvpanic), and once the last resort's time ran from its agent's
     * end.  A panic it was not asked to shut down for stays QEMU's to act
     * on, as its -action says.  QEMU stand-ins found running.
     */
    void stuckShutdown()
    {
        const QStringList command = VmRunner(id, tmp.path()).commandLine({});
        /* a stand-in that runs as a nested desktop's QEMU does, with its card's socket */
        const auto standIn = [&](QProcess &qemu) {
            if (!startStandIn(qemu, FAKE_QEMU,
                              {"-device", "virtio-gpu-rutabaga-pci,cross-domain=on,"
                                          "wayland-socket-path=" + runDir + "/wayland.sock",
                               "-qmp", command[command.size() - 3]})) {
                return false;
            }
            QFile pid(runDir + "/qemu.pid");
            return pid.open(QIODevice::WriteOnly) &&
                   pid.write(QByteArray::number(qemu.processId()) + '\n') > 0;
        };
        const auto end = [](FakeMonitor &monitor, QProcess &qemu, VmRunner &runner) {
            monitor.close();
            qemu.kill();
            qemu.waitForFinished();
            QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 10000);
        };

        {
            FakeMonitor monitor(runDir + "/qmp.sock");
            QProcess qemu;
            QVERIFY(standIn(qemu));
            VmRunner runner(id, tmp.path());
            runner.setShutdownStallTimeout(200);
            runner.attach(ArgsFile::parse(kHeadless));
            QTRY_COMPARE(runner.state(), VmRunner::State::Running);

            /* not asked: said in the log, QEMU's own action */
            monitor.event("GUEST_PANICKED", {{"action", "pause"}});
            QTRY_VERIFY(read(runner.logPath()).contains("the guest panicked (QEMU's action: pause)"));
            /* nor an agent's end */
            monitor.event("VSERPORT_CHANGE", {{"id", "vitrine-agent-port"}, {"open", false}});
            QTest::qWait(400);
            QVERIFY(!monitor.commands.contains("quit"));
            QCOMPARE(runner.state(), VmRunner::State::Running);

            /* asked (the power button, without agents), then the panic */
            runner.powerdown();
            QTRY_VERIFY(monitor.commands.contains("system_powerdown"));
            monitor.event("GUEST_PANICKED", {{"action", "pause"}});
            QTRY_VERIFY(monitor.commands.contains("quit"));
            QVERIFY(read(runner.logPath()).contains("panicked while shutting down, as asked"));
            QCOMPARE(runner.state(), VmRunner::State::Stopping);
            end(monitor, qemu, runner);
        }
        /* its runtime folder went with the run */
        QVERIFY(QDir().mkpath(runDir));
        {
            FakeMonitor monitor(runDir + "/qmp.sock");
            QProcess qemu;
            QVERIFY(standIn(qemu));
            VmRunner runner(id, tmp.path());
            runner.setShutdownStallTimeout(300);
            runner.attach(ArgsFile::parse(kHeadless));
            QTRY_COMPARE(runner.state(), VmRunner::State::Running);
            runner.powerdown();
            QTRY_VERIFY(monitor.commands.contains("system_powerdown"));
            /* its agent ends: the guest shuts down, and stalls there */
            monitor.event("VSERPORT_CHANGE", {{"id", "vitrine-agent-port"}, {"open", false}});
            QTest::qWait(100);
            QVERIFY(!monitor.commands.contains("quit"));
            QTRY_VERIFY(monitor.commands.contains("quit"));
            QVERIFY(read(runner.logPath()).contains("did not end its shutdown"));
            end(monitor, qemu, runner);
        }
    }

    /*
     * A QEMU found running with the nested desktop in vitrine's window: its
     * socket, by its command line, for the console to serve again (a
     * session of the guest started from then on comes back to it); none
     * for one in a window of its own, nor once it ended
     */
    void nestedFoundRunning_data()
    {
        QTest::addColumn<QString>("socket");
        QTest::addColumn<bool>("served");
        QTest::newRow("vitrine's window") << "nested.sock" << true;
        QTest::newRow("its own window") << "wayland.sock" << false;
    }
    void nestedFoundRunning()
    {
        QFETCH(QString, socket);
        QFETCH(bool, served);
        const QStringList command = VmRunner(id, tmp.path()).commandLine({});
        FakeMonitor monitor(runDir + "/qmp.sock");
        QProcess qemu;
        QVERIFY(startStandIn(qemu, FAKE_QEMU,
                             {"-device", "virtio-gpu-rutabaga-pci,cross-domain=on,"
                                         "wayland-socket-path=" + runDir + '/' + socket,
                              "-qmp", command[command.size() - 3]}));
        QFile pid(runDir + "/qemu.pid");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemu.processId()) + '\n');
        pid.close();

        VmRunner runner(id, tmp.path());
        runner.attach(ArgsFile::parse(kHeadless));
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        QCOMPARE(runner.nestedSocket(), served ? runDir + "/nested.sock" : QString());

        monitor.close();
        qemu.kill();
        qemu.waitForFinished();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 10000);
        QCOMPARE(runner.nestedSocket(), QString());
        QDir().mkpath(runDir);
    }

    /*
     * A guest's own suspend to RAM is no pause from here: QEMU takes input
     * there.  A QEMU stand-in found running, its monitor sending the events.
     */
    void suspended()
    {
        const QStringList command = VmRunner(id, tmp.path()).commandLine({});
        FakeMonitor monitor(runDir + "/qmp.sock");
        QProcess qemu;
        QVERIFY(startStandIn(qemu, FAKE_QEMU, {"-qmp", command[command.size() - 3]}));
        QFile pid(runDir + "/qemu.pid");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemu.processId()) + '\n');
        pid.close();

        VmRunner runner(id, tmp.path());
        QSignalSpy suspended(&runner, &VmRunner::suspendedChanged);
        runner.attach(ArgsFile::parse(kHeadless));
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        QVERIFY(!runner.isSuspended());
        monitor.event("SUSPEND");
        QTRY_COMPARE(runner.state(), VmRunner::State::Paused);
        QVERIFY(runner.isSuspended());
        QCOMPARE(suspended.size(), 1);
        /* paused from here as it sleeps: QEMU drops input now */
        monitor.event("STOP");
        QTRY_COMPARE(suspended.size(), 2);
        QCOMPARE(runner.state(), VmRunner::State::Paused);
        QVERIFY(!runner.isSuspended());
        monitor.event("RESUME");
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        monitor.event("SUSPEND");
        QTRY_VERIFY(runner.isSuspended());
        monitor.event("WAKEUP");
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        QVERIFY(!runner.isSuspended());

        /* found asleep */
        monitor.status = "suspended";
        {
            VmRunner again(id, tmp.path());
            again.attach(ArgsFile::parse(kHeadless));
            QTRY_COMPARE(again.state(), VmRunner::State::Paused);
            QVERIFY(again.isSuspended());
        }

        monitor.close();
        qemu.kill();
        qemu.waitForFinished();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 10000);
        QVERIFY(!runner.isSuspended());
    }

    /*
     * A QEMU found running is what it was started as, not what vm.args says
     * now: its screen in this window or in QEMU's, its shares.  One started
     * by a vitrine that did not keep its arguments has vm.args, and its own
     * command line says whether its screen can show here.  Start finds it
     * running too.
     */
    void foundRunning_data()
    {
        QTest::addColumn<QString>("kept");          // run.args; null: none
        QTest::addColumn<bool>("displayMonitor");   // on QEMU's command line
        QTest::addColumn<QString>("vmArgs");
        QTest::addColumn<bool>("viaStart");
        QTest::addColumn<QString>("expected");      // runArgs()
        QTest::addColumn<bool>("embedded");         // displaySocket()

        const QString embedded = "-m 1G\n-display dbus,p2p=yes,gl=on\n";
        const QString sdl = "-m 1G\n-display sdl,gl=on\n";
        QTest::newRow("embedded, now SDL") << embedded << true << sdl << false << embedded << true;
        QTest::newRow("SDL, now embedded") << sdl << false << embedded << false << sdl << false;
        QTest::newRow("by start") << embedded << true << sdl << true << embedded << true;
        /* p2p=true, which an older vitrine's rules did not take for on: no display -qmp */
        const QString older = "-m 1G\n-display dbus,p2p=true,gl=on\n";
        QTest::newRow("kept, not embedded when started")
            << older << false << embedded << false << older << false;
        QTest::newRow("older vitrine, embedded")
            << QString() << true << sdl << false << sdl << true;
        QTest::newRow("older vitrine, SDL")
            << QString() << false << embedded << false << embedded << false;
        QTest::newRow("older vitrine, by start")
            << QString() << true << embedded << true << embedded << true;
    }
    void foundRunning()
    {
        QFETCH(QString, kept);
        QFETCH(bool, displayMonitor);
        QFETCH(QString, vmArgs);
        QFETCH(bool, viaStart);
        QFETCH(QString, expected);
        QFETCH(bool, embedded);
        const QStringList command = VmRunner(id, tmp.path()).commandLine({});
        QStringList arguments{"-qmp", command[command.size() - 3]};
        if (displayMonitor) {
            arguments << "-qmp" << "unix:" + runDir + "/display.sock,server=on,wait=off";
        }
        FakeMonitor monitor(runDir + "/qmp.sock");
        QProcess qemu;
        QVERIFY(startStandIn(qemu, FAKE_QEMU, arguments));
        QFile pid(runDir + "/qemu.pid");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemu.processId()) + '\n');
        pid.close();
        if (!kept.isNull()) {
            QFile f(runDir + "/run.args");
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(kept.toUtf8());
        }

        VmRunner runner(id, tmp.path());
        if (viaStart) {
            runner.start(ArgsFile::parse(vmArgs));
        } else {
            runner.attach(ArgsFile::parse(vmArgs));
        }
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        QCOMPARE(runner.runArgs().toText(), expected);
        QCOMPARE(runner.displaySocket(), embedded ? runDir + "/display.sock" : QString());

        monitor.close();
        qemu.kill();
        qemu.waitForFinished();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 10000);
        QVERIFY(!QFileInfo::exists(runDir + "/run.args"));
    }

    /*
     * The guest waits for its screen: a QEMU started paused for it (-S on
     * its command line, not in its arguments), found running as this
     * vitrine finds the QEMU it started or one an earlier vitrine left,
     * runs once the screen is set, or after a while without, or when the
     * manager ends; one paused by its own arguments stays paused
     */
    void waitsForDisplay_data()
    {
        QTest::addColumn<QString>("kept");  // run.args
        QTest::addColumn<QString>("end");   // ready, timeout, manager ends
        QTest::addColumn<bool>("waits");

        const QString embedded = "-m 1G\n-display dbus,p2p=yes,gl=on\n";
        QTest::newRow("screen set") << embedded << "ready" << true;
        QTest::newRow("no answer") << embedded << "timeout" << true;
        QTest::newRow("manager ends") << embedded << "quit" << true;
        QTest::newRow("paused by its arguments") << embedded + "-S\n" << "ready" << false;
    }
    void waitsForDisplay()
    {
        QFETCH(QString, kept);
        QFETCH(QString, end);
        QFETCH(bool, waits);
        const QStringList command = VmRunner(id, tmp.path()).commandLine({});
        FakeMonitor monitor(runDir + "/qmp.sock");
        QProcess qemu;
        monitor.status = "prelaunch";
        qemu.start(FAKE_QEMU, {"-qmp", command[command.size() - 3], "-qmp",
                               "unix:" + runDir + "/display.sock,server=on,wait=off", "-S"});
        QVERIFY(qemu.waitForStarted());
        QFile pid(runDir + "/qemu.pid");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemu.processId()) + '\n');
        pid.close();
        QFile args(runDir + "/run.args");
        QVERIFY(args.open(QIODevice::WriteOnly));
        args.write(kept.toUtf8());
        args.close();
        VmRunner::setDisplayWait(end == "timeout" ? 300 : 60000);
        const auto restore = qScopeGuard([]() { VmRunner::setDisplayWait(5000); });

        auto *runner = new VmRunner(id, tmp.path());
        QSignalSpy waiting(runner, &VmRunner::waitsForDisplayChanged);
        QFile::remove(runner->logPath());
        runner->attach(ArgsFile::parse(kept));
        if (!waits) {
            QTRY_COMPARE(runner->state(), VmRunner::State::Paused);
            runner->displayReady();
            QTest::qWait(100);
            QCOMPARE(runner->state(), VmRunner::State::Paused);
            QVERIFY(!monitor.commands.contains("cont"));
            QCOMPARE(waiting.size(), 0);
        } else {
            QTRY_VERIFY(runner->waitsForDisplay());
            QCOMPARE(runner->state(), VmRunner::State::Starting);
            QCOMPARE(runner->displaySocket(), runDir + "/display.sock");
            QCOMPARE(waiting.size(), 1);
            QVERIFY(!monitor.commands.contains("cont"));
            if (end == "quit") {
                delete std::exchange(runner, nullptr);
                QTRY_VERIFY(monitor.commands.contains("cont"));
            } else {
                if (end == "ready") {
                    runner->displayReady();
                }
                QTRY_COMPARE(runner->state(), VmRunner::State::Running);
                QVERIFY(!runner->waitsForDisplay());
                QCOMPARE(waiting.size(), 2);
                QCOMPARE(monitor.commands.count("cont"), 1);
                QCOMPARE(read(runner->logPath()).contains("did not answer"), end == "timeout");
                /* once */
                runner->displayReady();
                QTest::qWait(100);
                QCOMPARE(monitor.commands.count("cont"), 1);
            }
        }
        monitor.close();
        qemu.kill();
        qemu.waitForFinished();
        if (runner) {
            QTRY_COMPARE_WITH_TIMEOUT(runner->state(), VmRunner::State::Stopped, 10000);
            delete runner;
        }
        QDir(runDir).removeRecursively();
    }

    void attachWithoutVm()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy states(&runner, &VmRunner::stateChanged);

        runner.attach(ArgsFile::parse(kHeadless));
        QTest::qWait(100);
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
        QCOMPARE(states.size(), 0);
    }

    void badArguments()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);

        runner.start(ArgsFile::parse(QByteArray(kHeadless) + "-device nonexistent\n"));
        QVERIFY(failed.wait(15000));
        const QString error = failed[0][0].toString();
        QVERIFY2(error.contains("nonexistent") && error.contains("-device"), qPrintable(error));
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
        QCOMPARE(runner.errorString(), error);
    }

    /*
     * No real-time time limit for a QEMU with PipeWire audio: QEMU has no
     * capability, so PipeWire's module-rt asks RTKit (or the realtime
     * portal) for its audio thread and sets RLIMIT_RTTIME to RTKit's 200 ms
     * for the whole process; the kernel then SIGKILLs QEMU, without a word
     * in its log, as soon as a thread the helper made real-time runs that
     * long without sleeping - a busy vCPU.  The runner's QEMU must keep it
     * unlimited.  The same QEMU started as is shows whether this host's
     * PipeWire sets it at all (it needs PipeWire, and RTKit or the portal).
     */
    void noRealtimeTimeLimit()
    {
        /* without its server, PipeWire's module-rt still asks RTKit (on the
           system bus), then QEMU ends: nothing to compare */
        if (!pipewireReachable()) {
            QSKIP("no PipeWire server reachable here");
        }
        const QStringList audio{"-audiodev", "pipewire,id=snd0"};
        QProcess plain;
        plain.setProcessChannelMode(QProcess::ForwardedChannels);
        plain.start(testQemu(), QString(kHeadless).split(QRegularExpression("\\s+"),
                                                         Qt::SkipEmptyParts) + audio);
        QVERIFY(plain.waitForStarted());
        const auto stopPlain = qScopeGuard([&plain]() {
            plain.terminate();
            if (!plain.waitForFinished(5000)) {
                plain.kill();
                plain.waitForFinished();
            }
        });
        QElapsedTimer clock;
        clock.start();
        QString limit;
        while (plain.state() == QProcess::Running && clock.elapsed() < 5000 &&
               (limit = realtimeTimeout(plain.processId())) == "unlimited unlimited") {
            QTest::qWait(20);
        }
        /* no limits to read: QEMU ended already, which QProcess may not know
           yet (it does when PipeWire cannot be reached, e.g. under ctest,
           whose XDG_RUNTIME_DIR is the test's own) */
        if (plain.state() != QProcess::Running || limit.isEmpty()) {
            QSKIP("QEMU does not run with PipeWire audio here (no PipeWire?)");
        }
        if (limit == "unlimited unlimited") {
            QSKIP("PipeWire sets no real-time time limit here (no RTKit, no portal)");
        }
        const qint64 waited = clock.elapsed();

        VmRunner runner(id, tmp.path());
        runner.start(ArgsFile::parse(QByteArray(kHeadless) + "-audiodev pipewire,id=snd0\n"));
        QTRY_VERIFY2_WITH_TIMEOUT(runner.state() == VmRunner::State::Running,
                                  qPrintable(runner.errorString()), 20000);
        /* PipeWire sets it from a thread of its own, a moment after it starts */
        QTest::qWait(int(waited) + 1000);
        QCOMPARE(realtimeTimeout(runner.pid()), QString("unlimited unlimited"));
        runner.forceOff();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 15000);
    }

    void unexpectedExit()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);

        runner.start(ArgsFile::parse(kHeadless));
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Running, 20000);
        ::kill(pid_t(qemuPid()), SIGKILL);
        QVERIFY(failed.wait(15000));
        QVERIFY(failed[0][0].toString().contains("unexpectedly"));
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
    }

    /* a firmware copy deleted from the VM folder comes back at the start */
    void missingFirmwareCopy()
    {
        const QString code = "/usr/share/edk2/ovmf/OVMF_CODE_4M.qcow2";
        const QString vars = "/usr/share/edk2/ovmf/OVMF_VARS_4M.qcow2";
        const QString dir = tmp.filePath("firmware");
        if (!QFileInfo::exists(code) || !QFileInfo::exists(vars)) {
            QSKIP("no edk2-ovmf with 4M qcow2 images");
        }
        QDir().mkpath(dir);
        QVERIFY(QFile::copy(code, dir + "/OVMF_CODE_4M.qcow2"));
        VmRunner runner(id, dir);
        QSignalSpy failed(&runner, &VmRunner::failed);

        runner.start(ArgsFile::parse(
            QByteArray(kHeadless) +
            "-drive if=pflash,format=qcow2,unit=0,readonly=on,file=OVMF_CODE_4M.qcow2\n"
            "-drive if=pflash,format=qcow2,unit=1,file=OVMF_VARS_4M.qcow2\n"));
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Running, 20000);
        QVERIFY(QFileInfo(dir + "/OVMF_VARS_4M.qcow2").isWritable());
        QVERIFY(read(runner.logPath())
                    .contains("vitrine: OVMF_VARS_4M.qcow2 was missing: a new copy of " +
                              vars + '\n'));
        runner.forceOff();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 15000);
        QCOMPARE(failed.size(), 0);
    }

    void noQemu()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);

        Paths::setQemuBinary(tmp.filePath("missing"));
        runner.start(ArgsFile::parse(kHeadless));
        Paths::setQemuBinary(testQemu());
        QCOMPARE(failed.size(), 1);
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
    }

    /* #qemu runs the VM with its own QEMU */
    void ownQemu()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);

        Paths::setQemuBinary(tmp.filePath("missing"));
        runner.start(ArgsFile::parse("#qemu " + testQemu() + "\n" + kHeadless));
        Paths::setQemuBinary(testQemu());
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Running, 20000);
        runner.forceOff();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 15000);
        QCOMPARE(failed.size(), 0);

        runner.start(ArgsFile::parse("#qemu " + tmp.filePath("missing") + "\n" + kHeadless));
        QCOMPARE(failed.size(), 1);
        QVERIFY(failed[0][0].toString().contains("#qemu"));
    }

    /*
     * No QEMU chosen, by #qemu or the preferences, and vitrine's not built:
     * a VM runs with the system's QEMU meanwhile, unless that lacks what
     * the VM uses of vitrine's, or there is none.  Then it waits for
     * vitrine's: start() refuses it.
     */
    void vitrinesQemuToBuild()
    {
        const QString qemu = testQemu();
        const QByteArray path = qgetenv("PATH");
        const QString dir = tmp.filePath("unbuilt");
        const QString stack = Paths::stackDir();
        /* QEMU 10.2: no native context, vblank timing or honor-guest-pat */
        const QString system = tmp.filePath("system/" + Paths::qemuSystemName());
        const QString broken = tmp.filePath("broken/" + Paths::qemuSystemName());
        const auto withHeadless = [](const QString &lines) {
            return ArgsFile::parse(QString(kHeadless) + lines);
        };
        const ArgsFile headless = ArgsFile::parse(kHeadless);
        VmTemplate::Options o;
        QString why;

        /* as the other tests have it, whatever fails here */
        const auto restore = qScopeGuard([=]() {
            qputenv("PATH", path);
            QFile::remove(stack + "/current");
            QDir(stack + "/0123456789abcdef").removeRecursively();
            Paths::setQemuBinary(qemu);
        });

        /* new VMs, made for vitrine's QEMU: Linux gets the 3D card */
        o.name = "Linux";
        o.arch = "x86_64";
        const ArgsFile linuxVm = VmTemplate::build(o);
        QVERIFY(linuxVm.toText().contains(",drm_native_context=on,x-host-vblank=on,"));
        QVERIFY(linuxVm.toText().contains("-accel kvm,honor-guest-pat=auto\n"));
        o.os = VmTemplate::Os::Windows11;
        o.graphics = VmTemplate::defaults(o.os).graphics;
        const ArgsFile windows = VmTemplate::build(o);
        QVERIFY(windows.toText().contains("-device virtio-vga\n"));
        o.os = VmTemplate::Os::Other;
        o.graphics = VmTemplate::defaults(o.os).graphics;
        const ArgsFile other = VmTemplate::build(o);
        ArgsFile own = linuxVm;
        VmConfig::setQemuBinary(own, system);

        QVERIFY(QDir().mkpath(dir));
        QVERIFY(QDir().mkpath(QFileInfo(system).path()));
        QVERIFY(QDir().mkpath(QFileInfo(broken).path()));
        script("system/" + Paths::qemuSystemName(),
               "case \"$1 $2\" in\n"
               "'-device virtio-gpu-gl-pci,help'|'-device virtio-vga-gl,help')\n"
               "  echo \"${2%,help} options:\"\n"
               "  echo '  addr=<str>             - Slot and optional function number'\n"
               "  echo '  blob=<bool>            - on/off (default: off)'\n"
               "  echo '  hostmem=<size>         -  (default: 0)'\n"
               "  echo '  venus=<bool>           - on/off (default: off)' ;;\n"
               "'-device virtio-vga,help')\n"
               "  echo 'virtio-vga options:'\n"
               "  echo '  edid=<bool>            - on/off (default: on)'\n"
               "  echo '  xres=<uint32>          -  (default: 1280)' ;;\n"
               "'-netdev help')\n"
               "  echo 'Available netdev backend types:'\n"
               "  echo 'user'; echo 'tap' ;;\n"
               "'-object kvm-accel,help')\n"
               "  echo 'kvm-accel options:'\n"
               "  echo '  kernel-irqchip=<on|off|split> - Configure KVM in-kernel irqchip'\n"
               "  echo '  kvm-shadow-mem=<int>   - KVM shadow MMU size' ;;\n"
               "'-object '*)\n"
               "  echo \"qemu: -object $2: Parameter 'qom-type' does not accept value\" >&2\n"
               "  exit 1 ;;\n"
               "*)\n"
               "  echo \"qemu: -device $2: Device not found\" >&2 ;;\n"
               "esac");
        script("broken/" + Paths::qemuSystemName(), "exit 1");
        /* the test's data: no stack built */
        QVERIFY(stack.startsWith(QDir::homePath() + "/.qttest/"));
        QVERIFY(Paths::stackQemu().isEmpty());
        /* the preferences' QEMU, as for the other tests */
        QVERIFY(!VmRunner::needsQemuBuild(linuxVm));
        QVERIFY(!VmRunner::needsQemuBuild(own));

        Paths::setQemuBinary({});
        qputenv("PATH", QFileInfo(system).path().toLocal8Bit());
        QCOMPARE(Paths::qemuBinary(), system);
        /* what the system's QEMU has: it runs them */
        QVERIFY(linuxVm.toText().contains("-netdev user,"));
        QVERIFY(!VmRunner::needsQemuBuild(headless));
        QVERIFY(!VmRunner::needsQemuBuild(windows));
        QVERIFY(!VmRunner::needsQemuBuild(other));
        QVERIFY(!VmRunner::needsQemuBuild(
            withHeadless("-accel kvm,kernel-irqchip=split\n"
                         "-device virtio-gpu-gl-pci,id=gpu,bus=pcie.0,addr=02.0,blob=on\n"
                         "-global virtio-gpu-gl-pci.hostmem=4G\n"
                         "-global driver=virtio-vga,property=xres,value=1920\n"
                         "-display sdl,gl=on\n")));
        /* what it cannot tell, for QEMU to report */
        QVERIFY(!VmRunner::needsQemuBuild(withHeadless("-global virtio-gpu-base.x-host-vblank=on\n"
                                                       "-accel whpx,kernel-irqchip=off\n")));

        /* what it lacks: vitrine's, to build */
        QVERIFY(VmRunner::needsQemuBuild(linuxVm, &why));
        QCOMPARE(why, "This VM uses drm_native_context, x-host-vblank, x-vblank-lead, "
                      "x-vblank-lead-auto, honor-guest-pat, which the system's QEMU lacks: "
                      "build Vitrine's QEMU with File > Builds, or choose another QEMU in "
                      "the preferences");
        QVERIFY(VmRunner::needsQemuBuild(withHeadless("-device virtio-vga,x-host-vblank=on\n")));
        QVERIFY(VmRunner::needsQemuBuild(withHeadless("-accel kvm,honor-guest-pat=on\n")));
        QVERIFY(VmRunner::needsQemuBuild(
            withHeadless("-global virtio-gpu-gl-pci.x-vblank-lead=3000\n"), &why));
        QVERIFY(why.startsWith("This VM uses x-vblank-lead, which"));
        QVERIFY(VmRunner::needsQemuBuild(withHeadless(
            "-global driver=virtio-gpu-gl-pci,property=drm_native_context,value=on\n")));
        /* NAT through passt, which new VMs take as vitrine's QEMU has it */
        QVERIFY(VmRunner::needsQemuBuild(withHeadless("-nic none\n-netdev passt,id=net0\n"),
                                         &why));
        QVERIFY(why.startsWith("This VM uses passt, which"));
        QVERIFY(VmRunner::needsQemuBuild(withHeadless("-nic passt,model=virtio-net-pci\n")));
        QVERIFY(!VmRunner::needsQemuBuild(withHeadless("-nic user,model=virtio-net-pci\n")));
        /* a bare key is on */
        QVERIFY(VmRunner::needsQemuBuild(
            withHeadless("-device virtio-gpu-gl-pci,blob,drm_native_context\n"), &why));
        QVERIFY(why.startsWith("This VM uses drm_native_context, which"));
        /* a card it lacks altogether */
        QVERIFY(VmRunner::needsQemuBuild(withHeadless("-device virtio-gpu-gl\n"), &why));
        QVERIFY(why.startsWith("This VM uses virtio-gpu-gl, which"));
        /* a QEMU of the VM's own, or of the preferences: as the user chose */
        QVERIFY(!VmRunner::needsQemuBuild(own));
        Paths::setQemuBinary(system);
        QVERIFY(!VmRunner::needsQemuBuild(linuxVm));
        Paths::setQemuBinary({});

        /* refused before anything runs */
        {
            VmRunner runner(id, dir);
            QSignalSpy failed(&runner, &VmRunner::failed);
            QSignalSpy states(&runner, &VmRunner::stateChanged);

            runner.start(linuxVm);
            QCOMPARE(failed.size(), 1);
            QVERIFY(failed[0][0].toString().contains("drm_native_context"));
            QVERIFY(failed[0][0].toString().contains("File > Builds"));
            QCOMPARE(runner.state(), VmRunner::State::Stopped);
            QVERIFY(states.isEmpty());
            /* nothing ran, nor was written */
            QVERIFY(!QFileInfo::exists(runner.logPath()));
            QCOMPARE(qemuPid(), 0);
            /* the arguments of the run refused, for the window to offer the build */
            QVERIFY(VmRunner::needsQemuBuild(runner.runArgs()));
        }

        /* a system's QEMU that does not answer: QEMU says what is wrong */
        qputenv("PATH", QFileInfo(broken).path().toLocal8Bit());
        QCOMPARE(Paths::qemuBinary(), broken);
        QVERIFY(!VmRunner::needsQemuBuild(linuxVm));

        /* none: vitrine's, to build, whatever the VM */
        qputenv("PATH", tmp.filePath("nowhere").toLocal8Bit());
        QVERIFY(Paths::qemuBinary().isEmpty());
        QVERIFY(VmRunner::needsQemuBuild(headless, &why));
        QVERIFY(why.contains(Paths::qemuSystemName() + " is not in PATH"));
        QVERIFY(why.contains("File > Builds"));
        QVERIFY(VmRunner::needsQemuBuild(windows));
        QVERIFY(!VmRunner::needsQemuBuild(own));

        /* built: the VMs run with it */
        const QString binary = stack + "/0123456789abcdef/bin/" + Paths::qemuSystemName();
        QVERIFY(QDir().mkpath(QFileInfo(binary).path()));
        QFile built(binary);
        QVERIFY(built.open(QIODevice::WriteOnly) && built.write("#!/bin/sh\n") > 0);
        built.close();
        QVERIFY(built.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        QVERIFY(QFile::link("0123456789abcdef", stack + "/current"));
        QVERIFY(!Paths::stackQemu().isEmpty());
        QVERIFY(!VmRunner::needsQemuBuild(headless));
        QVERIFY(!VmRunner::needsQemuBuild(linuxVm));
        QVERIFY(!VmRunner::needsQemuBuild(own));
    }

    void sharesNeedSharedMemory()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);

        runner.start(ArgsFile::parse(QByteArray(kHeadless) + "#share tag=t,path=" +
                                     tmp.path().toUtf8() + "\n"));
        QCOMPARE(failed.size(), 1);
        QVERIFY(failed[0][0].toString().contains("memory"));
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
    }

    void helperFails()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);

        Paths::setVirtiofsd(script("failing-virtiofsd", "echo \"cannot share $2\" >&2\nexit 1"));
        runner.start(ArgsFile::parse(
            "-machine q35,memory-backend=mem\n"
            "-object memory-backend-memfd,id=mem,size=128M\n"
            "#share tag=t,path=" + tmp.path() + "\n"));
        QCOMPARE(runner.state(), VmRunner::State::Starting);
        QVERIFY(failed.wait(5000));
        QVERIFY2(failed[0][0].toString().contains("cannot share --shared-dir=" + tmp.path()),
                 qPrintable(failed[0][0].toString()));
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
    }

    /*
     * A VM that passes PCI devices through: QEMU starts once the preparer
     * (PciPassthrough) says they are ready, which got the addresses and the
     * memory to lock; a refusal ends the start before QEMU, with its words;
     * so does Force Off, the answer after it coming to nothing
     */
    void devicesBeforeQemu()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed), launched(&runner, &VmRunner::qemuLaunched);
        const QString ran = tmp.filePath("devices-ran");
        QStringList asked;
        qint64 askedMiB = 0;
        QList<std::pair<quint16, quint16>> askedUsb;
        std::function<void(const QString &)> answer;

        QFile::remove(ran);
        Paths::setQemuBinary(script("qemu-devices", "echo ran > " + ran.toUtf8()));
        runner.setDevicePreparer([&](const QStringList &addresses, qint64 lockMiB,
                                     const QList<std::pair<quint16, quint16>> &usb,
                                     const std::function<void(const QString &)> &done) {
            asked = addresses;
            askedMiB = lockMiB;
            askedUsb = usb;
            answer = done;
        });
        const ArgsFile args = ArgsFile::parse("-m 2G\n-device vfio-pci,host=6e:00.0\n"
                                              "-device vfio-pci,host=0000:6e:00.1\n");
        runner.start(args);
        QCOMPARE(runner.state(), VmRunner::State::Starting);
        QCOMPARE(asked, QStringList({"0000:6e:00.0", "0000:6e:00.1"}));
        QCOMPARE(askedMiB, 2048 + 1024);
        QTest::qWait(200);
        QVERIFY(!QFileInfo::exists(ran));
        QVERIFY(launched.isEmpty());
        answer(QString());
        QCOMPARE(launched.size(), 1);
        QVERIFY(launched[0][0].toLongLong() > 0);
        /* the stand-in ends at once: QEMU stopped */
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 10000);
        QCOMPARE(read(ran).trimmed(), "ran");

        QFile::remove(ran);
        failed.clear();
        launched.clear();
        runner.start(args);
        answer("PCI passthrough: 0000:6e:00.0 is in use by gnome-shell (pid 2345).");
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
        QCOMPARE(failed.size(), 1);
        QCOMPARE(failed[0][0].toString(),
                 QString("PCI passthrough: 0000:6e:00.0 is in use by gnome-shell (pid 2345)."));
        QVERIFY(launched.isEmpty());

        runner.start(args);
        QCOMPARE(runner.state(), VmRunner::State::Starting);
        runner.forceOff();
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
        answer(QString());
        QVERIFY(launched.isEmpty());
        QCOMPARE(failed.size(), 1);
        QTest::qWait(200);
        QVERIFY(!QFileInfo::exists(ran));

        /* USB devices kept by their IDs alone: asked too (the desktop keeps away from them) */
        askedUsb.clear();
        runner.start(ArgsFile::parse("-m 2G\n-device qemu-xhci\n"
                                     "-device usb-host,vendorid=0x0781,productid=0x5567\n"
                                     "-device usb-host,hostbus=1,hostaddr=4\n"));
        QCOMPARE(runner.state(), VmRunner::State::Starting);
        QCOMPARE(asked, QStringList());
        QCOMPARE(askedUsb, (QList<std::pair<quint16, quint16>>{{0x0781, 0x5567}}));
        runner.forceOff();
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
        launched.clear();

        /* none passed through: nothing asked */
        asked.clear();
        askedUsb.clear();
        answer = nullptr;
        runner.start(ArgsFile::parse("-m 2G\n"));
        QVERIFY(asked.isEmpty());
        QVERIFY(!answer);
        QCOMPARE(launched.size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 10000);
        Paths::setQemuBinary(testQemu());
    }

    /* The runner gone (vitrine quits) while the devices are made ready: virtiofsd goes too */
    void devicesPhaseEndsVirtiofsd()
    {
        const QString pidFile = tmp.filePath("devices-virtiofsd.pid");
        qint64 helper = 0;

        QFile::remove(pidFile);
        Paths::setVirtiofsd(script("devices-virtiofsd", "echo $$ > " + pidFile.toUtf8() +
                                                            "\n: >\"${1#--socket-path=}\"\n"
                                                            "while :; do sleep 0.1; done"));
        {
            VmRunner runner(id, tmp.path());
            bool asked = false;

            runner.setDevicePreparer([&asked](const QStringList &, qint64,
                                              const QList<std::pair<quint16, quint16>> &,
                                              const std::function<void(const QString &)> &) {
                asked = true;
            });
            runner.start(ArgsFile::parse("-machine q35,memory-backend=mem\n"
                                         "-object memory-backend-memfd,id=mem,size=128M\n"
                                         "#share tag=t,path=" + tmp.path().toUtf8() + "\n"
                                         "-device vfio-pci,host=6e:00.0\n"));
            /* past virtiofsd, its socket there: the devices asked for */
            QTRY_VERIFY(asked);
            helper = read(pidFile).trimmed().toLongLong();
            QVERIFY(helper > 0);
            QCOMPARE(runner.state(), VmRunner::State::Starting);
        }
        QTRY_VERIFY2(gone(helper), qPrintable(read(QString("/proc/%1/stat").arg(helper))));
        Paths::setVirtiofsd({});
    }

    void forceOffWhileWaitingForHelper()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);
        const QString pidFile = tmp.filePath("helper.pid");

        Paths::setVirtiofsd(script("slow-virtiofsd", "echo $$ > " + pidFile.toUtf8() +
                                                         "\nwhile :; do sleep 0.1; done"));
        runner.start(ArgsFile::parse(
            "-machine q35,memory-backend=mem\n"
            "-object memory-backend-memfd,id=mem,size=128M\n"
            "#share tag=t,path=" + tmp.path() + "\n"));
        QTRY_VERIFY(read(pidFile).trimmed().toLongLong() > 0);
        const qint64 helper = read(pidFile).trimmed().toLongLong();
        QCOMPARE(runner.state(), VmRunner::State::Starting);
        runner.forceOff();
        QCOMPARE(runner.state(), VmRunner::State::Stopped);
        QCOMPARE(failed.size(), 0);
        QTRY_VERIFY2(gone(helper), qPrintable(read(QString("/proc/%1/stat").arg(helper))));
    }

    /*
     * A QEMU that takes neither QMP quit nor SIGTERM: never killed by the
     * runner (a SIGKILL loses its disks' last writes), said to the user,
     * killed only when asked.  A shell stands in, its monitor answering
     * every command, in a process group of its own (its sleep goes with it).
     */
    void forceOffNeverKills()
    {
        const QStringList command = VmRunner(id, tmp.path()).commandLine({});
        FakeMonitor monitor(runDir + "/qmp.sock");
        QProcess qemu;
        qemu.setChildProcessModifier([]() { setpgid(0, 0); });
        QVERIFY(startStandIn(qemu, "/bin/sh",
                             {"-c", "trap '' TERM; while :; do sleep 0.1; done", "sh", "-qmp",
                              command[command.size() - 3]}));
        const auto end = qScopeGuard([&qemu]() { stopGroup(qemu); });
        /* processId() is 0 once it ended */
        const qint64 qemuPid = qemu.processId();
        QFile pid(runDir + "/qemu.pid");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemuPid) + '\n');
        pid.close();

        VmRunner runner(id, tmp.path());
        QSignalSpy notResponding(&runner, &VmRunner::notResponding), failed(&runner, &VmRunner::failed);
        runner.setQuitTimeout(200);
        runner.attach(ArgsFile::parse(kHeadless));
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        runner.forceOff();
        QCOMPARE(runner.state(), VmRunner::State::Stopping);
        /* quit, then SIGTERM, then the user is told: nothing more */
        QTRY_COMPARE(notResponding.size(), 1);
        QTest::qWait(1000);
        QCOMPARE(notResponding.size(), 1);
        QVERIFY(!gone(qemuPid));
        QCOMPARE(runner.state(), VmRunner::State::Stopping);
        QVERIFY(QFileInfo::exists(runDir + "/qemu.pid"));
        /* Force Off again, the user having waited: asked again */
        runner.forceOff();
        QCOMPARE(notResponding.size(), 2);
        QVERIFY(!gone(qemuPid));

        /* the user's choice */
        runner.killQemu();
        QTRY_VERIFY(gone(qemuPid));
        monitor.close();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 10000);
        QCOMPARE(failed.size(), 0);
        QVERIFY(read(runner.logPath()).contains("vitrine: QEMU killed (SIGKILL) at the user's request"));
    }

    /*
     * Its monitor closed and it runs on (stuck on its way out, or writing a
     * large disk): not Stopped while it runs, not killed, and not said
     * unless the user forces it off - then SIGTERM, then the user decides
     */
    void exitingButRunning()
    {
        const QStringList command = VmRunner(id, tmp.path()).commandLine({});
        FakeMonitor monitor(runDir + "/qmp.sock");
        QProcess qemu;
        qemu.setChildProcessModifier([]() { setpgid(0, 0); });
        QVERIFY(startStandIn(qemu, "/bin/sh",
                             {"-c", "trap '' TERM; while :; do sleep 0.1; done", "sh", "-qmp",
                              command[command.size() - 3]}));
        const auto end = qScopeGuard([&qemu]() { stopGroup(qemu); });
        /* processId() is 0 once it ended */
        const qint64 qemuPid = qemu.processId();
        QFile pid(runDir + "/qemu.pid");
        QVERIFY(pid.open(QIODevice::WriteOnly));
        pid.write(QByteArray::number(qemuPid) + '\n');
        pid.close();

        VmRunner runner(id, tmp.path());
        QSignalSpy notResponding(&runner, &VmRunner::notResponding);
        runner.setQuitTimeout(200);
        runner.attach(ArgsFile::parse(kHeadless));
        QTRY_COMPARE(runner.state(), VmRunner::State::Running);
        monitor.close();
        QTRY_COMPARE(runner.state(), VmRunner::State::Stopping);
        QTest::qWait(1000);
        QCOMPARE(notResponding.size(), 0);
        QCOMPARE(runner.state(), VmRunner::State::Stopping);
        QVERIFY(!gone(qemuPid));
        /* forced off: SIGTERM (ignored here), then the user is told */
        runner.forceOff();
        QTRY_COMPARE(notResponding.size(), 1);
        QVERIFY(!gone(qemuPid));
        /* it ends at last: stopped then */
        stopGroup(qemu);
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 10000);
        QCOMPARE(notResponding.size(), 1);
    }

    /* The QEMU of a start is the one it began with, even if the preferences
       or `current` change while virtiofsd starts */
    void oneQemuPerStart()
    {
        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);
        const QByteArray go = tmp.filePath("go").toUtf8();
        const QByteArray ran = tmp.filePath("ran").toUtf8();
        const QString first = script("qemu-first", "echo first > " + ran);
        const QString second = script("qemu-second", "echo second > " + ran);

        QFile::remove(QString::fromUtf8(go));
        QFile::remove(QString::fromUtf8(ran));
        /* opens its "socket" when told to */
        Paths::setVirtiofsd(script("waiting-virtiofsd",
                                   "while [ ! -e " + go + " ]; do sleep 0.05; done\n"
                                   ": >\"${1#--socket-path=}\"\n"
                                   "while :; do sleep 0.1; done"));
        Paths::setQemuBinary(first);
        runner.start(ArgsFile::parse("-machine q35,memory-backend=mem\n"
                                     "-object memory-backend-memfd,id=mem,size=128M\n"
                                     "#share tag=t,path=" + tmp.path() + "\n"));
        QCOMPARE(runner.state(), VmRunner::State::Starting);
        Paths::setQemuBinary(second);
        QFile f(QString::fromUtf8(go));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();

        /* the stand-in ends at once: QEMU stopped */
        QTRY_COMPARE_WITH_TIMEOUT(failed.size(), 1, 10000);
        QCOMPARE(read(QString::fromUtf8(ran)).trimmed(), "first");
        const QString log = read(runner.logPath());
        QVERIFY2(log.section('\n', 0, 0).contains(first), qPrintable(log));
        QVERIFY(!log.contains(second));
        Paths::setQemuBinary(testQemu());
        Paths::setVirtiofsd({});
    }

    void sharedFolder()
    {
        if (Paths::virtiofsd().isEmpty()) {
            VmRunner runner(id, tmp.path());
            QSignalSpy failed(&runner, &VmRunner::failed);

            runner.start(ArgsFile::parse("-machine q35,memory-backend=mem\n"
                                         "-object memory-backend-memfd,id=mem,size=128M\n"
                                         "#share tag=t,path=/tmp\n"));
            QCOMPARE(failed.size(), 1);
            QVERIFY(failed[0][0].toString().contains("virtiofsd"));
            QSKIP("virtiofsd is not installed");
        }

        VmRunner runner(id, tmp.path());
        QSignalSpy failed(&runner, &VmRunner::failed);
        QTemporaryDir shared;

        runner.start(ArgsFile::parse(QByteArray(kHeadless).replace("-machine q35\n", "") +
                                     "-machine q35,memory-backend=mem\n"
                                     "-object memory-backend-memfd,id=mem,size=128M\n"
                                     "#share tag=t,path=" + shared.path().toUtf8() + "\n"));
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Running, 20000);
        QVERIFY2(failed.isEmpty(), qPrintable(read(runner.logPath())));
        QVERIFY(read(runner.logPath()).contains("virtiofsd"));
        runner.forceOff();
        QTRY_COMPARE_WITH_TIMEOUT(runner.state(), VmRunner::State::Stopped, 15000);
        QVERIFY(failed.isEmpty());
        QTRY_VERIFY(!QFileInfo::exists(runDir + "/fs0.sock"));
    }
};

QTEST_GUILESS_MAIN(TestVmRunner)
#include "test_vmrunner.moc"
