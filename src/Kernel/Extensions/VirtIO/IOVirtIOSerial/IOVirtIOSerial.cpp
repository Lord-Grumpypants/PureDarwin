/*
 * IOVirtIOSerial.cpp - Generic VirtIO console multiport driver.
 * Exposes /dev/vport0pN and named /dev/virtio-ports/<port-name> endpoints.
 * SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#include "IOVirtIOSerial.h"
#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/errno.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/fcntl.h>
#include <sys/systm.h>
#include <miscfs/devfs/devfs.h>

#define super IOService
OSDefineMetaClassAndStructors(IOVirtIOSerial, IOService);

enum {
    kVirtioConsoleFeatureMultiport = 1u << 1,
    kConsoleDeviceReady = 0,
    kConsolePortAdd = 1,
    kConsolePortRemove = 2,
    kConsolePortReady = 3,
    kConsolePortOpen = 6,
    kConsolePortName = 7
};
struct __attribute__((packed)) ConsoleControl {
    uint32_t id;
    uint16_t event;
    uint16_t value;
};

static IOVirtIOSerial *gSerial = 0;
static int portOpen(dev_t, int, int, struct proc *);
static int portClose(dev_t, int, int, struct proc *);
static int portRead(dev_t, struct uio *, int);
static int portWrite(dev_t, struct uio *, int);
static int portSelect(dev_t, int, void *, struct proc *);
static struct cdevsw gCdevsw = {
    eno_opcl, eno_opcl, eno_rdwrt, eno_rdwrt,
    eno_ioctl, eno_stop, eno_reset, 0,
    portSelect, eno_mmap, eno_strat, eno_getc,
    eno_putc, 0
};
static bool gCdevswInstalled = false;
static int gCdevMajor = -1;

bool IOVirtIOSerial::init(OSDictionary *properties)
{
    if (!super::init(properties)) return false;
    fPCI = 0; fCtrlRx = fCtrlTx = 0;
    fWorkLoop = 0; fTimer = 0; fTxLock = 0;
    fCtrlRxDesc = 0; fMaxPorts = 0; fOnline = false;
    fMajor = -1;
    bzero(&fCtrlRxQ, sizeof(fCtrlRxQ));
    bzero(&fCtrlTxQ, sizeof(fCtrlTxQ));
    for (unsigned i = 0; i < kMaxPorts; ++i) {
        fPortRx[i] = fPortTx[i] = 0;
        bzero(&fPortRxQ[i], sizeof(VirtQueue));
        bzero(&fPortTxQ[i], sizeof(VirtQueue));
        bzero(&fPorts[i], sizeof(VirtIOSerialPort));
    }
    return true;
}

IOService *IOVirtIOSerial::probe(IOService *provider, SInt32 *score)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || pci->configRead16(kIOPCIConfigVendorID) != 0x1af4) return 0;
    UInt16 id = pci->configRead16(kIOPCIConfigDeviceID);
    if (id != 0x1043 && id != 0x1003) return 0;
    if (score) *score = 5000;
    return this;
}

bool IOVirtIOSerial::start(IOService *provider)
{
    if (!super::start(provider)) return false;
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI) return false;
    fPCI->retain();
    if (!fPCI->open(this)) return false;
    fPCI->configWrite16(kIOPCIConfigCommand,
        fPCI->configRead16(kIOPCIConfigCommand) | kIOPCICommandInterruptDisable);

    if (!fTransport.attach(fPCI) ||
        !(fTransport.deviceFeaturesLow() & kVirtioConsoleFeatureMultiport) ||
        !fTransport.negotiateFeatures(kVirtioConsoleFeatureMultiport)) {
        IOLog("IOVirtIOSerial: VirtIO console multiport negotiation failed\n");
        return false;
    }
    volatile uint8_t *cfg = fTransport.deviceConfig();
    if (!cfg) {
        IOLog("IOVirtIOSerial: missing device configuration space\n");
        return false;
    }
    OSSynchronizeIO();
    fMaxPorts = OSSwapLittleToHostInt32(*(volatile uint32_t *)(cfg + 4));
    if (!fMaxPorts || fMaxPorts > kMaxPorts) {
        IOLog("IOVirtIOSerial: unsupported max_nr_ports=%u (maximum %u)\n",
              fMaxPorts, kMaxPorts);
        return false;
    }

    // VirtIO console queue layout: port 0 uses 0/1, control uses 2/3,
    // and port N uses 2*N+2 / 2*N+3.
    if (!fTransport.initQueue(&fPortRxQ[0], 0, 16) ||
        !fTransport.initQueue(&fPortTxQ[0], 1, 16) ||
        !fTransport.initQueue(&fCtrlRxQ, 2, 16) ||
        !fTransport.initQueue(&fCtrlTxQ, 3, 16)) return false;
    for (uint32_t i = 1; i < fMaxPorts; ++i) {
        if (!fTransport.initQueue(&fPortRxQ[i], (uint16_t)(2*i+2), 16) ||
            !fTransport.initQueue(&fPortTxQ[i], (uint16_t)(2*i+3), 16)) {
            IOLog("IOVirtIOSerial: queue initialization failed for port %u\n", i);
            return false;
        }
    }
    fTransport.enableFreeList(&fCtrlRxQ);
    fTransport.enableFreeList(&fCtrlTxQ);
    for (uint32_t i = 0; i < fMaxPorts; ++i) {
        fTransport.enableFreeList(&fPortRxQ[i]);
        fTransport.enableFreeList(&fPortTxQ[i]);
    }

    fCtrlRx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kControlSize, 0xffffffffULL);
    fCtrlTx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kControlSize, 0xffffffffULL);
    fTxLock = IOLockAlloc();
    if (!fCtrlRx || !fCtrlTx || !fTxLock) return false;
    bzero(fCtrlRx->getBytesNoCopy(), kControlSize);
    bzero(fCtrlTx->getBytesNoCopy(), kControlSize);

    for (uint32_t i = 0; i < fMaxPorts; ++i) {
        fPortRx[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, kBufferSize, 0xffffffffULL);
        fPortTx[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, kBufferSize, 0xffffffffULL);
        fPorts[i].ringLock = IOLockAlloc();
        if (!fPortRx[i] || !fPortTx[i] || !fPorts[i].ringLock) {
            IOLog("IOVirtIOSerial: allocation failed for port %u\n", i);
            return false;
        }
        bzero(fPortRx[i]->getBytesNoCopy(), kBufferSize);
        bzero(fPortTx[i]->getBytesNoCopy(), kBufferSize);
        fPorts[i].rxRing = (uint8_t *)IOMalloc(kRxCapacity);
        if (!fPorts[i].rxRing) {
            IOLog("IOVirtIOSerial: receive ring allocation failed for port %u\\n", i);
            return false;
        }
        bzero(fPorts[i].rxRing, kRxCapacity);
        bzero(&fPorts[i].selInfo, sizeof(fPorts[i].selInfo));
    }

    if (!postControlRx()) return false;
    fTransport.setDriverOk();
    fTransport.notify(&fCtrlRxQ);
    fOnline = true;
    if (!sendControl(0xffffffffU, kConsoleDeviceReady, 1)) {
        IOLog("IOVirtIOSerial: DEVICE_READY failed\n");
        return false;
    }

    fWorkLoop = getWorkLoop();
    if (!fWorkLoop) return false;
    fTimer = IOTimerEventSource::timerEventSource(this, &IOVirtIOSerial::timerAction);
    if (!fTimer || fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) return false;
    gSerial = this;
    fTimer->setTimeoutMS(5);
    IOLog("IOVirtIOSerial: generic multiport console ready; max ports=%u\n", fMaxPorts);
    registerService();
    return true;
}

bool IOVirtIOSerial::postControlRx()
{
    VirtIOChainEntry e = { fCtrlRx->getPhysicalAddress(), kControlSize, true, false };
    int id = fTransport.addDescChainFree(&fCtrlRxQ, &e, 1);
    if (id < 0) return false;
    fCtrlRxDesc = (uint16_t)id;
    return true;
}

bool IOVirtIOSerial::postPortRx(uint16_t id)
{
    if (id >= fMaxPorts || fPorts[id].rxPosted) return false;
    VirtIOChainEntry e = { fPortRx[id]->getPhysicalAddress(), kBufferSize, true, false };
    int desc = fTransport.addDescChainFree(&fPortRxQ[id], &e, 1);
    if (desc < 0) return false;
    fPorts[id].rxPosted = true;
    fTransport.notify(&fPortRxQ[id]);
    return true;
}

bool IOVirtIOSerial::sendControl(uint32_t id, uint16_t event, uint16_t value)
{
    if (!fOnline) return false;
    IOLockLock(fTxLock);
    ConsoleControl *msg = (ConsoleControl *)fCtrlTx->getBytesNoCopy();
    msg->id = OSSwapHostToLittleInt32(id);
    msg->event = OSSwapHostToLittleInt16(event);
    msg->value = OSSwapHostToLittleInt16(value);
    VirtIOChainEntry e = { fCtrlTx->getPhysicalAddress(), sizeof(*msg), false, false };
    int head = fTransport.addDescChainFree(&fCtrlTxQ, &e, 1);
    bool ok = head >= 0;
    if (ok) {
        fTransport.notify(&fCtrlTxQ);
        uint16_t completed = 0;
        ok = fTransport.pollForCompletion(&fCtrlTxQ, 1000, 0, &completed);
        if (ok) fTransport.freeDescChain(&fCtrlTxQ, completed);
        else fOnline = false;
    }
    IOLockUnlock(fTxLock);
    return ok;
}

bool IOVirtIOSerial::sendPortData(uint16_t id, const void *bytes, size_t length)
{
    if (!fOnline || id >= fMaxPorts || !fPorts[id].added ||
        !fPorts[id].hostOpen || !length || length > kBufferSize) return false;
    IOLockLock(fTxLock);
    bcopy(bytes, fPortTx[id]->getBytesNoCopy(), length);
    VirtIOChainEntry e = { fPortTx[id]->getPhysicalAddress(), (uint32_t)length, false, false };
    int head = fTransport.addDescChainFree(&fPortTxQ[id], &e, 1);
    bool ok = head >= 0;
    if (ok) {
        fTransport.notify(&fPortTxQ[id]);
        uint16_t completed = 0;
        ok = fTransport.pollForCompletion(&fPortTxQ[id], 1000, 0, &completed);
        if (ok) fTransport.freeDescChain(&fPortTxQ[id], completed);
        else fOnline = false;
    }
    IOLockUnlock(fTxLock);
    return ok;
}

void IOVirtIOSerial::appendReceived(uint16_t id, const uint8_t *bytes, size_t length)
{
    if (id >= fMaxPorts || !length) return;
    VirtIOSerialPort *p = &fPorts[id];
    IOLockLock(p->ringLock);
    for (size_t i = 0; i < length; ++i) {
        uint32_t next = (p->rxHead + 1) % kRxCapacity;
        if (next == p->rxTail) break;
        p->rxRing[p->rxHead] = bytes[i];
        p->rxHead = next;
    }
    IOLockUnlock(p->ringLock);
    selwakeup(&p->selInfo);
}

bool IOVirtIOSerial::publishPort(uint16_t id)
{
    if (id >= fMaxPorts || !fPorts[id].added) return false;
    VirtIOSerialPort *p = &fPorts[id];
    if (!gCdevswInstalled) {
        gCdevsw.d_open = portOpen;
        gCdevsw.d_close = portClose;
        gCdevsw.d_read = portRead;
        gCdevsw.d_write = portWrite;
        gCdevsw.d_select = portSelect;
        gCdevsw.d_type = D_TTY;
        gCdevMajor = cdevsw_add(-1, &gCdevsw);
        if (gCdevMajor < 0) {
            IOLog("IOVirtIOSerial: cdevsw registration failed\\n");
            return false;
        }
        gCdevswInstalled = true;
        fMajor = gCdevMajor;
    }
    if (!p->devNode) {
        p->devNode = devfs_make_node(makedev(fMajor, id), DEVFS_CHAR, 0, 0, 0660,
            "vport0p%u", (unsigned)id);
        if (!p->devNode) {
            IOLog("IOVirtIOSerial: failed to publish vport0p%u\n", id);
            return false;
        }
    }
    if (p->named && p->name[0]) {
        // Names are host supplied; only permit a conservative filename alphabet.
        char safe[128];
        size_t n = 0;
        for (; p->name[n] && n < sizeof(safe)-1; ++n) {
            char c = p->name[n];
            safe[n] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') ? c : '_';
        }
        safe[n] = '\0';
        if (n && !p->nameNode) {
            p->nameNode = devfs_make_node(makedev(fMajor, id), DEVFS_CHAR, 0, 0, 0660,
                "%s", safe);
            if (!p->nameNode)
                IOLog("IOVirtIOSerial: failed to publish named port %u (%s)\n", id, safe);
        }
        if (p->nameNode)
            IOLog("IOVirtIOSerial: port %u name=%s device=/dev/%s\n", id, p->name, safe);
    } else {
        IOLog("IOVirtIOSerial: published unnamed port %u\n", id);
    }
    return true;
}

void IOVirtIOSerial::unpublishPort(uint16_t id)
{
    if (id >= kMaxPorts) return;
    if (fPorts[id].nameNode) {
        devfs_remove(fPorts[id].nameNode);
        fPorts[id].nameNode = 0;
    }
    if (fPorts[id].devNode) {
        devfs_remove(fPorts[id].devNode);
        fPorts[id].devNode = 0;
    }
}

void IOVirtIOSerial::pollControl()
{
    uint32_t length = 0;
    uint16_t descId = 0;
    while (fTransport.pollForCompletion(&fCtrlRxQ, 0, &length, &descId)) {
        uint8_t packet[kControlSize];
        uint32_t packetLength = MIN(length, (uint32_t)kControlSize);
        if (packetLength) bcopy(fCtrlRx->getBytesNoCopy(), packet, packetLength);
        fTransport.freeDescChain(&fCtrlRxQ, descId);
        if (!postControlRx()) { fOnline = false; return; }
        fTransport.notify(&fCtrlRxQ);
        if (packetLength < sizeof(ConsoleControl)) continue;

        const ConsoleControl *msg = (const ConsoleControl *)packet;
        uint32_t id = OSSwapLittleToHostInt32(msg->id);
        uint16_t event = OSSwapLittleToHostInt16(msg->event);
        uint16_t value = OSSwapLittleToHostInt16(msg->value);
        if (id >= fMaxPorts && event != kConsoleDeviceReady) {
            IOLog("IOVirtIOSerial: control event=%u has invalid port id=%u\n", event, id);
            continue;
        }
        if (event == kConsolePortAdd) {
            VirtIOSerialPort *p = &fPorts[id];
            if (!p->added) {
                p->added = true;
                if (!p->rxPosted && !postPortRx((uint16_t)id)) {
                    p->added = false;
                    sendControl(id, kConsolePortReady, 0);
                    continue;
                }
                publishPort((uint16_t)id);
                IOLog("IOVirtIOSerial: PORT_ADD id=%u\n", id);
                sendControl(id, kConsolePortReady, 1);
            } else {
                sendControl(id, kConsolePortReady, 1);
            }
        } else if (event == kConsolePortName && packetLength > sizeof(ConsoleControl)) {
            VirtIOSerialPort *p = &fPorts[id];
            size_t n = packetLength - sizeof(ConsoleControl);
            const char *name = (const char *)(packet + sizeof(ConsoleControl));
            size_t copy = MIN(n, sizeof(p->name)-1);
            size_t actual = 0;
            while (actual < copy && name[actual]) ++actual;
            bcopy(name, p->name, actual);
            p->name[actual] = '\0';
            p->named = actual != 0;
            if (p->added) publishPort((uint16_t)id);
            IOLog("IOVirtIOSerial: PORT_NAME id=%u name=%s\n", id, p->name);
        } else if (event == kConsolePortOpen) {
            fPorts[id].hostOpen = value != 0;
            selwakeup(&fPorts[id].selInfo);
            IOLog("IOVirtIOSerial: port %u host %s\n", id,
                  fPorts[id].hostOpen ? "connected" : "disconnected");
        } else if (event == kConsolePortRemove) {
            unpublishPort((uint16_t)id);
            fPorts[id].added = false;
            fPorts[id].hostOpen = false;
            fPorts[id].guestOpen = false;
            fPorts[id].named = false;
            fPorts[id].name[0] = '\0';
            selwakeup(&fPorts[id].selInfo);
            IOLog("IOVirtIOSerial: PORT_REMOVE id=%u\n", id);
        }
    }
}

void IOVirtIOSerial::pollPorts()
{
    for (uint16_t id = 0; id < fMaxPorts; ++id) {
        VirtIOSerialPort *p = &fPorts[id];
        if (!p->rxPosted) continue;
        uint32_t length = 0;
        uint16_t descId = 0;
        while (fTransport.pollForCompletion(&fPortRxQ[id], 0, &length, &descId)) {
            if (p->added && length && length <= kBufferSize)
                appendReceived(id, (const uint8_t *)fPortRx[id]->getBytesNoCopy(), length);
            fTransport.freeDescChain(&fPortRxQ[id], descId);
            p->rxPosted = false;
            if (p->added && !postPortRx(id)) { fOnline = false; return; }
        }
    }
}

void IOVirtIOSerial::pollQueues()
{
    if (!fOnline || !fTransport.isDeviceOk()) { fOnline = false; return; }
    pollControl();
    pollPorts();
}

void IOVirtIOSerial::timerAction(OSObject *owner, IOTimerEventSource *sender)
{
    IOVirtIOSerial *self = OSDynamicCast(IOVirtIOSerial, owner);
    if (!self) return;
    self->pollQueues();
    if (self->fOnline) sender->setTimeoutMS(5);
}

void IOVirtIOSerial::openPort(uint16_t id)
{
    if (id >= fMaxPorts || !fPorts[id].added) return;
    fPorts[id].guestOpen = true;
    sendControl(id, kConsolePortOpen, 1);
}
void IOVirtIOSerial::closePort(uint16_t id)
{
    if (id >= fMaxPorts) return;
    fPorts[id].guestOpen = false;
    if (fPorts[id].added) sendControl(id, kConsolePortOpen, 0);
}

bool IOVirtIOSerial::hasReceivedData(uint16_t id)
{
    if (id >= fMaxPorts || !fPorts[id].ringLock) return false;
    VirtIOSerialPort *p = &fPorts[id];
    IOLockLock(p->ringLock);
    bool ready = p->rxHead != p->rxTail;
    IOLockUnlock(p->ringLock);
    return ready;
}
void IOVirtIOSerial::recordSelect(uint16_t id, struct proc *proc, void *wql)
{
    if (id < fMaxPorts) selrecord(proc, &fPorts[id].selInfo, wql);
}

int IOVirtIOSerial::readData(uint16_t id, struct uio *uio, int flags)
{
    if (id >= fMaxPorts) return ENXIO;
    VirtIOSerialPort *p = &fPorts[id];
    if (uio_resid(uio) <= 0) return 0;
    for (;;) {
        IOLockLock(p->ringLock);
        if (p->rxTail != p->rxHead) {
            size_t available = p->rxHead >= p->rxTail ? p->rxHead-p->rxTail : kRxCapacity-p->rxTail;
            size_t n = MIN((size_t)uio_resid(uio), available);
            int error = uiomove((const char *)&p->rxRing[p->rxTail], (int)n, uio);
            if (!error) p->rxTail = (p->rxTail + (uint32_t)n) % kRxCapacity;
            IOLockUnlock(p->ringLock);
            return error;
        }
        IOLockUnlock(p->ringLock);
        if (!fOnline || !p->added) return ENODEV;
        if (!p->hostOpen) return 0;
        if (flags & FNONBLOCK) return EWOULDBLOCK;
        IOSleep(1);
    }
}

int IOVirtIOSerial::writeData(uint16_t id, struct uio *uio)
{
    if (id >= fMaxPorts) return ENXIO;
    uint8_t buffer[kBufferSize];
    while (uio_resid(uio) > 0) {
        size_t n = MIN((size_t)uio_resid(uio), (size_t)kBufferSize);
        int error = uiomove((char *)buffer, (int)n, uio);
        if (error) return error;
        if (!sendPortData(id, buffer, n)) return EIO;
    }
    return 0;
}

static int portOpen(dev_t dev, int, int, struct proc *)
{
    uint32_t id = (uint32_t)minor(dev);
    if (!gSerial || !gSerial->isOnline()) return ENXIO;
    gSerial->openPort((uint16_t)id);
    return 0;
}
static int portClose(dev_t dev, int, int, struct proc *)
{
    if (gSerial) gSerial->closePort((uint16_t)minor(dev));
    return 0;
}
static int portRead(dev_t dev, struct uio *uio, int flags)
{
    return gSerial ? gSerial->readData((uint16_t)minor(dev), uio, flags) : ENXIO;
}
static int portWrite(dev_t dev, struct uio *uio, int)
{
    return gSerial ? gSerial->writeData((uint16_t)minor(dev), uio) : ENXIO;
}
static int portSelect(dev_t dev, int which, void *wql, struct proc *proc)
{
    uint16_t id = (uint16_t)minor(dev);
    if (!gSerial) return 0;
    if (which == 1) {
        if (gSerial->hasReceivedData(id)) return 1;
        gSerial->recordSelect(id, proc, wql);
        return gSerial->hasReceivedData(id) ? 1 : 0;
    }
    return which == 2;
}

void IOVirtIOSerial::stop(IOService *provider)
{
    fOnline = false;
    if (fTimer) fTimer->cancelTimeout();
    if (fWorkLoop && fTimer) fWorkLoop->removeEventSource(fTimer);
    for (uint16_t i = 0; i < kMaxPorts; ++i) unpublishPort(i);
    if (gSerial == this) gSerial = 0;
    if (gCdevswInstalled && gCdevMajor >= 0) {
        cdevsw_remove(gCdevMajor, &gCdevsw);
        gCdevswInstalled = false;
        gCdevMajor = -1;
        fMajor = -1;
    }
    super::stop(provider);
}

void IOVirtIOSerial::free()
{
    if (fCtrlRx) { fCtrlRx->release(); fCtrlRx = 0; }
    if (fCtrlTx) { fCtrlTx->release(); fCtrlTx = 0; }
    for (unsigned i = 0; i < kMaxPorts; ++i) {
        if (fPortRx[i]) { fPortRx[i]->release(); fPortRx[i] = 0; }
        if (fPortTx[i]) { fPortTx[i]->release(); fPortTx[i] = 0; }
        fTransport.freeQueue(&fPortRxQ[i]);
        fTransport.freeQueue(&fPortTxQ[i]);
        if (fPorts[i].ringLock) { IOLockFree(fPorts[i].ringLock); fPorts[i].ringLock = 0; }
        if (fPorts[i].rxRing) { IOFree(fPorts[i].rxRing, kRxCapacity); fPorts[i].rxRing = 0; }
    }
    fTransport.freeQueue(&fCtrlRxQ);
    fTransport.freeQueue(&fCtrlTxQ);
    fTransport.detach();
    if (fTimer) { fTimer->release(); fTimer = 0; }
    if (fTxLock) { IOLockFree(fTxLock); fTxLock = 0; }
    if (fPCI) { fPCI->close(this); fPCI->release(); fPCI = 0; }
    super::free();
}
