// SPDX-License-Identifier: GPL-2.0-or-later
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <QDir>
#include <QFileInfo>
#include <QtEndian>

#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "core/diskinfo.h"

class TestDiskInfo : public QObject
{
    Q_OBJECT

private slots:
    void qcow2()
    {
        QTemporaryDir tmp;
        QFile f(tmp.filePath("disk.qcow2"));
        QByteArray header(512, '\0');

        /* the header of a 64 GiB qcow2 v3, nothing else written */
        header.replace(0, 4, "QFI\xfb");
        qToBigEndian<quint32>(3, header.data() + 4);
        qToBigEndian<quint64>(64ULL << 30, header.data() + 24);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(header);
        f.close();

        const DiskInfo::Usage u = DiskInfo::usage(f.fileName());
        QCOMPARE(u.format, "qcow2");
        QCOMPARE(u.capacity, 64LL << 30);
        QVERIFY(u.used > 0 && u.used < (1 << 20));
    }

    void sparseRaw()
    {
        QTemporaryDir tmp;
        QFile f(tmp.filePath("disk.img"));

        QVERIFY(f.open(QIODevice::WriteOnly));
        QVERIFY(f.resize(100 << 20));       // a hole
        f.seek(50 << 20);
        f.write(QByteArray(1 << 20, 'x'));  // and 1 MiB written in it
        f.close();

        const DiskInfo::Usage u = DiskInfo::usage(f.fileName());
        QCOMPARE(u.format, "raw");
        QCOMPARE(u.capacity, 100LL << 20);
        QVERIFY2(u.used >= (1 << 20) && u.used < (4 << 20), qPrintable(QString::number(u.used)));
    }

    void unknownFormat()
    {
        QTemporaryDir tmp;
        QFile f(tmp.filePath("disk.vdi"));

        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(4096, 'v'));
        f.close();

        const DiskInfo::Usage u = DiskInfo::usage(f.fileName());
        QVERIFY(u.format.isEmpty());
        QCOMPARE(u.capacity, -1);
        QVERIFY(u.used >= 4096);
    }

    void missing()
    {
        const DiskInfo::Usage u = DiskInfo::usage("/nonexistent/disk.qcow2");
        QCOMPARE(u.used, -1);
        QCOMPARE(u.capacity, -1);
    }

    /* No O_DIRECT for what is no file, and no wait at a FIFO's open */
    void directIoRefused()
    {
        QTemporaryDir tmp;
        const QString fifo = tmp.filePath("disk.img");

        QCOMPARE(DiskInfo::directIo({}), DiskInfo::DirectIo::Refused);
        QCOMPARE(DiskInfo::directIo("/nonexistent/disk.qcow2"), DiskInfo::DirectIo::Refused);
        QCOMPARE(DiskInfo::directIo(tmp.path()), DiskInfo::DirectIo::Refused);
        QVERIFY(::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
        QCOMPARE(DiskInfo::directIo(fifo), DiskInfo::DirectIo::Refused);
        QVERIFY(!DiskInfo::noCow(fifo));
        /* nothing made for a copy of it: cp's own */
        QVERIFY(DiskInfo::createLike(tmp.filePath("copy.img"), fifo));
        QVERIFY(!QFileInfo::exists(tmp.filePath("copy.img")));
    }

    /*
     * On btrfs (the test's home, in the build tree, where it is): a file with
     * copy-on-write takes O_DIRECT's writes through the page cache, one
     * without past it; createLike() makes an empty file for a copy, without
     * copy-on-write for a source without and with the source's permissions,
     * and leaves a file there already as it is
     */
    void btrfsCopyOnWrite()
    {
        QTemporaryDir tmp(QDir::homePath() + "/diskinfo-XXXXXX");
        struct statfs fs;
        QVERIFY(tmp.isValid());
        if (::statfs(QFile::encodeName(tmp.path()).constData(), &fs) != 0 ||
            fs.f_type != BTRFS_SUPER_MAGIC) {
            QSKIP("the test's home is not on btrfs");
        }
        const QString cow = tmp.filePath("cow.qcow2");
        const QString nocow = tmp.filePath("nocow.qcow2");
        QFile c(cow);
        QVERIFY(c.open(QIODevice::WriteOnly));
        c.write(QByteArray(4096, 'c'));
        c.close();
        /* the flag set on the empty file, as qemu-img's nocow=on does */
        const int fd = ::open(QFile::encodeName(nocow).constData(), O_WRONLY | O_CREAT | O_EXCL, 0640);
        QVERIFY(fd >= 0);
        int flags = 0;
        QVERIFY(::ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0);
        flags |= FS_NOCOW_FL;
        QVERIFY(::ioctl(fd, FS_IOC_SETFLAGS, &flags) == 0);
        QCOMPARE(::write(fd, QByteArray(4096, 'n').constData(), 4096), ssize_t(4096));
        ::close(fd);

        QCOMPARE(DiskInfo::directIo(cow), DiskInfo::DirectIo::Buffered);
        QCOMPARE(DiskInfo::directIo(nocow), DiskInfo::DirectIo::Direct);
        QVERIFY(!DiskInfo::noCow(cow));
        QVERIFY(DiskInfo::noCow(nocow));

        const QString copy = tmp.filePath("copy.qcow2");
        QVERIFY(DiskInfo::createLike(copy, nocow));
        QCOMPARE(QFileInfo(copy).size(), 0);
        QVERIFY(DiskInfo::noCow(copy));
        QCOMPARE(QFileInfo(copy).permissions(), QFileInfo(nocow).permissions());
        QVERIFY(DiskInfo::createLike(tmp.filePath("copy2.qcow2"), cow));
        QVERIFY(!DiskInfo::noCow(tmp.filePath("copy2.qcow2")));
        /* there already: as it is */
        QFile again(copy);
        QVERIFY(again.open(QIODevice::WriteOnly));
        again.write("x");
        again.close();
        QVERIFY(DiskInfo::createLike(copy, cow));
        QCOMPARE(QFileInfo(copy).size(), 1);
        QVERIFY(DiskInfo::noCow(copy));
    }
};

QTEST_GUILESS_MAIN(TestDiskInfo)
#include "test_diskinfo.moc"
