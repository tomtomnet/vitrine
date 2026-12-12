// SPDX-License-Identifier: GPL-2.0-or-later
#include "vmstore.h"

#include <QDir>
#include <QFile>
#include <QFileSystemWatcher>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>

#include <algorithm>

#include "core/paths.h"
#include "core/vmconfig.h"
#include "core/guesttools.h"
#include "core/settingsupdates.h"
#include "core/vmrunner.h"

static const char kArgsFile[] = "vm.args";
/* In a folder of newFolder() until its VM is made: one without vm.args was left so */
static const char kMaking[] = ".vitrine-making";

Vm::Vm(const QString &dir, QObject *parent)
    : QObject(parent), m_dir(QDir(dir).absolutePath())
{
    m_runner = new VmRunner(id(), m_dir, this);
    reload();
    /* its guest tools: their agent, which Shut Down goes through */
    GuestToolsMonitor::of(this);
}

QString Vm::id() const
{
    return QFileInfo(m_dir).fileName();
}

QString Vm::dir() const
{
    return m_dir;
}

QString Vm::argsPath() const
{
    return m_dir + '/' + kArgsFile;
}

QString Vm::name() const
{
    const QString name = VmConfig::name(m_args);
    return name.isEmpty() ? id() : name;
}

bool Vm::save(const ArgsFile &args, QString *error)
{
    QSaveFile f(argsPath());

    if (!f.open(QIODevice::WriteOnly) || f.write(args.toText().toUtf8()) < 0 ||
        !f.commit()) {
        if (error) {
            *error = f.errorString();
        }
        return false;
    }
    m_args = args;
    emit changed();
    return true;
}

bool Vm::saveText(const QString &text, QString *error)
{
    QSaveFile f(argsPath());

    if (!f.open(QIODevice::WriteOnly) || f.write(text.toUtf8()) < 0 || !f.commit()) {
        if (error) {
            *error = f.errorString();
        }
        return false;
    }
    m_args = ArgsFile::parse(text);
    emit changed();
    return true;
}

void Vm::reload()
{
    QFile f(argsPath());
    ArgsFile args;

    if (f.open(QIODevice::ReadOnly)) {
        args = ArgsFile::parse(QString::fromUtf8(f.readAll()));
    }
    if (args.toText() != m_args.toText()) {
        m_args = args;
        emit changed();
    }
}

/*
 * The Don't Ask Again of the 3D card's update, per VM, which the Display
 * page's options replaced with the prompt (2026-10-05): its keys go
 */
static void forgetCardUpdate()
{
    QSettings s(Paths::settingsPath(), QSettings::IniFormat);

    if (s.childGroups().contains("cardupdate")) {
        s.remove("cardupdate");
    }
}

VmStore::VmStore(const QString &dir, QObject *parent)
    : QObject(parent), m_dir(QDir(dir).absolutePath()),
      m_watcher(new QFileSystemWatcher(this))
{
    forgetCardUpdate();
    QDir().mkpath(m_dir);
    removeInterrupted();
    m_watcher->addPath(m_dir);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, &VmStore::reload);
    connect(m_watcher, &QFileSystemWatcher::fileChanged, this, [this](const QString &path) {
        for (Vm *vm : std::as_const(m_vms)) {
            if (vm->argsPath() == path) {
                vm->reload();
                /* saving replaces the file, which ends the watch */
                if (QFileInfo::exists(path)) {
                    m_watcher->addPath(path);
                }
            }
        }
    });
    reload();
}

QList<Vm *> VmStore::vms() const
{
    QList<Vm *> list = m_vms;

    std::sort(list.begin(), list.end(), [](const Vm *a, const Vm *b) {
        return QString::localeAwareCompare(a->name(), b->name()) < 0;
    });
    return list;
}

Vm *VmStore::find(const QString &id) const
{
    for (Vm *vm : m_vms) {
        if (vm->id() == id) {
            return vm;
        }
    }
    return nullptr;
}

Vm *VmStore::create(const QString &name, QString *error)
{
    const QString dir = newFolder(name, error);
    ArgsFile args;

    if (dir.isEmpty()) {
        return nullptr;
    }
    VmConfig::setName(args, name.trimmed());
    return createIn(dir, args, error);
}

QString VmStore::newFolder(const QString &name, QString *error)
{
    static const QRegularExpression unsafe("[^\\w.-]+",
                                           QRegularExpression::UseUnicodePropertiesOption);
    const QDir dir(m_dir);
    QString base = name.trimmed();
    QString id;

    base.replace(unsafe, "-");
    while (base.startsWith('-') || base.startsWith('.')) {
        base.remove(0, 1);
    }
    while (base.endsWith('-')) {
        base.chop(1);
    }
    if (base.isEmpty()) {
        base = "vm";
    }
    id = base;
    /* nor the name of a VM still running from a folder used before */
    for (int n = 2; dir.exists(id) || find(id); n++) {
        id = QString("%1-%2").arg(base).arg(n);
    }
    if (!dir.mkpath(id)) {
        if (error) {
            *error = tr("Cannot create %1").arg(dir.filePath(id));
        }
        return {};
    }
    /* what it is, for the store that finds it later without its VM */
    QFile marker(dir.filePath(id) + '/' + kMaking);
    if (!marker.open(QIODevice::WriteOnly) ||
        marker.write("vitrine is making a VM in this folder: without a vm.args once vitrine "
                     "ended, it was interrupted, and goes to the trash at its next start.\n") < 0) {
        if (error) {
            *error = marker.errorString();
        }
        QDir(dir.filePath(id)).removeRecursively();
        return {};
    }
    m_making.insert(dir.filePath(id));
    return dir.filePath(id);
}

