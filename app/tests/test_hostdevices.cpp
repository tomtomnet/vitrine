// SPDX-License-Identifier: GPL-2.0-or-later
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include "core/hostdevices.h"
#include "fakeusbnames.h"

#include <fcntl.h>
#include <memory>
#include <utility>

#include <sys/stat.h>
#include <unistd.h>

class TestHostDevices : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir tmp;
    QString sys;

    void write(const QString &path, const QByteArray &data)
    {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(data);
    }

    void link(const QString &target, const QString &path)
    {
        QDir().mkpath(target);
        QFile::remove(path);
        QVERIFY(QFile::link(target, path));
    }

    /* A PCI device the way sysfs shows it, in IOMMU group @group */
    void pci(const QString &address, const QByteArray &vendor, const QByteArray &device,
             const QByteArray &cls, const QString &driver, int group)
    {
        const QString dir = sys + "/devices/pci0000:00/" + address;
        write(dir + "/vendor", vendor + "\n");
        write(dir + "/device", device + "\n");
        write(dir + "/class", cls + "\n");
        if (!driver.isEmpty()) {
            link(sys + "/bus/pci/drivers/" + driver, dir + "/driver");
        }
        if (group >= 0) {
            const QString groupDir = sys + "/kernel/iommu_groups/" + QString::number(group);
            link(groupDir, dir + "/iommu_group");
            QDir().mkpath(groupDir + "/devices");
            link(dir, groupDir + "/devices/" + address);
        }
        QDir().mkpath(sys + "/bus/pci/devices");
        link(dir, sys + "/bus/pci/devices/" + address);
    }

    /* An interface of a USB device: @name is DEVICE:CONFIGURATION.INTERFACE */
    void usbInterface(const QString &name, const QByteArray &cls)
    {
        const QString dir = sys + "/devices/usb/" + name;
        write(dir + "/bInterfaceClass", cls + "\n");
        QDir().mkpath(sys + "/bus/usb/devices");
        link(dir, sys + "/bus/usb/devices/" + name);
    }

    void usb(const QString &name, const QByteArray &bus, const QByteArray &dev,
             const QByteArray &vendor, const QByteArray &product, const QByteArray &cls,
             const QByteArray &manufacturer = {}, const QByteArray &productName = {})
    {
        const QString dir = sys + "/devices/usb/" + name;
        write(dir + "/busnum", bus + "\n");
        write(dir + "/devnum", dev + "\n");
        write(dir + "/idVendor", vendor + "\n");
        write(dir + "/idProduct", product + "\n");
        write(dir + "/bDeviceClass", cls + "\n");
        writeUsbNames(sys, bus.toInt(), dev.toInt(), manufacturer, productName);
        QDir().mkpath(sys + "/bus/usb/devices");
        link(dir, sys + "/bus/usb/devices/" + name);
    }

    PciDevice find(const QString &address)
    {
        for (const PciDevice &d : HostDevices::pciDevices(sys)) {
            if (d.address == address) {
                return d;
            }
        }
        return {};
    }

