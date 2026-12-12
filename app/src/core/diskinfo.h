// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QString>

/*
 * What a disk image takes on this computer, and how big the guest sees
 * it: a qcow2 or a sparse raw file only takes the blocks written to.
 */
namespace DiskInfo {

struct Usage {
    qint64 used = -1;       // bytes of the file system the file takes
    qint64 capacity = -1;   // the size of the disk in the guest; -1 when unknown
    QString format;         // qcow2 or raw, from its first bytes; empty when unknown
};

/* Quick: a stat and the header, no qemu-img.  -1 for a file that is not there,
   or a device */
Usage usage(const QString &path);

/*
 * How the kernel writes the file opened with O_DIRECT, as QEMU's cache=none
 * opens a disk: Direct, past the page cache; Buffered on btrfs for a file
 * with copy-on-write (and so checksums), whose O_DIRECT writes btrfs makes
 * buffered ones since Linux 6.14; Refused where the file system takes no
 * O_DIRECT, or for a path that is no file there (a device, a FIFO, nothing)
 */
enum class DirectIo { Direct, Buffered, Refused };
DirectIo directIo(const QString &path);

/* Whether the file is without copy-on-write (btrfs's NOCOW, chattr +C) */
bool noCow(const QString &path);

/*
 * @path created empty, with @from's permissions, and without copy-on-write
 * if @from is without, for a copy of @from to fill (btrfs takes the flag on
 * an empty file only, and clones only between files that agree on it).
 * Nothing for a @path there already; false where it could not be created
 */
bool createLike(const QString &path, const QString &from);

}
