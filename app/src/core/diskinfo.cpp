// SPDX-License-Identifier: GPL-2.0-or-later
#include "diskinfo.h"

#include <QFile>
#include <QFileInfo>
#include <QtEndian>

#include <fcntl.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace DiskInfo {

Usage usage(const QString &path)
{
    struct stat st;
    Usage u;
    QFile f(path);

    if (path.isEmpty() || ::stat(QFile::encodeName(path).constData(), &st) != 0) {
        return u;
    }
    /* a device, not a file */
    if (!S_ISREG(st.st_mode)) {
        return u;
    }
    /* the blocks it has: holes take none */
    u.used = qint64(st.st_blocks) * 512;

    /* qcow2: "QFI\xfb", its version, then at 24 the size of the disk, big-endian */
    QByteArray header;
    if (f.open(QIODevice::ReadOnly)) {
        header = f.read(32);
    }
    if (header.size() >= 32 && header.startsWith("QFI\xfb")) {
        u.format = "qcow2";
        u.capacity = qint64(qFromBigEndian<quint64>(header.constData() + 24));
        return u;
    }
    /* anything else counts as raw only by its name: VDI, VMDK... have headers of their own */
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == "img" || suffix == "raw" || suffix == "iso" || suffix.isEmpty()) {
        u.format = "raw";
        u.capacity = st.st_size;
    }
    return u;
}

/* the inode flags of the open file @fd (FS_IOC_GETFLAGS takes an int, whatever its declaration says) */
static bool inodeFlags(int fd, int *flags)
{
    *flags = 0;
    return ::ioctl(fd, FS_IOC_GETFLAGS, flags) == 0;
}

DirectIo directIo(const QString &path)
{
    const int fd = path.isEmpty() ? -1
                                  : ::open(QFile::encodeName(path).constData(),
                                           O_RDONLY | O_DIRECT | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    struct statfs fs;
    int flags;
    DirectIo d = DirectIo::Direct;

    if (fd < 0) {
        return DirectIo::Refused;
    }
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        d = DirectIo::Refused;
    } else if (::fstatfs(fd, &fs) == 0 && fs.f_type == BTRFS_SUPER_MAGIC &&
               (!inodeFlags(fd, &flags) || !(flags & FS_NOCOW_FL))) {
        d = DirectIo::Buffered;
    }
    ::close(fd);
    return d;
}

bool noCow(const QString &path)
{
    /* O_NONBLOCK: a FIFO's open would wait for a writer */
    const int fd = path.isEmpty() ? -1
                                  : ::open(QFile::encodeName(path).constData(),
                                           O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    int flags;
    bool no = false;

    if (fd >= 0) {
        no = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && inodeFlags(fd, &flags) &&
             (flags & FS_NOCOW_FL);
        ::close(fd);
    }
    return no;
}

bool createLike(const QString &path, const QString &from)
{
    struct stat st;
    int flags;

    if (QFileInfo::exists(path)) {
        return true;
    }
    if (::stat(QFile::encodeName(from).constData(), &st) != 0) {
        return false;
    }
    /* a FIFO or a device: cp makes what it makes of it */
    if (!S_ISREG(st.st_mode)) {
        return true;
    }
    const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                          st.st_mode & 07777);
    if (fd < 0) {
        return false;
    }
    if (noCow(from) && inodeFlags(fd, &flags)) {
        flags |= FS_NOCOW_FL;
        ::ioctl(fd, FS_IOC_SETFLAGS, &flags);
    }
    ::close(fd);
    return true;
}

}
