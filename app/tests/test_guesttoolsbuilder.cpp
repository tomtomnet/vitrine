// SPDX-License-Identifier: GPL-2.0-or-later
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <cerrno>
#include <csignal>

#include "core/guesttools.h"
#include "core/guesttoolsbuilder.h"
#include "core/stackbuilder.h"

using State = GuestToolsBuilder::State;

#include "guesttoolsstandins.h"

/*
 * A stand-in for podman, for the real build-rpms.sh: `run` plays the
 * container, a process that ignores SIGTERM as bash as a container's init
 * does, and passes the client's SIGTERM on to it as podman does; `rm` and
 * `container exists` find it by its name.  Each call goes to $FAKE_PODMAN/calls.
 */
static const char kPodman[] = R"sh(#!/bin/bash
dir=$FAKE_PODMAN
echo "$*" >> "$dir/calls"
case "$1" in
container)
	[ -f "$dir/$3.pid" ] && kill -0 "$(cat "$dir/$3.pid")" 2> /dev/null
	exit ;;
rm)
	name=${*: -1}
	[ -f "$dir/$name.pid" ] && kill -KILL "$(cat "$dir/$name.pid")" 2> /dev/null
	rm -f "$dir/$name.pid"
	exit 0 ;;
run)
	shift
	while [ $# -gt 0 ]; do
		case "$1" in
		--name) name=$2; shift ;;
		-v) case "$2" in *:/out) out=${2%:/out} ;; esac; shift ;;
		-e|--security-opt) shift ;;
		--memory=*) echo "${1#*=}" > "$dir/memory" ;;
		--rm) ;;
		*) break ;;
		esac
		shift
	done
	package=${*: -1}
	( trap '' TERM INT; exec "$dir/container" "$package" "$out" ) &
	child=$!
	echo "$child" > "$dir/$name.pid"
	trap 'kill -TERM "$child" 2> /dev/null' TERM
	rc=0
	while kill -0 "$child" 2> /dev/null; do
		wait "$child"
		rc=$?
	done
	rm -f "$dir/$name.pid"
	exit "$rc" ;;
esac
exit 0
)sh";

/* What the container does, as $FAKE_CONTAINER says: ok, fail, hang */
static const char kContainer[] = R"sh(#!/bin/bash
package=$1
out=$2
echo "vitrine-build: phase: installing rpmbuild"
echo "[1/2] rpm-build 100%"
echo "vitrine-build: phase: building the packages"
echo "Executing(%build): /bin/sh -e /var/tmp/rpm-tmp.b"
echo "[1/2] cc a.c"
mode=${FAKE_CONTAINER:-ok}
case "$mode" in
fail|fail-$package) echo "error: something broke in $package"; exit 1 ;;
hang|hang-$package) echo $$ > "$FAKE_PODMAN/hang.pid"; exec sleep 300 ;;
esac
echo "[2/2] cc b.c"
touch "$out/$package-1.0-1.fc44.noarch.rpm"
echo "built: 1 packages"
)sh";

class TestGuestToolsBuilder : public QObject
{
    Q_OBJECT

    QTemporaryDir m_tmp;
    QString m_bin;
    QString m_podman;
    QString m_path;

    static bool write(const QString &path, const QByteArray &data, bool executable = false)
    {
        QFile f(path);
        if (!QDir().mkpath(QFileInfo(path).absolutePath()) ||
            !f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(data) != data.size()) {
            return false;
        }
        f.close();
        return !executable || f.setPermissions(f.permissions() | QFileDevice::ExeUser);
    }

    static QByteArray read(const QString &path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }

    static QString run(const QString &program, const QStringList &args, int *status = nullptr,
                       const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment())
    {
        QProcess p;
        p.setProcessEnvironment(env);
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(program, args);
        p.waitForFinished(60000);
        if (status) {
            *status = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        }
        return QString::fromUtf8(p.readAll());
    }

    /*
     * A guest/ with specs for the three packages and rpm-build-inside.sh;
     * build-rpms.sh and build-medium.sh the real ones (real) or stand-ins
     */
    QString guestDir(const QString &name, bool real = false)
    {
        const QString dir = m_tmp.filePath(name);
        const QByteArray rpms = QByteArray(kRpmsStandIn).replace("@HASH@", kInputsHash);
        const bool ok =
            write(dir + "/tools/vitrine-guest-tools.spec", "Name: vitrine-guest-tools\nVersion: 0.1.0\n") &&
            write(dir + "/tools/install", "#!/bin/bash\n", true) &&
            write(dir + "/mesa/mesa.spec", "Name: mesa\nVersion:        26.2.3\nRelease: 1\n") &&
            write(dir + "/mesa/mesa-fix.patch", "--- a\n+++ b\n") &&
            write(dir + "/kwin/kwin.spec", "Name: kwin\nVersion: %{kf6_version}\n") &&
            write(dir + "/rpm-build-inside.sh", "#!/bin/bash\n", true) &&
            (real ? QFile::copy(GUEST_SOURCE_DIR "/build-rpms.sh", dir + "/build-rpms.sh")
                  : write(dir + "/build-rpms.sh", rpms, true)) &&
            write(dir + "/build-medium.sh", kMediumStandIn, true);
        return ok ? dir : QString();
    }

    /* A builder of @guest into folders of @name */
    void setUp(GuestToolsBuilder &b, const QString &guest, const QString &name)
    {
        /* Fedora 44's tools, as the medium's name says */
        b.setRelease("44");
        b.setGuestDir(guest);
        b.setRpmsDir(m_tmp.filePath(name + "/rpms"));
        b.setCacheDir(m_tmp.filePath(name + "/cache"));
        b.setMediumImage(m_tmp.filePath(name + "/media/vitrine-guest-tools-fc44.img"));
        b.setMeminfo(m_tmp.filePath("meminfo-plenty"));
        b.setMemoryPoll(50);
    }

    static QString log(const QSignalSpy &output)
    {
        QString text;
        for (const QList<QVariant> &args : output) {
            text += args[0].toString();
        }
        return text;
    }

    /* Runs @builder to its end: the error, "timeout" if it did not end */
    static QString build(GuestToolsBuilder &builder, int timeout = 60000)
    {
        QSignalSpy finished(&builder, &GuestToolsBuilder::finished);
        builder.start();
        if (finished.isEmpty() && !finished.wait(timeout)) {
            return "timeout";
        }
        return finished[0][0].toString();
    }