Vm *VmStore::createIn(const QString &dir, const ArgsFile &args, QString *error)
{
    Vm *vm = new Vm(dir, this);

    if (!vm->save(args, error)) {
        delete vm;
        dropFolder(dir);
        return nullptr;
    }
    m_making.remove(dir);
    QFile::remove(dir + '/' + kMaking);
    adopt(vm);
    return vm;
}

void VmStore::dropFolder(const QString &dir)
{
    m_making.remove(dir);
    QDir(dir).removeRecursively();
}

void VmStore::removeInterrupted()
{
    const QDir dir(m_dir);

    for (const QString &id : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QString path = dir.filePath(id);
        /* this app's own, being made: not interrupted */
        if (m_making.contains(path) || !QFileInfo::exists(path + '/' + kMaking) ||
            QFileInfo::exists(path + '/' + kArgsFile)) {
            continue;
        }
        /* copies of another VM's disks, or nothing: the trash, should one be wanted */
        if (!QFile::moveToTrash(path)) {
            qWarning("vitrine: cannot move %s, a VM folder never finished, to the trash",
                     qPrintable(path));
        }
    }
}

void VmStore::adopt(Vm *vm)
{
    m_vms << vm;
    m_watcher->addPath(vm->argsPath());
    /* a VM of another folder, left running when the folder changed: it
       leaves the list once it stops */
    connect(vm->runner(), &VmRunner::stateChanged, this, [this, vm]() {
        if (!vm->runner()->isActive() &&
            QFileInfo(QDir(vm->dir()).absolutePath()).absolutePath() != m_dir) {
            QMetaObject::invokeMethod(this, [this]() { sync(); }, Qt::QueuedConnection);
        }
    });
    emit added(vm);
}

bool VmStore::remove(Vm *vm, QString *error)
{
    if (vm->runner()->isActive()) {
        if (error) {
            *error = tr("%1 is running").arg(vm->name());
        }
        return false;
    }
    /* its disks being copied for a clone, say */
    if (!vm->runner()->busy().isEmpty()) {
        if (error) {
            *error = vm->runner()->busy();
        }
        return false;
    }
    if (!QFile::moveToTrash(vm->dir())) {
        if (error) {
            *error = tr("Cannot move %1 to the trash").arg(vm->dir());
        }
        return false;
    }
    m_watcher->removePath(vm->argsPath());
    m_vms.removeOne(vm);
    /* what the user said of its settings' updates, and their records */
    SettingsUpdates::forget(vm->id());
    emit removed(vm->id());
    vm->deleteLater();
    return true;
}

void VmStore::reload()
{
    sync();
}

void VmStore::setDir(const QString &dir)
{
    const QString path = QDir(dir).absolutePath();

    if (path == m_dir) {
        return;
    }
    m_watcher->removePath(m_dir);
    m_dir = path;
    QDir().mkpath(m_dir);
    removeInterrupted();
    m_watcher->addPath(m_dir);
    sync();
    emit dirChanged(m_dir);
}

void VmStore::sync()
{
    const QDir dir(m_dir);
    QStringList present;

    for (const QString &id : dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (QFileInfo::exists(dir.filePath(id) + '/' + kArgsFile)) {
            present << QDir(dir.filePath(id)).absolutePath();
        }
    }
    /* by folder, not by name: another folder may hold a VM of the same name */
    for (Vm *vm : QList<Vm *>(m_vms)) {
        if (!present.contains(QDir(vm->dir()).absolutePath()) && !vm->runner()->isActive()) {
            m_vms.removeOne(vm);
            m_watcher->removePath(vm->argsPath());
            emit removed(vm->id());
            vm->deleteLater();
        }
    }
    for (const QString &path : std::as_const(present)) {
        const QString id = QFileInfo(path).fileName();
        /* one VM per name at a time: one of the old folder still running
           keeps it until it stops (VMs are known by name everywhere) */
        if (find(id)) {
            continue;
        }
        adopt(new Vm(path, this));
    }
}

bool createDiskImage(const QString &path, qint64 bytes, QString *error)
{
    const QString qemuImg = Paths::qemuImg();
    QProcess p;

    if (qemuImg.isEmpty()) {
        if (error) {
            *error = QObject::tr("qemu-img not found");
        }
        return false;
    }
    p.setProcessChannelMode(QProcess::MergedChannels);
    /* without copy-on-write on btrfs (nothing elsewhere): O_DIRECT stays direct, VmRunner::withDirectDisks() */
    p.start(qemuImg, {"create", "-q", "-f", "qcow2", "-o", "nocow=on", path, QString::number(bytes)});
    if (!p.waitForFinished(60000) || p.exitStatus() != QProcess::NormalExit ||
        p.exitCode() != 0) {
        if (error) {
            const QString output = QString::fromLocal8Bit(p.readAll()).trimmed();
            *error = output.isEmpty() ? p.errorString() : output;
        }
        return false;
    }
    return true;
}
