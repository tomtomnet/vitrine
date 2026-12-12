// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QList>
#include <QObject>
#include <QSet>

#include "core/argsfile.h"

class QFileSystemWatcher;
class VmRunner;

/*
 * A VM is a folder holding vm.args, its QEMU command line one option per
 * line, and whatever the VM owns: disks, the UEFI variable store, logs.
 */
class Vm : public QObject
{
    Q_OBJECT

public:
    explicit Vm(const QString &dir, QObject *parent = nullptr);

    /* The folder name */
    QString id() const;
    QString dir() const;
    /* <dir>/vm.args */
    QString argsPath() const;
    /* -name, else the id */
    QString name() const;
    const ArgsFile &args() const { return m_args; }
    /* Writes vm.args atomically */
    bool save(const ArgsFile &args, QString *error = nullptr);
    /*
     * Writes @text as vm.args atomically, byte for byte: save() writes every
     * line as ArgsFile writes it, this keeps those a caller left untouched
     */
    bool saveText(const QString &text, QString *error = nullptr);
    VmRunner *runner() const { return m_runner; }

signals:
    /* vm.args saved, or edited outside the manager */
    void changed();

private:
    friend class VmStore;
    void reload();

    QString m_dir;
    ArgsFile m_args;
    VmRunner *m_runner;
};

class VmStore : public QObject
{
    Q_OBJECT

public:
    /* @dir is Paths::vmsDir() but for tests */
    explicit VmStore(const QString &dir, QObject *parent = nullptr);

    QString dir() const { return m_dir; }
    /* By name */
    QList<Vm *> vms() const;
    Vm *find(const QString &id) const;
    /* A new folder named after @name, holding a vm.args with just -name */
    Vm *create(const QString &name, QString *error = nullptr);
    /*
     * A new, empty folder named after @name, for a VM made there in steps
     * (a clone, its disks copied first): not a VM of the list until
     * createIn() gives it its vm.args, or dropFolder() gives it up; empty
     * on failure.  A store loading the folder later (the app killed
     * meanwhile) moves it to the trash: nothing to start, and no GiB lost.
     */
    QString newFolder(const QString &name, QString *error = nullptr);
    /* The VM of @args in @dir, a folder of newFolder(): in the list.  On
       failure, the folder goes. */
    Vm *createIn(const QString &dir, const ArgsFile &args, QString *error = nullptr);
    /* A folder of newFolder() given up, and removed */
    void dropFolder(const QString &dir);
    /* Moves the folder of @vm, disks included, to the trash; not while it
       runs or is busy (VmRunner::busy()) */
    bool remove(Vm *vm, QString *error = nullptr);
    /* Picks up folders added or removed outside the manager */
    void reload();
    /*
     * The VMs of another folder, as found there: those of the old folder
     * leave the list, but the running ones, which leave it once they stop.
     * Nothing is moved, deleted or forgotten: going back to the old folder
     * finds them as they were.
     */
    void setDir(const QString &dir);

signals:
    void added(Vm *vm);
    /* The Vm object is deleted later */
    void removed(const QString &id);
    void dirChanged(const QString &dir);

private:
    /* The VMs of the folder as found there; the running ones stay */
    void sync();
    /* The folders of newFolder() left by an app that ended before their VM was made */
    void removeInterrupted();
    /* In the list, its vm.args watched */
    void adopt(Vm *vm);
    QString m_dir;
    QList<Vm *> m_vms;
    QFileSystemWatcher *m_watcher;
    /* The folders of newFolder() whose VM is being made */
    QSet<QString> m_making;
};

/* qemu-img create -f qcow2 @path @bytes, without copy-on-write on btrfs (nocow=on) */
bool createDiskImage(const QString &path, qint64 bytes, QString *error = nullptr);