    static QByteArray meminfo(qint64 totalMiB, qint64 availableMiB)
    {
        return QString("MemTotal:       %1 kB\nMemFree:          100000 kB\n"
                       "MemAvailable:   %2 kB\nSwapFree:       1048576 kB\n")
            .arg(totalMiB * 1024)
            .arg(availableMiB * 1024)
            .toUtf8();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_tmp.isValid());
        /* the app's data, cache and settings in here */
        qputenv("XDG_DATA_HOME", m_tmp.filePath("data").toUtf8());
        qputenv("XDG_CONFIG_HOME", m_tmp.filePath("config").toUtf8());
        qputenv("XDG_CACHE_HOME", m_tmp.filePath("cache").toUtf8());
        qunsetenv("MEMORY");
        qunsetenv("VITRINE_GUEST_DIR");
        /* podman and the medium's tools found, whatever this host has; the
           real build-rpms.sh's podman is the stand-in */
        m_bin = m_tmp.filePath("bin");
        m_podman = m_tmp.filePath("podman");
        QVERIFY(write(m_bin + "/podman", kPodman, true));
        for (const char *tool : {"mkfs.fat", "mcopy", "rpm"}) {
            QVERIFY(write(m_bin + '/' + tool, "#!/bin/sh\nexit 0\n", true));
        }
        QVERIFY(write(m_podman + "/container", kContainer, true));
        qputenv("FAKE_PODMAN", m_podman.toUtf8());
        m_path = qEnvironmentVariable("PATH");
        qputenv("PATH", (m_bin + ':' + m_path).toUtf8());
        QVERIFY(write(m_tmp.filePath("meminfo-plenty"), meminfo(65536, 60000)));
    }

    void cleanup()
    {
        qputenv("PATH", (m_bin + ':' + m_path).toUtf8());
        qunsetenv("GATE");
        qunsetenv("FAKE_CONTAINER");
        qunsetenv("FAKE_MEDIUM_FAIL");
        qunsetenv("MEMORY");
    }

    void parsesLines()
    {
        using Line = GuestToolsBuilder::Line;
        Line l = Line::parse("vitrine-build: phase: installing the build dependencies\n");
        QCOMPARE(l.kind, Line::Phase);
        QCOMPARE(l.text, "installing the build dependencies");
        QCOMPARE(Line::parse("vitrine-build: building: mesa (log: /x/mesa.log)").kind,
                 Line::Building);
        QCOMPARE(Line::parse("vitrine-build: up to date: /x/tools").text, "/x/tools");
        QCOMPARE(Line::parse("vitrine-build: built: /x/tools").kind, Line::Built);
        QCOMPARE(Line::parse("vitrine-build: missing: podman").text, "podman");
        QCOMPARE(Line::parse("vitrine-build: install: sudo dnf install podman").kind,
                 Line::Install);
        QCOMPARE(Line::parse("vitrine-build: warning: no kwin packages").kind, Line::Warning);
        l = Line::parse("vitrine-build: error: building mesa failed (status 1): see /x");
        QCOMPARE(l.kind, Line::Error);
        QCOMPARE(l.text, "building mesa failed (status 1): see /x");
        QCOMPARE(Line::parse("vitrine-build: something new").kind, Line::Other);

        l = Line::parse("[1234/5808] g++ -o a.o");
        QCOMPARE(l.kind, Line::Counted);
        QCOMPARE(l.done, 1234);
        QCOMPARE(l.total, 5808);
        l = Line::parse("[ 7/82] cpio-0:2.15-9.fc44.x86_64       100% |   6.8 MiB/s");
        QCOMPARE(l.kind, Line::Counted);
        QCOMPARE(l.done, 7);
        l = Line::parse("[ 45%] Building CXX object src/x.cpp.o");
        QCOMPARE(l.kind, Line::Percent);
        QCOMPARE(l.done, 45);
        QCOMPARE(l.total, 100);
        l = Line::parse("Executing(%build): /bin/sh -e /var/tmp/rpm-tmp.Nr86Pm");
        QCOMPARE(l.kind, Line::Section);
        QCOMPARE(l.text, "build");
        QCOMPARE(Line::parse("Processing files: mesa-libGL-26.2.3-1.xe.fc44.x86_64").text, "files");
        QCOMPARE(Line::parse("Executing(rmbuild): /bin/sh -e x").kind, Line::Other);
        QCOMPARE(Line::parse("+ /usr/bin/meson compile -C redhat-linux-build").kind, Line::Other);
    }

    void parsesMadeAndMemory()
    {
        const GuestToolsBuilder::Made made = GuestToolsBuilder::Made::parse(
            R"({"mediumId": "abc", "tools": "0.1.0-14.fc44", "built": "2026-10-05T16:30:00Z",
                "inputs": {"tools": "t1", "mesa": "m1", "medium": "x1"}})");
        QCOMPARE(made.built, QDateTime(QDate(2026, 10, 5), QTime(16, 30), QTimeZone::utc()));
        QCOMPARE(made.inputs.size(), 3);
        QCOMPARE(made.inputs.value("mesa"), "m1");
        /* an older medium's: none */
        QVERIFY(GuestToolsBuilder::Made::parse(R"({"mediumId": "abc"})").inputs.isEmpty());

        QCOMPARE(GuestToolsBuilder::memoryCapMiB(), 10240);
        const QList<std::pair<const char *, qint64>> caps = {
            {"4g", 4096}, {"6G", 6144}, {"3000m", 3000}, {"2097152k", 2048},
            {"1073741824", 1024}, {"512M", 512}, {"lots", 10240}, {"0g", 10240},
        };
        for (const auto &[value, mib] : caps) {
            qputenv("MEMORY", value);
            QCOMPARE(GuestToolsBuilder::memoryCapMiB(), mib);
        }
    }

    /* The hash is build-rpms.sh's own, in any locale: the scripts and the app agree */
    void inputsHashIsTheScripts()
    {
        const QString odd = m_tmp.filePath("odd");
        QVERIFY(QDir().mkpath(odd));
        QVERIFY(QFile::copy(GUEST_SOURCE_DIR "/build-rpms.sh", odd + "/build-rpms.sh"));
        /* names whose order differs between the C locale and en_US's */
        QVERIFY(write(odd + "/rpm-build-inside.sh", "inside\n"));
        QVERIFY(write(odd + "/kwin/kwin.spec", "spec\n"));
        QVERIFY(write(odd + "/kwin/kwin-watch-gpu.patch", "a\n"));
        QVERIFY(write(odd + "/kwin/Z-upper.patch", "b\n"));
        QVERIFY(write(odd + "/kwin/.hidden", "c\n"));
        QVERIFY(write(odd + "/kwin/sub/dir/deep", "d\n"));
        QVERIFY(write(odd + "/kwin/.dot/inner", "e\n"));
        QVERIFY(QFile::link("kwin.spec", odd + "/kwin/link-to-spec"));
        QVERIFY(QDir().mkpath(odd + "/kwin/empty"));
        QVERIFY(write(odd + "/tools/vitrine-guest-tools.spec", "t\n"));

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("LC_ALL");
        env.insert("LANG", "en_US.UTF-8");
        for (const QString &guest : {QString(GUEST_SOURCE_DIR), odd}) {
            int status = -1;
            const QString printed = run("bash", {guest + "/build-rpms.sh", "--print-inputs",
                                                 "tools", "kwin"},
                                        &status, env);
            QVERIFY2(printed.count('\n') == 2, qPrintable(printed));
            QCOMPARE(status, 0);
            for (const QString &line : printed.split('\n', Qt::SkipEmptyParts)) {
                const QString package = line.section(' ', 0, 0);
                QVERIFY2(!GuestToolsBuilder::inputsHash(guest, package).isEmpty(),
                         qPrintable(package));
                QCOMPARE(GuestToolsBuilder::inputsHash(guest, package), line.section(' ', 1));
            }
        }
        /* each file counts, links do not */
        const QString before = GuestToolsBuilder::inputsHash(odd, "kwin");
        QVERIFY(QFile::remove(odd + "/kwin/link-to-spec"));
        QCOMPARE(GuestToolsBuilder::inputsHash(odd, "kwin"), before);
        QVERIFY(write(odd + "/kwin/.dot/inner", "changed\n"));
        QVERIFY(GuestToolsBuilder::inputsHash(odd, "kwin") != before);
        QVERIFY(GuestToolsBuilder::inputsHash(odd, "mesa").isEmpty());

        QCOMPARE(GuestToolsBuilder::mediumHash(GUEST_SOURCE_DIR),
                 QString(QCryptographicHash::hash(read(GUEST_SOURCE_DIR "/build-medium.sh"),
                                                  QCryptographicHash::Sha256)
                             .toHex()));
        QCOMPARE(GuestToolsBuilder::version(GUEST_SOURCE_DIR, "kwin"), "6.8.4");
        QCOMPARE(GuestToolsBuilder::packages(GUEST_SOURCE_DIR),
                 QStringList({"tools", "mesa", "intel-media-driver", "kwayland", "kwin", "proxy",
                              "kpipewire", "qtbase",
                              "ksvg", "kirigami"}));
        /* every release's the same */
        for (const char *release : {"44", "45"}) {
            QCOMPARE(GuestToolsBuilder::packages(GUEST_SOURCE_DIR, release),
                     GuestToolsBuilder::packages(GUEST_SOURCE_DIR));
        }
        /* KWin's inputs: KWayland's key, which it is built against */
        QVERIFY(GuestToolsBuilder::inputLines(GUEST_SOURCE_DIR, "kwin")
                    .endsWith("\ndep kwayland " +
                              GuestToolsBuilder::inputsHash(GUEST_SOURCE_DIR, "kwayland").toUtf8() +
                              '\n'));
    }

    /* guest/ found as host/ is: chosen, installed with the app, or the source tree's */
    void findsTheScripts()
    {
        const QString installed = m_tmp.filePath("inst");
        const QString binary = installed + "/bin/vitrine-test";
        const auto guestOf = [&binary](const QString &chosen) {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("BUILDER_PRINT_GUEST", "1");
            if (!chosen.isNull()) {
                env.insert("VITRINE_GUEST_DIR", chosen);
            }
            return run(binary, {}, nullptr, env).trimmed();
        };

        /* a copy, not a link: the app's folder is its binary's, links resolved */
        QVERIFY(QDir().mkpath(installed + "/bin"));
        QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), binary));
        QCOMPARE(guestOf({}), QFileInfo(GUEST_SOURCE_DIR).canonicalFilePath());
        for (const char *script : {"build-rpms.sh", "build-medium.sh", "rpm-build-inside.sh"}) {
            QVERIFY(write(installed + "/share/vitrine/guest/" + script, "#!/bin/bash\n", true));
        }
        QCOMPARE(guestOf({}), installed + "/share/vitrine/guest");
        const QString chosen = guestDir("chosen-guest");
        QCOMPARE(guestOf(chosen), chosen);
        /* that one or none */
        QCOMPARE(guestOf(m_tmp.filePath("nowhere")), "");
    }

    /* Out of date by the inputs the medium records, as the scripts tell them */
    void states()
    {
        const QString guest = guestDir("state-guest");
        const QString image = m_tmp.filePath("state/vitrine-guest-tools-fc44.img");
        const QString manifest = m_tmp.filePath("state/vitrine-guest-tools-fc44.json");
        const auto inputs = [&guest](const QString &medium) {
            return QString(R"("inputs": {"tools": "%1", "mesa": "%2", "kwin": "%3", "medium": "%4"})")
                .arg(GuestToolsBuilder::inputsHash(guest, "tools"),
                     GuestToolsBuilder::inputsHash(guest, "mesa"),
                     GuestToolsBuilder::inputsHash(guest, "kwin"), medium);
        };
        const QString medium = GuestToolsBuilder::mediumHash(guest);

        QCOMPARE(GuestToolsBuilder::state(m_tmp.filePath("nowhere"), image), State::NoSources);
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::NotBuilt);
        QVERIFY(write(image, "image\n"));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::NotBuilt);
        /* an older Vitrine's: no inputs */
        QVERIFY(write(manifest, R"({"mediumId": "a", "tools": "0.1.0-14.fc44"})"));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::Outdated);
        QVERIFY(write(manifest, QString(R"({"mediumId": "a", "tools": "0.1.0-14.fc44", %1})")
                                    .arg(inputs(medium)).toUtf8()));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::UpToDate);
        /* a patch, or the script that makes the medium */
        QVERIFY(write(guest + "/mesa/mesa-fix.patch", "--- a\n+++ c\n"));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::Outdated);
        QVERIFY(write(manifest, QString(R"({"mediumId": "a", "tools": "0.1.0-14.fc44", %1})")
                                    .arg(inputs("other")).toUtf8()));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::Outdated);
        QVERIFY(write(manifest, QString(R"({"mediumId": "a", "tools": "0.1.0-14.fc44", %1})")
                                    .arg(inputs(medium)).toUtf8()));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::UpToDate);
        /* a package the medium lacks */
        QVERIFY(write(manifest, QString(R"({"mediumId": "a", "tools": "0.1.0-14.fc44",
                                           "inputs": {"tools": "%1", "medium": "%2"}})")
                                    .arg(GuestToolsBuilder::inputsHash(guest, "tools"), medium)
                                    .toUtf8()));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::Outdated);
        /* the app's own: in its data folder, one of each per Fedora release */
        QCOMPARE(GuestToolsBuilder::mediumImage("44"), GuestTools::dataDir() +
                                                           "/vitrine-guest-tools-fc44.img");
        QCOMPARE(GuestToolsBuilder::mediumImage("45"), GuestTools::dataDir() +
                                                           "/vitrine-guest-tools-fc45.img");
        QCOMPARE(GuestToolsBuilder::rpmsDir("45"), GuestTools::dataDir() + "/rpms/fc45");
        QVERIFY(GuestToolsBuilder::rpmsDir("44").startsWith(m_tmp.filePath("data/vitrine/")));
        QVERIFY(GuestToolsBuilder::cacheDir("44").startsWith(m_tmp.filePath("cache/vitrine/")));
        QVERIFY(GuestToolsBuilder::cacheDir("45").endsWith("/guest-build/fc45"));
    }

    /* The packages not built from these sources, then the medium */
    void plans()
    {
        const QString guest = guestDir("plan-guest");
        const QString rpms = m_tmp.filePath("plan-rpms");
        const auto names = [&]() {
            QStringList list;
            for (const GuestToolsBuilder::Step &s : GuestToolsBuilder::plan(guest, rpms)) {
                list << s.name + (s.heavy ? "*" : "");
            }
            return list;
        };

        QCOMPARE(names(), QStringList({"tools", "mesa*", "kwin*", "medium"}));
        const QList<GuestToolsBuilder::Step> steps = GuestToolsBuilder::plan(guest, rpms);
        QCOMPARE(steps[0].text, "building vitrine-guest-tools 0.1.0");
        QCOMPARE(steps[1].text, "building Mesa 26.2.3");
        /* a macro: no version */
        QCOMPARE(steps[2].text, "building KWin");
        QCOMPARE(steps[3].text, "making the medium");

        QVERIFY(write(rpms + "/tools/.inputs",
                      GuestToolsBuilder::inputsHash(guest, "tools").toUtf8() + '\n'));
        QVERIFY(write(rpms + "/kwin/.inputs", "an older one\n"));
        QCOMPARE(names(), QStringList({"mesa*", "kwin*", "medium"}));
        QVERIFY(write(rpms + "/mesa/.inputs", GuestToolsBuilder::inputsHash(guest, "mesa").toUtf8()));
        QVERIFY(write(rpms + "/kwin/.inputs", GuestToolsBuilder::inputsHash(guest, "kwin").toUtf8()));
        QCOMPARE(names(), QStringList({"medium"}));
    }

    /*
     * The Mesa for Flatpak apps (kind=flatpak): a step before the medium
     * while its folder has no build of these sources; build-flatpak.sh, into
     * that folder and with a cache of its own, which the medium is told of
     * too; and the medium out of date without it
     */
    void flatpakStep()
    {
        const QString guest = guestDir("flatpak-guest");
        QVERIFY(!guest.isEmpty());
        QVERIFY(write(guest + "/components.conf",
                      "[tools]\nspec=tools/vitrine-guest-tools.spec\n"
                      "[mesa]\nspec=mesa/mesa.spec\nheavy=1\n"
                      "[flatpak]\ntitle=Mesa for Flatpak apps\nkind=flatpak\nheavy=1\n"
                      "[medium]\nkind=medium\ndeps=tools mesa flatpak\n"));
        QVERIFY(write(guest + "/flatpak/branches.conf",
                      "[25.08]\nmesa=26.2.7\npatches=mesa/mesa-fix.patch\n"));
        QVERIFY(write(guest + "/build-flatpak.sh", kFlatpakStandIn, true));
        /* the medium's folders, as it is told them */
        QVERIFY(write(guest + "/build-medium.sh",
                      QByteArray(kMediumStandIn)
                          .replace("echo \"$*\" >> \"$here/medium-args\"",
                                   "echo \"$FLATPAK_DIR\" > \"$here/medium-flatpak\""),
                      true));
        const QString hash = GuestToolsBuilder::flatpakHash(guest);
        QVERIFY(!hash.isEmpty());
        QVERIFY(write(guest + "/flatpak-hash", hash.toUtf8() + '\n'));
        QCOMPARE(GuestToolsBuilder::flatpakId(guest), "flatpak");
        QCOMPARE(GuestToolsBuilder::flatpakId(guestDir("flatpak-none")), QString());
        const QString rpms = m_tmp.filePath("flatpak/rpms");
        const QString out = m_tmp.filePath("flatpak/data/flatpak");
        const auto names = [&]() {
            QStringList list;
            for (const GuestToolsBuilder::Step &s : GuestToolsBuilder::plan(guest, rpms, "44", out)) {
                list << s.name + (s.heavy ? "*" : "");
            }
            return list;
        };

        /* no package of build-rpms.sh */
        QCOMPARE(GuestToolsBuilder::packages(guest), QStringList({"tools", "mesa"}));
        QCOMPARE(names(), QStringList({"tools", "mesa*", "flatpak*", "medium"}));
        QCOMPARE(GuestToolsBuilder::step(guest, "flatpak").text, "building Mesa for Flatpak apps");
        QVERIFY(write(out + "/.inputs", "an older one\n"));
        QCOMPARE(names(), QStringList({"tools", "mesa*", "flatpak*", "medium"}));
        QVERIFY(write(out + "/.inputs", hash.toUtf8() + '\n'));
        QCOMPARE(names(), QStringList({"tools", "mesa*", "medium"}));
        QVERIFY(QFile::remove(out + "/.inputs"));

        GuestToolsBuilder b;
        setUp(b, guest, "flatpak");
        b.setFlatpakDir(out);
        b.setFlatpakCacheDir(m_tmp.filePath("flatpak/flatpak-cache"));
        QSignalSpy done(&b, &GuestToolsBuilder::packageDone);
        QSignalSpy finished(&b, &GuestToolsBuilder::finished);
        b.start(QStringList{"flatpak", "medium"});
        QVERIFY(finished.wait(20000));
        QCOMPARE(finished[0][0].toString(), QString());
        QCOMPARE(done.size(), 1);
        QCOMPARE(done[0][0].toString(), "flatpak");
        QCOMPARE(read(guest + "/flatpak-args"), "--verbose\n");
        QCOMPARE(read(guest + "/flatpak-env"),
                 QString("CACHE_DIR=%1\nFLATPAK_DIR=%2\n")
                     .arg(m_tmp.filePath("flatpak/flatpak-cache"), out)
                     .toUtf8());
        QCOMPARE(read(guest + "/medium-flatpak"), out.toUtf8() + '\n');
        QCOMPARE(GuestToolsBuilder::builtFlatpak(out), hash);
        QCOMPARE(names(), QStringList({"tools", "mesa*", "medium"}));
        /* a failed build: no medium after it */
        qputenv("FAKE_FLATPAK_FAIL", "1");
        finished.clear();
        b.start(QStringList{"flatpak", "medium"});
        QVERIFY(finished.wait(20000));
        qunsetenv("FAKE_FLATPAK_FAIL");
        QCOMPARE(finished[0][0].toString(), "No build of freedesktop-sdk");
        QCOMPARE(b.step(), 1);

        /* the medium: out of date without it */
        const QString image = m_tmp.filePath("flatpak/state/vitrine-guest-tools-fc44.img");
        QVERIFY(write(image, "image\n"));
        const auto manifest = [&](const QString &flatpak) {
            return write(GuestToolsBuilder::manifestOf(image),
                         QString(R"({"mediumId": "a", "tools": "0.1.0-14.fc44", "inputs": {"tools": "%1",
                                     "mesa": "%2", %3"medium": "%4"}})")
                             .arg(GuestToolsBuilder::inputsHash(guest, "tools"),
                                  GuestToolsBuilder::inputsHash(guest, "mesa"),
                                  flatpak.isEmpty() ? QString()
                                                    : QString("\"flatpak\": \"%1\", ").arg(flatpak),
                                  GuestToolsBuilder::mediumHash(guest))
                             .toUtf8());
        };
        QVERIFY(manifest({}));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::Outdated);
        QVERIFY(manifest("other"));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::Outdated);
        QVERIFY(manifest(hash));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::UpToDate);
        /* a medium without it: neither built nor looked for */
        QVERIFY(QFile::remove(out + "/.inputs"));
        QVERIFY(write(guest + "/components.conf",
                      "[tools]\nspec=tools/vitrine-guest-tools.spec\n"
                      "[mesa]\nspec=mesa/mesa.spec\nheavy=1\n"
                      "[flatpak]\ntitle=Mesa for Flatpak apps\nkind=flatpak\nheavy=1\n"
                      "[medium]\nkind=medium\ndeps=tools mesa\n"));
        QCOMPARE(names(), QStringList({"tools", "mesa*", "medium"}));
        QVERIFY(manifest({}));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::UpToDate);
        /* the app's own: every release's */
        QCOMPARE(GuestToolsBuilder::flatpakDir(), GuestTools::dataDir() + "/flatpak");
        QCOMPARE(GuestToolsBuilder::flatpakCacheDir(), m_tmp.filePath("cache/vitrine/flatpak-build"));
    }

    /*
     * One Fedora release's tools: its packages (components.conf's releases=),
     * its plan and its medium's state; the real build-rpms.sh's packages for
     * each release, as the app's
     */
    void perRelease()
    {
        const QString guest = guestDir("release-guest", true);
        QVERIFY(!guest.isEmpty());
        QVERIFY(write(guest + "/components.conf",
                      "[tools]\nspec=tools/vitrine-guest-tools.spec\n"
                      "[mesa]\nspec=mesa/mesa.spec\nheavy=1\n"
                      "[kwin]\nspec=kwin/kwin.spec\nheavy=1\nreleases=44\n"
                      "[medium]\nkind=medium\ndeps=tools mesa kwin\n"));
        QCOMPARE(GuestToolsBuilder::packages(guest), QStringList({"tools", "mesa", "kwin"}));
        QCOMPARE(GuestToolsBuilder::packages(guest, "44"), QStringList({"tools", "mesa", "kwin"}));
        QCOMPARE(GuestToolsBuilder::packages(guest, "45"), QStringList({"tools", "mesa"}));
        QStringList names;
        for (const GuestToolsBuilder::Step &s :
             GuestToolsBuilder::plan(guest, m_tmp.filePath("release-rpms"), "45")) {
            names << s.name;
        }
        QCOMPARE(names, QStringList({"tools", "mesa", "medium"}));

        /* the medium of 45: up to date without KWin, which is not built for it */
        const QString image = m_tmp.filePath("release/vitrine-guest-tools-fc45.img");
        QVERIFY(write(image, "image\n"));
        QVERIFY(write(GuestToolsBuilder::manifestOf(image),
                      QString(R"({"mediumId": "b", "fedora": "45", "tools": "0.1.0-14.fc45",
                                  "inputs": {"tools": "%1", "mesa": "%2", "medium": "%3"}})")
                          .arg(GuestToolsBuilder::inputsHash(guest, "tools"),
                               GuestToolsBuilder::inputsHash(guest, "mesa"),
                               GuestToolsBuilder::mediumHash(guest))
                          .toUtf8()));
        QCOMPARE(GuestToolsBuilder::state(guest, image, "45"), State::UpToDate);
        /* as 44's, it lacks KWin */
        QCOMPARE(GuestToolsBuilder::state(guest, image, "44"), State::Outdated);

        /* the script's packages for each release, as the app's */
        for (const QString &release : {QString("44"), QString("45")}) {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("FEDORA_RELEASE", release);
            int status = -1;
            const QString printed = run("bash", {guest + "/build-rpms.sh", "--print-inputs"},
                                        &status, env);
            QCOMPARE(status, 0);
            QStringList listed;
            for (const QString &line : printed.split('\n', Qt::SkipEmptyParts)) {
                listed << line.section(' ', 0, 0);
            }
            QCOMPARE(listed, GuestToolsBuilder::packages(guest, release));
        }
        /* a package not built for the release, asked for: refused */
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("FEDORA_RELEASE", "45");
        int status = -1;
        const QString refused = run("bash", {guest + "/build-rpms.sh", "--print-inputs", "kwin"},
                                    &status, env);
        QCOMPARE(status, 2);
        QVERIFY2(refused.contains("kwin is not built for Fedora 45"), qPrintable(refused));

        /* a builder builds the newest release's until told another */
        GuestToolsBuilder b;
        QCOMPARE(b.release(), GuestTools::newestRelease());
        b.setRelease("44");
        QCOMPARE(b.release(), "44");
    }

    /*
     * A package built against another (deps=, KWin against KWayland): that
     * one's key in its inputs, the script's and the app's alike; built after
     * it, with its packages in the container; never without its build
     */
    void buildsAgainstItsDeps()
    {
        const QString guest = guestDir("deps-guest", true);
        QVERIFY(!guest.isEmpty());
        QVERIFY(write(guest + "/kwayland/kwayland.spec", "Name: kwayland\nVersion: 6.8.2\n"));
        const QByteArray conf = "[tools]\nspec=tools/vitrine-guest-tools.spec\n"
                                "[mesa]\nspec=mesa/mesa.spec\nheavy=1\n"
                                "[kwayland]\nspec=kwayland/kwayland.spec\nreleases=44\n"
                                "[kwin]\nspec=kwin/kwin.spec\nheavy=1\ndeps=kwayland\nreleases=44\n"
                                "[medium]\nkind=medium\ndeps=tools mesa kwayland kwin\n";
        QVERIFY(write(guest + "/components.conf", conf));
        const QString kwayland = GuestToolsBuilder::inputsHash(guest, "kwayland");
        QVERIFY(!kwayland.isEmpty());
        QVERIFY(!GuestToolsBuilder::inputLines(guest, "kwayland").contains("dep "));
        QVERIFY(GuestToolsBuilder::inputLines(guest, "kwin")
                    .endsWith(("\ndep kwayland " + kwayland + '\n').toUtf8()));
        const auto printedKeys = [&guest](const QStringList &packages = {}) {
            int status = -1;
            const QString printed =
                run("bash", QStringList{guest + "/build-rpms.sh", "--print-inputs"} + packages,
                    &status);
            QHash<QString, QString> keys;
            for (const QString &line : printed.split('\n', Qt::SkipEmptyParts)) {
                keys.insert(line.section(' ', 0, 0), line.section(' ', 1));
            }
            return status == 0 ? keys : QHash<QString, QString>();
        };
        QHash<QString, QString> keys = printedKeys();
        QCOMPARE(keys.size(), 4);
        for (auto it = keys.begin(); it != keys.end(); ++it) {
            QCOMPARE(GuestToolsBuilder::inputsHash(guest, it.key()), it.value());
        }

        /* KWayland's sources changed: KWin's key too, not the others' */
        const QString kwin = GuestToolsBuilder::inputsHash(guest, "kwin");
        const QString tools = GuestToolsBuilder::inputsHash(guest, "tools");
        QVERIFY(write(guest + "/kwayland/0001-fix.patch", "--- a\n+++ b\n"));
        QVERIFY(GuestToolsBuilder::inputsHash(guest, "kwayland") != kwayland);
        QVERIFY(GuestToolsBuilder::inputsHash(guest, "kwin") != kwin);
        QCOMPARE(GuestToolsBuilder::inputsHash(guest, "tools"), tools);
        keys = printedKeys({"kwin"});
        QCOMPARE(keys.value("kwin"), GuestToolsBuilder::inputsHash(guest, "kwin"));

        /* KWin alone, KWayland neither built nor asked for: refused, before any container */
        const QString rpms = m_tmp.filePath("deps/rpms");
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("RPMS_DIR", rpms);
        env.insert("CACHE_DIR", m_tmp.filePath("deps/cache"));
        const QString refusal = "vitrine-build: error: kwin is built against kwayland, which is "
                                "not built from its sources: build it first "
                                "(guest/build-rpms.sh kwayland kwin)";
        int status = -1;
        QFile::remove(m_podman + "/calls");
        QString out = run("bash", {guest + "/build-rpms.sh", "kwin"}, &status, env);
        QCOMPARE(status, 1);
        QVERIFY2(out.contains(refusal), qPrintable(out));
        QVERIFY(!QFileInfo::exists(m_podman + "/calls"));
        QVERIFY(!QFileInfo::exists(rpms + "/kwin"));

        /* both, asked for in any order: KWayland first, its packages in KWin's container */
        out = run("bash", {guest + "/build-rpms.sh", "kwin", "kwayland"}, &status, env);
        QVERIFY2(status == 0, qPrintable(out));
        QVERIFY(out.indexOf("building: kwayland") >= 0);
        QVERIFY(out.indexOf("building: kwayland") < out.indexOf("building: kwin"));
        /* (the calls' lines: the prepare script's own lines too) */
        const QByteArray calls = read(m_podman + "/calls");
        QStringList runs;
        for (const QByteArray &call : calls.split('\n')) {
            if (call.startsWith("run ")) {
                runs << QString::fromUtf8(call);
            }
        }
        QCOMPARE(runs.size(), 2);
        QVERIFY2(runs[0].contains("vitrine-rpm-kwayland-") && !runs[0].contains(":/deps/"),
                 qPrintable(runs[0]));
        QVERIFY2(runs[1].contains("vitrine-rpm-kwin-") &&
                     runs[1].contains("-v " + rpms + "/kwayland:/deps/kwayland:ro "),
                 qPrintable(runs[1]));
        QVERIFY(calls.contains("rpm-build-inside.sh \"$t\" prepare kwin kwin\n"));
        QCOMPARE(read(rpms + "/kwin/.inputs").trimmed(),
                 GuestToolsBuilder::inputsHash(guest, "kwin").toUtf8());
        QCOMPARE(read(rpms + "/kwin/.inputs.list"), GuestToolsBuilder::inputLines(guest, "kwin"));
        /* the app's plan: nothing of them left */
        QStringList names;
        for (const GuestToolsBuilder::Step &s : GuestToolsBuilder::plan(guest, rpms, "44")) {
            names << s.name;
        }
        QCOMPARE(names, QStringList({"tools", "mesa", "medium"}));

        /* KWayland's sources changed since: KWin refused again, built with it */
        QVERIFY(write(guest + "/kwayland/0001-fix.patch", "--- a\n+++ c\n"));
        names.clear();
        for (const GuestToolsBuilder::Step &s : GuestToolsBuilder::plan(guest, rpms, "44")) {
            names << s.name;
        }
        QCOMPARE(names, QStringList({"tools", "mesa", "kwayland", "kwin", "medium"}));
        QFile::remove(m_podman + "/calls");
        out = run("bash", {guest + "/build-rpms.sh", "kwin"}, &status, env);
        QCOMPARE(status, 1);
        QVERIFY2(out.contains(refusal), qPrintable(out));
        QVERIFY(!QFileInfo::exists(m_podman + "/calls"));
        out = run("bash", {guest + "/build-rpms.sh", "kwayland", "kwin"}, &status, env);
        QVERIFY2(status == 0 && out.contains("vitrine-build: built: " + rpms + "/kwin"),
                 qPrintable(out));
        QCOMPARE(read(rpms + "/kwin/.inputs.list"), GuestToolsBuilder::inputLines(guest, "kwin"));

        /* a dep that is no package here, or one built against itself: no key, refused */
        QVERIFY(write(guest + "/components.conf",
                      QByteArray(conf).replace("deps=kwayland\n", "deps=nothing\n")));
        QVERIFY(GuestToolsBuilder::inputsHash(guest, "kwin").isEmpty());
        out = run("bash", {guest + "/build-rpms.sh", "--print-inputs", "kwin"}, &status);
        QCOMPARE(status, 2);
        QVERIFY2(out.contains("kwin is built against nothing: no folder nothing with its spec"),
                 qPrintable(out));
        QVERIFY(write(guest + "/components.conf",
                      QByteArray(conf).replace("[kwayland]\n", "[kwayland]\ndeps=kwin\n")));
        QVERIFY(GuestToolsBuilder::inputsHash(guest, "kwin").isEmpty());
        QVERIFY(GuestToolsBuilder::inputsHash(guest, "kwayland").isEmpty());
        out = run("bash", {guest + "/build-rpms.sh", "--print-inputs", "kwin"}, &status);
        QCOMPARE(status, 2);
        QVERIFY2(out.contains("kwayland is built against kwin, which is built against it"),
                 qPrintable(out));
    }

    /* The steps, their phases and progress from the scripts' lines, and the medium */
    void runsTheScripts()
    {
        const QString guest = guestDir("run-guest");
        GuestToolsBuilder b;
        setUp(b, guest, "run");
        QSignalSpy started(&b, &GuestToolsBuilder::started);
        QSignalSpy steps(&b, &GuestToolsBuilder::stepStarted);
        QSignalSpy phases(&b, &GuestToolsBuilder::phaseChanged);
        QSignalSpy progress(&b, &GuestToolsBuilder::progress);
        QSignalSpy output(&b, &GuestToolsBuilder::output);
        QSignalSpy built(&b, &GuestToolsBuilder::built);

        QCOMPARE(build(b), "");
        QCOMPARE(started.size(), 1);
        QCOMPARE(built.size(), 1);
        QVERIFY(!b.isRunning());
        QVERIFY(!b.wasStopped());
        QVERIFY(b.error().isEmpty());

        QCOMPARE(steps.size(), 4);
        for (int i = 0; i < 4; i++) {
            QCOMPARE(steps[i][0].toInt(), i + 1);
            QCOMPARE(steps[i][1].toInt(), 4);
        }
        QCOMPARE(steps[1][2].toString(), "building Mesa 26.2.3");
        QCOMPARE(steps[3][2].toString(), "making the medium");
        /* each package by itself, the container's output passed on */
        QCOMPARE(read(guest + "/rpms-args"), "--verbose tools\n--verbose mesa\n--verbose kwin\n");
        QCOMPARE(read(guest + "/medium-args"), "\n");
        const QByteArray env = QString("CACHE_DIR=%1\nFEDORA_RELEASE=44\nOUT=%2\nRPMS_DIR=%3\n")
                                   .arg(m_tmp.filePath("run/cache"),
                                        m_tmp.filePath("run/media/vitrine-guest-tools-fc44.img"),
                                        m_tmp.filePath("run/rpms"))
                                   .toUtf8();
        QCOMPARE(read(guest + "/rpms-env"), env);
        QCOMPARE(read(guest + "/medium-env"), env);

        /* the phases of a package's build: the container's, then rpmbuild's */
        QStringList named;
        for (const QList<QVariant> &p : phases) {
            if (!p[0].toString().isEmpty() && !named.contains(p[0].toString())) {
                named << p[0].toString();
            }
        }
        QCOMPARE(named, QStringList({"installing rpmbuild", "downloading the sources",
                                     "building the packages", "unpacking and patching the sources",
                                     "compiling", "installing", "making the packages",
                                     "making the repository"}));
        /* counts while dnf installs and while it compiles, none else */
        QList<std::pair<int, int>> counts;
        for (const QList<QVariant> &p : progress) {
            if (p[1].toInt() > 0 && !counts.contains({p[0].toInt(), p[1].toInt()})) {
                counts.append({p[0].toInt(), p[1].toInt()});
            }
        }
        QCOMPARE(counts, (QList<std::pair<int, int>>{{1, 82}, {82, 82}, {1, 5808}, {5808, 5808},
                                                     {13, 100}}));
        QCOMPARE(b.warnings(), QStringList({"a warning of tools", "a warning of mesa",
                                            "a warning of kwin"}));
        QVERIFY(log(output).contains("[5808/5808] g++"));
        QVERIFY(b.log().contains("bash " + guest + "/build-medium.sh"));

        /* a medium of these sources: up to date, nothing left to build but the medium */
        const QString image = m_tmp.filePath("run/media/vitrine-guest-tools-fc44.img");
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::UpToDate);
        QCOMPARE(GuestToolsBuilder::plan(guest, m_tmp.filePath("run/rpms")).size(), 1);
        QCOMPARE(GuestToolsBuilder::made(image).built.date(), QDate(2026, 10, 5));

        /* again: the medium alone */
        steps.clear();
        QCOMPARE(build(b), "");
        QCOMPARE(steps.size(), 1);
        QCOMPARE(read(guest + "/rpms-args").count('\n'), 3);
    }

    /* guest/published.sh where the tree has it: vitrine's published build
       downloaded, with no wait for memory; else (status 3) the build, after
       the wait */
    void takesPublishedBuilds()
    {
        const QString guest = guestDir("published-guest");
        QVERIFY(write(guest + "/published.sh",
                      "#!/bin/bash\n"
                      "echo \"$*\" >> \"$(dirname \"$0\")/published-args\"\n"
                      "[ \"$1\" = --no-build ] || exit 2\n"
                      "if [ \"$2\" = kwin ]; then\n"
                      "  mkdir -p \"$RPMS_DIR/kwin\"\n"
                      "  echo 'vitrine-build: phase: downloading 5 packages'\n"
                      "  echo \"vitrine-build: downloaded: $RPMS_DIR/kwin\"\n"
                      "  exit 0\n"
                      "fi\n"
                      "echo \"vitrine-build: phase: vitrine's package repository has no build of these inputs\"\n"
                      "exit 3\n",
                      true));
        const QString meminfo = m_tmp.filePath("meminfo-published");
        QVERIFY(write(meminfo, this->meminfo(20480, 1000)));
        GuestToolsBuilder b;
        setUp(b, guest, "published");
        b.setMeminfo(meminfo);
        QSignalSpy done(&b, &GuestToolsBuilder::packageDone);
        QSignalSpy finished(&b, &GuestToolsBuilder::finished);

        b.start(QStringList{"tools", "mesa", "kwin"});
        /* the tools built, Mesa's build waits for its memory */
        QTRY_VERIFY_WITH_TIMEOUT(b.isWaiting() || !finished.isEmpty(), 20000);
        QVERIFY(b.isWaiting());
        QCOMPARE(read(guest + "/published-args"), "--no-build tools\n--no-build mesa\n");
        QCOMPARE(read(guest + "/rpms-args"), "--verbose tools\n");
        b.proceed();
        /* KWin downloaded, low as the memory is */
        QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 20000);
        QCOMPARE(finished[0][0].toString(), "");
        QCOMPARE(read(guest + "/published-args"), "--no-build tools\n--no-build mesa\n--no-build kwin\n");
        QCOMPARE(read(guest + "/rpms-args"), "--verbose tools\n--verbose mesa\n");
        QCOMPARE(done.size(), 3);
        QCOMPARE(done[0][0].toString(), "tools");
        QCOMPARE(done[0][2].toBool(), false);
        QCOMPARE(done[1][0].toString(), "mesa");
        QCOMPARE(done[1][2].toBool(), false);
        QCOMPARE(done[2][0].toString(), "kwin");
        QCOMPARE(done[2][2].toBool(), true);
        QVERIFY(b.log().contains("no build of these inputs"));
    }

    /* The steps asked for, in their order; each package told once there */
    void buildsTheStepsAsked()
    {
        const QString guest = guestDir("steps-guest");
        GuestToolsBuilder b;
        setUp(b, guest, "steps");
        QSignalSpy steps(&b, &GuestToolsBuilder::stepStarted);
        QSignalSpy done(&b, &GuestToolsBuilder::packageDone);
        QSignalSpy built(&b, &GuestToolsBuilder::built);
        QSignalSpy finished(&b, &GuestToolsBuilder::finished);

        b.start(QStringList{"kwin", "tools"});
        QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 20000);
        QCOMPARE(finished[0][0].toString(), "");
        QCOMPARE(steps.size(), 2);
        /* its spec's version is a macro: none shown */
        QCOMPARE(steps[0][2].toString(), "building KWin");
        QCOMPARE(steps[1][2].toString(), "building vitrine-guest-tools 0.1.0");
        QCOMPARE(read(guest + "/rpms-args"), "--verbose kwin\n--verbose tools\n");
        QCOMPARE(done.size(), 2);
        QCOMPARE(done[0][0].toString(), "kwin");
        QCOMPARE(done[0][1].toBool(), false);
        QCOMPARE(done[0][2].toBool(), false);
        QCOMPARE(done[1][0].toString(), "tools");
        /* no medium among them: none made */
        QVERIFY(built.isEmpty());
        QVERIFY(!QFileInfo::exists(guest + "/medium-args"));
    }

    /*
     * The real build-rpms.sh: the lines of a build's inputs kept with it,
     * the build it replaces kept beside it and brought back when the inputs
     * go back to it; the compiler cache in the cache folder
     */
    void keepsThePreviousBuild()
    {
        const QString guest = guestDir("previous-guest", true);
        const QString rpms = m_tmp.filePath("previous/rpms");
        const QString cache = m_tmp.filePath("previous/cache");
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        int status = -1;
        env.insert("RPMS_DIR", rpms);
        env.insert("CACHE_DIR", cache);
        const auto buildTools = [&]() {
            return run("bash", {guest + "/build-rpms.sh", "tools"}, &status, env);
        };

        QFile::remove(m_podman + "/calls");
        QString out = buildTools();
        QVERIFY2(status == 0 && out.contains("vitrine-build: built: " + rpms + "/tools"),
                 qPrintable(out));
        const QByteArray first = read(rpms + "/tools/.inputs").trimmed();
        QCOMPARE(first, GuestToolsBuilder::inputsHash(guest, "tools").toUtf8());
        QCOMPARE(read(rpms + "/tools/.inputs.list"), GuestToolsBuilder::inputLines(guest, "tools"));
        QVERIFY(!QFileInfo::exists(rpms + "/tools.previous"));
        QVERIFY2(read(m_podman + "/calls").contains((cache + "/ccache:/ccache").toUtf8()),
                 read(m_podman + "/calls").constData());
        QVERIFY(read(m_podman + "/calls").contains("CCACHE_MAXSIZE=8G"));
        QVERIFY(QFileInfo(cache + "/ccache").isDir());

        /* other inputs: built, the one before kept */
        QVERIFY(write(guest + "/tools/install", "#!/bin/bash\necho 2\n", true));
        out = buildTools();
        QVERIFY2(status == 0 && out.contains("vitrine-build: built: " + rpms + "/tools"),
                 qPrintable(out));
        const QByteArray second = read(rpms + "/tools/.inputs").trimmed();
        QVERIFY(second != first);
        QCOMPARE(read(rpms + "/tools.previous/.inputs").trimmed(), first);

        /* back to the first inputs: brought back, no container */
        QVERIFY(write(guest + "/tools/install", "#!/bin/bash\n", true));
        QFile::remove(m_podman + "/calls");
        out = buildTools();
        QVERIFY2(status == 0 && out.contains("vitrine-build: restored: " + rpms + "/tools"),
                 qPrintable(out));
        QVERIFY(!QFileInfo::exists(m_podman + "/calls"));
        QCOMPARE(read(rpms + "/tools/.inputs").trimmed(), first);
        QCOMPARE(read(rpms + "/tools.previous/.inputs").trimmed(), second);

        /* the app hears of it */
        GuestToolsBuilder b;
        setUp(b, guest, "previous");
        QSignalSpy done(&b, &GuestToolsBuilder::packageDone);
        QSignalSpy finished(&b, &GuestToolsBuilder::finished);
        QVERIFY(write(guest + "/tools/install", "#!/bin/bash\necho 2\n", true));
        b.start(QStringList{"tools"});
        QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 20000);
        QCOMPARE(finished[0][0].toString(), "");
        QCOMPARE(done.size(), 1);
        QCOMPARE(done[0][1].toBool(), true);
        QCOMPARE(read(rpms + "/tools/.inputs").trimmed(), second);

        /* without the compiler cache */
        env.insert("CCACHE", "0");
        QVERIFY(write(guest + "/tools/install", "#!/bin/bash\necho 3\n", true));
        QFile::remove(m_podman + "/calls");
        out = buildTools();
        QVERIFY2(status == 0, qPrintable(out));
        QVERIFY(!read(m_podman + "/calls").contains("/ccache"));
    }

    /* A package that fails: its error, the last good packages and medium kept */
    void failureKeepsTheLastGoodMedium()
    {
        const QString guest = guestDir("fail-guest", true);
        GuestToolsBuilder b;
        setUp(b, guest, "fail");
        const QString rpms = m_tmp.filePath("fail/rpms");
        const QString image = m_tmp.filePath("fail/media/vitrine-guest-tools-fc44.img");
        QSignalSpy built(&b, &GuestToolsBuilder::built);

        /* a medium and a Mesa of older sources */
        QVERIFY(write(image, "the last good medium\n"));
        QVERIFY(write(GuestToolsBuilder::manifestOf(image), R"({"mediumId": "good", "tools": "1"})"));
        QVERIFY(write(rpms + "/mesa/mesa-1.rpm", "good\n"));
        QVERIFY(write(rpms + "/mesa/.inputs", "older\n"));

        qputenv("FAKE_CONTAINER", "fail-mesa");
        const QString error = build(b);
        QCOMPARE(error, "Building mesa failed (status 1)");
        QCOMPARE(b.error(), error);
        QVERIFY(!b.wasStopped());
        QVERIFY(built.isEmpty());
        /* tools built and kept; Mesa as it was, nothing of the failed one */
        QVERIFY(QFileInfo::exists(rpms + "/tools/tools-1.0-1.fc44.noarch.rpm"));
        QCOMPARE(read(rpms + "/tools/.inputs").trimmed(),
                 GuestToolsBuilder::inputsHash(guest, "tools").toUtf8());
        QCOMPARE(read(rpms + "/mesa/mesa-1.rpm"), "good\n");
        QCOMPARE(read(rpms + "/mesa/.inputs"), "older\n");
        QVERIFY(!QFileInfo::exists(rpms + "/.mesa.new"));
        QVERIFY(read(rpms + "/mesa.log").contains("something broke in mesa"));
        /* the medium not made again */
        QCOMPARE(read(image), "the last good medium\n");
        QVERIFY(!QFileInfo::exists(guest + "/medium-args"));
        QCOMPARE(GuestToolsBuilder::state(guest, image), State::Outdated);
        /* the container's memory as the scripts' default */
        QCOMPARE(read(m_podman + "/memory").trimmed(), "10g");

        /* the medium's failure: the last good one kept too */
        qunsetenv("FAKE_CONTAINER");
        qputenv("FAKE_MEDIUM_FAIL", "1");
        QCOMPARE(build(b), "No room left");
        QCOMPARE(read(image), "the last good medium\n");
        QVERIFY(built.isEmpty());
    }

    /* Stop: the script's container goes, and its partial output; the last good build stays */
    void stopRemovesTheContainer()
    {
        const QString guest = guestDir("stop-guest", true);
        const QString rpms = m_tmp.filePath("stop/rpms");
        const QString hang = m_podman + "/hang.pid";
        GuestToolsBuilder b;
        setUp(b, guest, "stop");
        QSignalSpy finished(&b, &GuestToolsBuilder::finished);

        QVERIFY(write(rpms + "/tools/tools-0.rpm", "good\n"));
        QFile::remove(hang);
        QFile::remove(m_podman + "/calls");
        qputenv("FAKE_CONTAINER", "hang");
        b.start();
        QVERIFY(b.isRunning());
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(hang).size() > 0, 20000);
        const pid_t container = pid_t(read(hang).trimmed().toLongLong());
        QVERIFY(container > 0);
        QCOMPARE(::kill(container, 0), 0);
        QVERIFY(QFileInfo::exists(rpms + "/.tools.new"));

        b.cancel();
        QVERIFY(finished.wait(15000));
        QCOMPARE(finished[0][0].toString(), "Stopped");
        QVERIFY(b.wasStopped());
        QVERIFY(b.error().isEmpty());
        QVERIFY(!b.isRunning());
        /* the container, which ignored the SIGTERM, removed by its name */
        QTRY_VERIFY_WITH_TIMEOUT(::kill(container, 0) != 0 && errno == ESRCH, 3000);
        const QString tag = QString::fromLatin1(
            QCryptographicHash::hash(rpms.toUtf8(), QCryptographicHash::Sha256).toHex().left(8));
        QVERIFY2(read(m_podman + "/calls").contains("rm -f -t 0 vitrine-rpm-tools-fc44-" +
                                                     tag.toUtf8()),
                 read(m_podman + "/calls").constData());
        QVERIFY(!QFileInfo::exists(rpms + "/.tools.new"));
        QCOMPARE(read(rpms + "/tools/tools-0.rpm"), "good\n");
        QVERIFY(!QFileInfo::exists(guest + "/medium-args"));
    }

    /* vitrine killed while it builds: the script stops, and removes its container */
    void stopsWhenVitrineDies()
    {
        const QString guest = guestDir("dies-guest", true);
        const QString rpms = m_tmp.filePath("dies/rpms");
        const QString hang = m_podman + "/hang.pid";
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        QProcess vitrine;

        QFile::remove(hang);
        QFile::remove(m_podman + "/calls");
        env.insert("BUILDER_CHILD", guest);
        env.insert("BUILDER_RPMS", rpms);
        env.insert("FAKE_CONTAINER", "hang");
        vitrine.setProcessEnvironment(env);
        vitrine.start(QCoreApplication::applicationFilePath(), {});
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(hang).size() > 0, 20000);
        const pid_t container = pid_t(read(hang).trimmed().toLongLong());
        QCOMPARE(::kill(container, 0), 0);

        vitrine.kill();
        QVERIFY(vitrine.waitForFinished(5000));
        QTRY_VERIFY_WITH_TIMEOUT(::kill(container, 0) != 0 && errno == ESRCH, 10000);
        QVERIFY(read(m_podman + "/calls").contains("rm -f -t 0 vitrine-rpm-tools-fc44-"));
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(rpms + "/.tools.new"), 5000);
    }

    /* Stop ends what the script runs too, not the script alone */
    void stopsTheProcessGroup()
    {
        const QString guest = guestDir("group-guest");
        const QString pidFile = m_tmp.filePath("group-pid");
        QVERIFY(write(guest + "/build-rpms.sh",
                      QString("#!/bin/bash\nsh -c 'echo $$ > %1; exec sleep 300'\n")
                          .arg(pidFile).toUtf8(),
                      true));
        GuestToolsBuilder b;
        setUp(b, guest, "group");
        QSignalSpy finished(&b, &GuestToolsBuilder::finished);

        b.start();
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(pidFile).size() > 0, 10000);
        const pid_t sleeper = pid_t(read(pidFile).trimmed().toLongLong());
        QCOMPARE(::kill(sleeper, 0), 0);
        b.cancel();
        QVERIFY(finished.wait(10000));
        QCOMPARE(finished[0][0].toString(), "Stopped");
        QTRY_VERIFY_WITH_TIMEOUT(::kill(sleeper, 0) != 0 && errno == ESRCH, 10000);
    }

    /* One build at a time: in the app, by the scripts' lock, and not with QEMU's */
    void oneAtATime()
    {
        const QString guest = guestDir("one-guest");
        const QString pidFile = m_tmp.filePath("one-pid");
        QVERIFY(write(guest + "/build-rpms.sh",
                      QString("#!/bin/bash\necho \"$*\" >> \"$(dirname \"$0\")/rpms-args\"\n"
                              "sh -c 'echo $$ > %1; exec sleep 300'\n")
                          .arg(pidFile).toUtf8(),
                      true));
        GuestToolsBuilder *b = GuestToolsBuilder::instance();
        setUp(*b, guest, "one");
        QSignalSpy started(b, &GuestToolsBuilder::started);
        QSignalSpy finished(b, &GuestToolsBuilder::finished);

        b->start();
        b->start();
        QCOMPARE(started.size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(pidFile).size() > 0, 10000);
        QCOMPARE(read(guest + "/rpms-args"), "--verbose tools\n");

        /* QEMU's waits: both take many GiB */
        StackBuilder stack;
        QSignalSpy stackFinished(&stack, &StackBuilder::finished);
        stack.setHostDir(m_tmp.filePath("one-host"));
        QVERIFY(write(m_tmp.filePath("one-host/build.sh"), "#!/bin/bash\nexit 0\n", true));
        QVERIFY(write(m_tmp.filePath("one-host/versions.conf"), "QEMU_URL=a\n"));
        stack.start();
        QCOMPARE(stackFinished.size(), 1);
        QVERIFY(stackFinished[0][0].toString().contains("guest tools are being built"));
        QVERIFY(!stack.isRunning());

        b->cancel();
        QVERIFY(finished.wait(10000));
        QVERIFY(b->wasStopped());

        /* and the other way around */
        QVERIFY(write(m_tmp.filePath("one-host/build.sh"), "#!/bin/bash\nsleep 300\n", true));
        StackBuilder *qemu = StackBuilder::instance();
        qemu->setHostDir(m_tmp.filePath("one-host"));
        qemu->setStackDir(m_tmp.filePath("one-stack"));
        qemu->setWorkDir(m_tmp.filePath("one-work"));
        QSignalSpy qemuFinished(qemu, &StackBuilder::finished);
        qemu->start();
        QVERIFY(qemu->isRunning());
        finished.clear();
        b->start();
        QCOMPARE(finished.size(), 1);
        QVERIFY(finished[0][0].toString().contains("QEMU is being built"));
        QVERIFY(!b->isRunning());
        qemu->cancel();
        QVERIFY(qemuFinished.wait(15000));

        /* two scripts into the same folder: the second one refuses */
        const QString real = guestDir("lock-guest", true);
        const QString rpms = m_tmp.filePath("lock/rpms");
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("RPMS_DIR", rpms);
        env.insert("CACHE_DIR", m_tmp.filePath("lock/cache"));
        env.insert("FAKE_CONTAINER", "hang");
        QFile::remove(m_podman + "/hang.pid");
        QProcess first;
        first.setProcessEnvironment(env);
        first.setProcessChannelMode(QProcess::MergedChannels);
        first.setChildProcessModifier([]() { ::setpgid(0, 0); });
        first.start("bash", {real + "/build-rpms.sh", "tools"});
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(m_podman + "/hang.pid").size() > 0, 20000);
        int status = -1;
        const QString second = run("bash", {real + "/build-rpms.sh", "tools"}, &status, env);
        QCOMPARE(status, 1);
        QVERIFY2(second.contains("vitrine-build: error: another build of the guest tools is "
                                 "running into " + rpms),
                 qPrintable(second));
        ::kill(-pid_t(first.processId()), SIGTERM);
        QVERIFY(first.waitForFinished(15000));
        QCOMPARE(first.exitCode(), 143);
        QVERIFY(QString::fromUtf8(first.readAll()).contains("vitrine-build: error: stopped"));
    }

    /* Mesa and KWin wait for their memory, or are told to go on */
    void waitsForMemory()
    {
        const QString guest = guestDir("memory-guest");
        const QString meminfo = m_tmp.filePath("meminfo-short");
        GuestToolsBuilder b;
        setUp(b, guest, "memory");
        b.setMeminfo(meminfo);
        QSignalSpy waiting(&b, &GuestToolsBuilder::waitingChanged);
        QSignalSpy finished(&b, &GuestToolsBuilder::finished);
        QSignalSpy steps(&b, &GuestToolsBuilder::stepStarted);

        /* 4 GiB for each, and the host's 5% of its 20 GiB: 5 GiB free needed */
        qputenv("MEMORY", "4g");
        qputenv("GATE", "mesa:" + m_tmp.filePath("memory-gate").toUtf8());
        QVERIFY(write(meminfo, this->meminfo(20480, 3000)));
        b.start();
        /* tools first, which takes little */
        QTRY_VERIFY_WITH_TIMEOUT(b.isWaiting(), 10000);
        QCOMPARE(b.step(), 2);
        QCOMPARE(read(guest + "/rpms-args"), "--verbose tools\n");
        QCOMPARE(b.availableMiB(), 3000);
        QCOMPARE(b.neededMiB(), 4096 + 1024);
        QVERIFY(!waiting.isEmpty());
        QVERIFY(b.isRunning());
        QVERIFY(b.log().contains("Waiting for memory"));
        /* less and less free: told */
        waiting.clear();
        QVERIFY(write(meminfo, this->meminfo(20480, 2000)));
        QTRY_VERIFY_WITH_TIMEOUT(b.availableMiB() == 2000, 5000);
        QVERIFY(!waiting.isEmpty());
        /* free: on by itself; KWin waits again, and goes on when told */
        QVERIFY(write(meminfo, this->meminfo(20480, 6000)));
        QTRY_VERIFY_WITH_TIMEOUT(read(guest + "/rpms-args").contains("mesa"), 5000);
        QVERIFY(!b.isWaiting());
        QVERIFY(write(meminfo, this->meminfo(20480, 1000)));
        QVERIFY(write(m_tmp.filePath("memory-gate"), "go\n"));
        QTRY_VERIFY_WITH_TIMEOUT(b.isWaiting() && b.step() == 3, 10000);
        b.proceed();
        QVERIFY(!b.isWaiting());
        QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 10000);
        QCOMPARE(finished[0][0].toString(), "");
        QCOMPARE(read(guest + "/rpms-args"), "--verbose tools\n--verbose mesa\n--verbose kwin\n");

        /* stopped while it waits */
        QFile::remove(guest + "/rpms-args");
        QVERIFY(write(m_tmp.filePath("memory/rpms/mesa/.inputs"), "older\n"));
        finished.clear();
        b.start();
        QTRY_VERIFY_WITH_TIMEOUT(b.isWaiting(), 10000);
        b.cancel();
        QCOMPARE(finished.size(), 1);
        QCOMPARE(finished[0][0].toString(), "Stopped");
        QVERIFY(b.wasStopped());
        QVERIFY(!b.isWaiting());
        QVERIFY(!b.isRunning());
        QVERIFY(!QFileInfo::exists(guest + "/rpms-args"));
    }

    /* What is missing, said with Fedora's packages, before anything runs */
    void tellsWhatIsMissing()
    {
        const QString guest = guestDir("missing-guest");
        const QString bin = m_tmp.filePath("bash-only");
        const QString script = m_tmp.filePath("no-podman");
        QVERIFY(QDir().mkpath(bin));
        QVERIFY(QDir().mkpath(script));
        QVERIFY(QFile::link(QStandardPaths::findExecutable("bash"), bin + "/bash"));
        /* what build-rpms.sh needs to tell it, podman aside */
        for (const char *tool : {"bash", "dirname", "readlink", "flock"}) {
            const QString found =
                QStandardPaths::findExecutable(tool, m_path.split(':', Qt::SkipEmptyParts));
            QVERIFY2(!found.isEmpty(), tool);
            QVERIFY(QFile::link(found, script + '/' + tool));
        }
        GuestToolsBuilder b;
        setUp(b, guest, "missing");
        QSignalSpy started(&b, &GuestToolsBuilder::started);

        qputenv("PATH", bin.toUtf8());
        QCOMPARE(build(b), "Build dependencies are missing");
        QCOMPARE(b.missingCommands(), QStringList({"podman", "mkfs.fat", "mcopy", "rpm", "flock"}));
        QCOMPARE(b.missingInstall(), "sudo dnf install podman dosfstools mtools rpm util-linux-core");
        QCOMPARE(b.error(), "Build dependencies are missing");
        QVERIFY(started.isEmpty());
        QVERIFY(!QFileInfo::exists(guest + "/rpms-args"));

        /* the scripts say it too */
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("PATH", script);
        int status = -1;
        const QString out = run(script + "/bash",
                                {GUEST_SOURCE_DIR "/build-rpms.sh", "--print-deps"}, &status, env);
        QCOMPARE(status, 1);
        QVERIFY2(out.contains("vitrine-build: missing: podman\n"), qPrintable(out));
        QVERIFY(out.contains("vitrine-build: install: sudo dnf install podman\n"));

        /* no guest/ */
        qputenv("PATH", (m_bin + ':' + m_path).toUtf8());
        b.setGuestDir(m_tmp.filePath("nowhere"));
        QVERIFY(build(b).contains("no guest/ folder"));
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    /* findsTheScripts()'s copy of the app */
    if (qEnvironmentVariableIsSet("BUILDER_PRINT_GUEST")) {
        printf("%s\n", qPrintable(GuestToolsBuilder::guestDir()));
        return 0;
    }

    /* stopsWhenVitrineDies()'s vitrine: it builds until killed */
    if (const QString guest = qEnvironmentVariable("BUILDER_CHILD"); !guest.isEmpty()) {
        GuestToolsBuilder builder;
        builder.setRelease("44");
        builder.setGuestDir(guest);
        builder.setRpmsDir(qEnvironmentVariable("BUILDER_RPMS"));
        builder.setCacheDir(qEnvironmentVariable("BUILDER_RPMS") + "/../cache");
        builder.setMediumImage(qEnvironmentVariable("BUILDER_RPMS") + "/../medium.img");
        builder.start();
        return app.exec();
    }
    TestGuestToolsBuilder test;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&test, argc, argv);
}

#include "test_guesttoolsbuilder.moc"