private slots:
    void initTestCase()
    {
        sys = tmp.filePath("sys");
        /* a GPU and its audio function, behind a root port, in group 14 */
        pci("0000:00:01.0", "0x8086", "0x1901", "0x060400", "pcieport", 14);
        pci("0000:03:00.0", "0x10de", "0x2684", "0x030000", "vfio-pci", 14);
        pci("0000:03:00.1", "0x10de", "0x22ba", "0x040300", "snd_hda_intel", 14);
        pci("0000:00:02.0", "0x8086", "0x3e92", "0x030000", "i915", 2);
        write(tmp.filePath("dev/vfio/14"), "");

        usb("usb1", "1", "1", "1d6b", "0002", "09", "Linux xhci-hcd", "xHCI Host Controller");
        usb("1-1", "1", "2", "046d", "c52b", "00", "Logitech", "USB Receiver");
        usb("1-2", "1", "3", "046d", "c52b", "00");
        /* the receiver's keyboard and mouse, and a vendor's own interface */
        usbInterface("1-1:1.0", "03");
        usbInterface("1-1:1.1", "03");
        usbInterface("1-1:1.2", "ff");
        /* the keyboard on its driver, the mouse on none, the vendor's claimed by a program */
        link(sys + "/bus/usb/drivers/usbhid", sys + "/devices/usb/1-1:1.0/driver");
        link(sys + "/bus/usb/drivers/usbfs", sys + "/devices/usb/1-1:1.2/driver");
    }

    void pciDevices()
    {
        const QList<PciDevice> list = HostDevices::pciDevices(sys);
        QCOMPARE(list.size(), 4);
        QCOMPARE(list[0].address, "0000:00:01.0");

        const PciDevice gpu = find("0000:03:00.0");
        QCOMPARE(gpu.vendorId, 0x10de);
        QCOMPARE(gpu.deviceId, 0x2684);
        QCOMPARE(gpu.classCode, 0x030000u);
        QCOMPARE(gpu.driver, "vfio-pci");
        QCOMPARE(gpu.iommuGroup, 14);
        QCOMPARE(gpu.groupPeers, QStringList({"0000:00:01.0", "0000:03:00.1"}));
        QVERIFY(HostDevices::iommuEnabled(sys));
        QVERIFY(!HostDevices::iommuEnabled(tmp.filePath("nothing")));

        if (QFileInfo::exists("/usr/share/hwdata/pci.ids")) {
            QCOMPARE(gpu.vendorName, "NVIDIA Corporation");
            QCOMPARE(gpu.className, "VGA compatible controller");
            QVERIFY(gpu.displayName().startsWith("03:00.0 NVIDIA Corporation "));
        }
    }

    void problems()
    {
        PciDevice gpu = find("0000:03:00.0");
        QStringList problems = HostDevices::pciProblems(gpu, 0, sys);

        /* the audio function is still with the host; the bridge is fine */
        QCOMPARE(problems.size(), HostDevices::memlockLimit() >= 0 ? 2 : 1);
        QVERIFY(problems[0].contains("snd_hda_intel"));
        QVERIFY(problems[0].contains("03:00.1"));

        link(sys + "/bus/pci/drivers/vfio-pci", sys + "/devices/pci0000:00/0000:03:00.1/driver");
        problems = HostDevices::pciProblems(gpu, 0, sys);
        QCOMPARE(problems.size(), HostDevices::memlockLimit() >= 0 ? 1 : 0);

        const PciDevice audio = find("0000:03:00.1");
        QCOMPARE(audio.driver, "vfio-pci");

        /* the group device of the user */
        QFile::setPermissions(tmp.filePath("dev/vfio/14"), QFileDevice::Permissions());
        problems = HostDevices::pciProblems(gpu, 0, sys);
        QVERIFY(problems.first().contains(tmp.filePath("dev/vfio/14")));
        QFile::setPermissions(tmp.filePath("dev/vfio/14"),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        const PciDevice igpu = find("0000:00:02.0");
        problems = HostDevices::pciProblems(igpu, 0, sys);
        QVERIFY(problems.first().contains("i915"));

        PciDevice noIommu = igpu;
        noIommu.iommuGroup = -1;
        problems = HostDevices::pciProblems(noIommu, 0, sys);
        QCOMPARE(problems.size(), 1);
        QVERIFY(problems[0].contains("IOMMU"));
    }

    void memlock()
    {
        const qint64 limit = HostDevices::memlockLimit();
        if (limit < 0) {
            QSKIP("unlimited locked memory");
        }
        link(sys + "/bus/pci/drivers/vfio-pci", sys + "/devices/pci0000:00/0000:03:00.1/driver");
        const QStringList problems =
            HostDevices::pciProblems(find("0000:03:00.0"), 16384, sys);
        QCOMPARE(problems.size(), 1);
        QVERIFY(problems[0].contains("17.0 GiB"));
    }

    void cpuFlags()
    {
        const QString info = tmp.filePath("cpuinfo");
        QFile f(info);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("processor\t: 0\nmodel name\t: AMD Ryzen 9 9950X 16-Core Processor\n"
                "flags\t\t: fpu vme de pse topoext perfctr_core\n");
        f.close();
        QVERIFY(HostDevices::cpuHasFlag("topoext", info));
        QVERIFY(!HostDevices::cpuHasFlag("topo", info));
        QVERIFY(!HostDevices::cpuHasFlag("topoext", tmp.filePath("none")));
    }

    void usbWithoutAccess()
    {
        if (getuid() == 0) {
            QSKIP("root can open anything");
        }
        const QString dev = tmp.filePath("dev");
        QDir().mkpath(dev + "/bus/usb/001");
        for (const char *node : {"002", "003"}) {
            QFile f(dev + "/bus/usb/001/" + node);
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        /* 1-2, 046d:c52b too, on 001/003: this user cannot open it */
        QFile::setPermissions(dev + "/bus/usb/001/003", QFileDevice::Permissions());

        const QList<UsbDevice> list =
            HostDevices::usbWithoutAccess({{0x046d, 0xc52b}}, sys, dev);
        QCOMPARE(list.size(), 1);
        QCOMPARE(list[0].devNode(), "/dev/bus/usb/001/003");
        QVERIFY(HostDevices::usbWithoutAccess({{0x1234, 0x5678}}, sys, dev).isEmpty());
    }

    void usbDevices()
    {
        const QList<UsbDevice> list = HostDevices::usbDevices(sys);

        QCOMPARE(list.size(), 3);
        QCOMPARE(list[0].port, "usb1");
        QVERIFY(list[0].isHub);
        QCOMPARE(list[1].port, "1-1");
        QVERIFY(!list[1].isHub);
        QCOMPARE(list[1].vendorId, 0x046d);
        QCOMPARE(list[1].productId, 0xc52b);
        QCOMPARE(list[1].devNode(), "/dev/bus/usb/001/002");
        QCOMPARE(list[1].displayName(), "Logitech USB Receiver (046d:c52b)");
        QCOMPARE(list[1].interfaceClasses, QList<quint8>({0x03, 0x03, 0xff}));
        QCOMPARE(list[1].interfaceDrivers, QStringList({"usbhid", "", "usbfs"}));
        QVERIFY(list[1].isInput());
        QVERIFY(!list[1].isWireless());
        QCOMPARE(list[2].port, "1-2");
        QVERIFY(list[2].interfaceClasses.isEmpty());
        QVERIFY(!list[2].isInput());
        if (QFileInfo::exists("/usr/share/hwdata/usb.ids")) {
            QCOMPARE(list[2].manufacturer, "Logitech, Inc.");
            QCOMPARE(list[2].product, "Unifying Receiver");
        }
    }

    /* What checking a device for a VM checks too: its IOMMU group, and a graphics card's sound */
    void pciCheckedWith()
    {
        const auto dev = [](const char *address, quint32 cls, int group) {
            PciDevice d;
            d.address = address;
            d.classCode = cls;
            d.iommuGroup = group;
            return d;
        };
        /* an AMD Ryzen's own devices: one slot, an IOMMU group each */
        const QList<PciDevice> ryzen = {dev("0000:75:00.0", 0x030000, 26),
                                        dev("0000:75:00.1", 0x040300, 27),
                                        dev("0000:75:00.2", 0x108000, 28),
                                        dev("0000:75:00.3", 0x0c0330, 29),
                                        dev("0000:75:00.4", 0x0c0330, 30)};
        QCOMPARE(HostDevices::pciCheckedWith(ryzen, "0000:75:00.4"), QStringList());
        QCOMPARE(HostDevices::pciCheckedWith(ryzen, "0000:75:00.2"), QStringList());
        /* its graphics, with their sound; their sound alone */
        QCOMPARE(HostDevices::pciCheckedWith(ryzen, "0000:75:00.0"), QStringList({"0000:75:00.1"}));
        QCOMPARE(HostDevices::pciCheckedWith(ryzen, "0000:75:00.1"), QStringList());
        /* a graphics card and its sound in the group of the bridge they are behind */
        const QList<PciDevice> card = {dev("0000:00:01.0", 0x060400, 14), dev("0000:03:00.0", 0x030000, 14),
                                       dev("0000:03:00.1", 0x040300, 14), dev("0000:00:02.0", 0x030000, 2)};
        QCOMPARE(HostDevices::pciCheckedWith(card, "0000:03:00.1"),
                 QStringList({"0000:00:01.0", "0000:03:00.0"}));
        QCOMPARE(HostDevices::pciCheckedWith(card, "0000:00:02.0"), QStringList());
        /* without IOMMU groups, the card's sound still */
        QCOMPARE(HostDevices::pciCheckedWith({dev("0000:04:00.0", 0x030000, -1),
                                              dev("0000:04:00.1", 0x040300, -1),
                                              dev("0000:05:00.0", 0x020000, -1)},
                                             "0000:04:00.0"),
                 QStringList({"0000:04:00.1"}));
        QCOMPARE(HostDevices::pciCheckedWith(card, "0000:09:00.0"), QStringList());
    }

    /* udev's encoding, and the ID it writes for a device without strings */
    void usbNames()
    {
        QTemporaryDir root;
        const QString saved = std::exchange(sys, root.path());

        usb("1-1", "2", "5", "1234", "5678", "00", "Caf\xc3\xa9 Labs", "Back\\slash Mouse");
        usb("1-2", "2", "6", "046d", "c52b", "00");
        write(sys + QString("/run/udev/data/c189:%1").arg(128 + 5),
              "E:ID_VENDOR_ENC=046d\nE:ID_MODEL_ENC=c52b\nE:ID_VENDOR=ignored\n");
        const QList<UsbDevice> list = HostDevices::usbDevices(sys);
        sys = saved;

        QCOMPARE(list.size(), 2);
        QCOMPARE(list[0].manufacturer, QString::fromUtf8("Caf\xc3\xa9 Labs"));
        QCOMPARE(list[0].product, "Back\\slash Mouse");
        QVERIFY(list[1].manufacturer != "046d");
        QVERIFY(list[1].product != "c52b");
    }

    /*
     * The kernel holds a USB device's lock through a reset, and what reads
     * its strings or its configuration in sysfs waits for it: FIFOs here, that
     * nothing writes.  The UI thread lists the devices, and must not wait.
     */
    void usbListWaitsForNoDevice()
    {
        QTemporaryDir root;
        const QString saved = std::exchange(sys, root.path());
        QStringList fifos;

        usb("1-1", "1", "2", "1234", "5678", "00", "Maker", "Thing");
        for (const char *name : {"manufacturer", "product", "serial", "configuration",
                                 "bConfigurationValue", "bNumInterfaces", "bmAttributes",
                                 "bMaxPower", "descriptors"}) {
            fifos << sys + "/devices/usb/1-1/" + name;
            QCOMPARE(::mkfifo(QFile::encodeName(fifos.last()).constData(), 0600), 0);
        }
        QList<UsbDevice> list;
        const QString where = sys;
        sys = saved;
        const std::unique_ptr<QThread> reader(
            QThread::create([&list, where]() { list = HostDevices::usbDevices(where); }));
        reader->start();
        const bool finished = reader->wait(5000);
        /* a reader stuck in one gets its end, and goes on to the next */
        while (!reader->wait(20)) {
            for (const QString &fifo : std::as_const(fifos)) {
                const int fd = ::open(QFile::encodeName(fifo).constData(), O_WRONLY | O_NONBLOCK);
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        }
        QVERIFY2(finished, "the device list waited for a file that waits for the device");
        QCOMPARE(list.size(), 1);
        QCOMPARE(list[0].displayName(), "Maker Thing (1234:5678)");
    }

    /* What the host uses of a device: vitrine-helper does not take it from its driver */
    void inUse()
    {
        const QString proc = tmp.filePath("proc");
        const QString gpu = sys + "/devices/pci0000:00/0000:6e:00.0";
        HostDevices::OpenNodes open;

        pci("0000:6e:00.0", "0x1002", "0x164e", "0x030000", "amdgpu", 21);
        /* fake numbers: no node of this computer's has them */
        write(gpu + "/drm/card1/dev", "4000:1\n");
        link(sys + "/class/drm", gpu + "/drm/card1/subsystem");
        write(gpu + "/drm/card1/card1-DP-1/status", "disconnected\n");
        write(gpu + "/boot_vga", "0\n");
        const PciDevice dev = find("0000:6e:00.0");
        QCOMPARE(HostDevices::pciInUse(dev, open, sys, proc), QStringList());

        write(gpu + "/boot_vga", "1\n");
        QCOMPARE(HostDevices::pciInUse(dev, open, sys, proc),
                 QStringList({"6e:00.0 is the GPU this computer started on: it keeps it for its own "
                              "screen."}));
        write(gpu + "/boot_vga", "0\n");
        write(gpu + "/drm/card1/card1-DP-1/status", "connected\n");
        QCOMPARE(HostDevices::pciInUse(dev, open, sys, proc),
                 QStringList({"A display is connected to 6e:00.0 (DP-1)."}));
        write(gpu + "/drm/card1/card1-DP-1/status", "disconnected\n");
        open.insert("c 4000:1", {"gnome-shell (pid 2345)", "firefox (pid 2400)"});
        QCOMPARE(HostDevices::pciInUse(dev, open, sys, proc),
                 QStringList({"6e:00.0 is in use by gnome-shell (pid 2345), firefox (pid 2400)."}));

        /* an ALSA node: the sound servers let go of a card that goes */
        pci("0000:6e:00.1", "0x1002", "0x1640", "0x040300", "snd_hda_intel", 21);
        const QString audio = sys + "/devices/pci0000:00/0000:6e:00.1";
        write(audio + "/sound/card1/controlC1/dev", "4000:10\n");
        link(sys + "/class/sound", audio + "/sound/card1/controlC1/subsystem");
        open.insert("c 4000:10", {"wireplumber (pid 3000)", "pipewire (pid 3001)"});
        QCOMPARE(HostDevices::pciInUse(find("0000:6e:00.1"), open, sys, proc), QStringList());
        open["c 4000:10"] << "audacity (pid 3002)";
        QCOMPARE(HostDevices::pciInUse(find("0000:6e:00.1"), open, sys, proc),
                 QStringList({"6e:00.1 is in use by audacity (pid 3002)."}));

        /* a network interface up */
        pci("0000:02:00.0", "0x10ec", "0x8168", "0x020000", "r8169", 22);
        const QString nic = sys + "/devices/pci0000:00/0000:02:00.0";
        write(nic + "/net/enp2s0/operstate", "up\n");
        QCOMPARE(HostDevices::pciInUse(find("0000:02:00.0"), open, sys, proc),
                 QStringList({"Its network interface enp2s0 is up: take it down first (sudo ip link "
                              "set enp2s0 down)."}));
        write(nic + "/net/enp2s0/operstate", "down\n");
        QCOMPARE(HostDevices::pciInUse(find("0000:02:00.0"), open, sys, proc), QStringList());

        /* a disk: mounted, under the device mapper */
        pci("0000:04:00.0", "0x144d", "0xa808", "0x010802", "nvme", 23);
        const QString part = sys + "/devices/pci0000:00/0000:04:00.0/nvme/nvme0/nvme0n1/nvme0n1p2";
        write(part + "/dev", "4001:2\n");
        link(sys + "/class/block", part + "/subsystem");
        QDir().mkpath(part + "/holders");
        write(proc + "/self/mountinfo", "30 22 4001:2 / /home rw - ext4 /dev/nvme0n1p2 rw\n");
        QCOMPARE(HostDevices::pciInUse(find("0000:04:00.0"), open, sys, proc),
                 QStringList({"nvme0n1p2 on it is mounted on /home: unmount it first."}));
        write(proc + "/self/mountinfo", "");
        write(part + "/holders/dm-0", "");
        QCOMPARE(HostDevices::pciInUse(find("0000:04:00.0"), open, sys, proc),
                 QStringList({"nvme0n1p2 on it is in use by dm-0 (an encrypted or LVM volume, RAID)."}));
        QFile::remove(part + "/holders/dm-0");
        QCOMPARE(HostDevices::pciInUse(find("0000:04:00.0"), open, sys, proc), QStringList());
    }

    /* The whole group goes to the VM; platform devices stay; no IOMMU, no VM */
    void blockers()
    {
        const HostDevices::OpenNodes open;

        pci("0000:31:00.0", "0x1002", "0x73df", "0x030000", "amdgpu", 31);
        pci("0000:31:00.1", "0x1002", "0xab28", "0x040300", "snd_hda_intel", 31);
        pci("0000:00:14.0", "0x1022", "0x790b", "0x0c0500", "piix4_smbus", 32);
        const PciDevice gpu = find("0000:31:00.0");
        const QStringList alone = HostDevices::pciBlockers(gpu, {"0000:31:00.0"}, open, sys);
        QCOMPARE(alone.size(), 1);
        QVERIFY2(alone[0].startsWith("31:00.1 ") && alone[0].endsWith(" shares IOMMU group 31 and is "
                                                                       "bound to snd_hda_intel: pass "
                                                                       "it through too."),
                 qPrintable(alone[0]));
        QVERIFY(HostDevices::pciBlockers(gpu, {"0000:31:00.0", "0000:31:00.1"}, open, sys).isEmpty());
        QCOMPARE(HostDevices::pciBlockers(find("0000:00:14.0"), {"0000:00:14.0"}, open, sys),
                 QStringList({"00:14.0 is the SMBus controller: it stays with this computer."}));
        PciDevice off = gpu;
        off.iommuGroup = -1;
        const QStringList noIommu = HostDevices::pciBlockers(off, {"0000:31:00.0"}, open, sys);
        QCOMPARE(noIommu.size(), 1);
        QVERIFY(noIommu[0].startsWith("The IOMMU is off: "));
        QVERIFY(!noIommu[0].contains("amd_iommu"));
    }

    /* /dev/vfio/<group> for this user */
    void nodeOpen()
    {
        if (getuid() == 0) {
            QSKIP("root can open anything");
        }
        const PciDevice gpu = find("0000:03:00.0");
        QVERIFY(HostDevices::pciNodeOpen(gpu, sys));
        QFile::setPermissions(tmp.filePath("dev/vfio/14"), QFileDevice::Permissions());
        QVERIFY(!HostDevices::pciNodeOpen(gpu, sys));
        QFile::setPermissions(tmp.filePath("dev/vfio/14"),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        PciDevice none = gpu;
        none.iommuGroup = 99;
        QVERIFY(!HostDevices::pciNodeOpen(none, sys));
    }

    /* The nodes this user's processes hold: the test's own /dev/null among them */
    void openNodes()
    {
        QFile null("/dev/null");
        QVERIFY(null.open(QIODevice::ReadOnly));
        QFile comm("/proc/self/comm");
        QVERIFY(comm.open(QIODevice::ReadOnly));
        const QString me = QString("%1 (pid %2)")
                               .arg(QString::fromLocal8Bit(comm.readAll()).trimmed())
                               .arg(getpid());
        const HostDevices::OpenNodes open = HostDevices::openNodes();
        QVERIFY2(open.value("c 1:3").contains(me), qPrintable(open.value("c 1:3").join(", ")));
    }

    /* Bluetooth: a wireless controller, as a device or by its interfaces */
    void usbWireless()
    {
        UsbDevice dev;
        QVERIFY(!dev.isWireless());
        dev.deviceClass = 0xe0;
        QVERIFY(dev.isWireless());
        dev.deviceClass = 0xef;
        dev.interfaceClasses = {0xe0, 0xe0, 0xfe};
        QVERIFY(dev.isWireless());
        QVERIFY(!dev.isInput());
        dev.deviceClass = 0x03;
        QVERIFY(dev.isInput());
    }

    void system()
    {
        if (!QFileInfo::exists("/sys/bus/pci/devices")) {
            QSKIP("no sysfs");
        }
        const QList<PciDevice> list = HostDevices::pciDevices();
        QVERIFY(!list.isEmpty());
        for (const PciDevice &d : list) {
            QVERIFY(!d.vendorName.isEmpty());
            QVERIFY(d.classCode != 0 || d.vendorId != 0);
        }
        HostDevices::usbDevices();
    }
};

QTEST_APPLESS_MAIN(TestHostDevices)
#include "test_hostdevices.moc"
