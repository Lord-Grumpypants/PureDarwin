/*
 * IOVirtIOSerial.cpp - VirtIO multiport console and SPICE vdagent stream.
 * Implements the named com.redhat.spice.0 port as /dev/tty.com.redhat.spice.0.
 * SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#include "IOVirtIOSerial.h"
#include <IOKit/IOLib.h>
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
    kConsoleConsolePort = 4,
    kConsoleResize = 5,
    kConsolePortOpen = 6,
    kConsolePortName = 7
};

struct __attribute__((packed)) ConsoleControl {
    uint32_t id;
    uint16_t event;
    uint16_t value;
};

static IOVirtIOSerial *gSerial = 0;
static int spiceOpen(dev_t, int, int, struct proc *);
static int spiceClose(dev_t, int, int, struct proc *);
static int spiceRead(dev_t, struct uio *, int);
static int spiceWrite(dev_t, struct uio *, int);
static int spiceSelect(dev_t, int, void *, struct proc *);
static struct cdevsw gCdevsw = {
    eno_opcl, eno_opcl, eno_rdwrt, eno_rdwrt,
    eno_ioctl, eno_stop, eno_reset, 0,
    spiceSelect, eno_mmap, eno_strat, eno_getc,
    eno_putc, 0
};
static bool gCdevswInstalled = false;
static int gCdevMajor = -1;

bool IOVirtIOSerial::init(OSDictionary *properties)
{
    if (!super::init(properties)) return false;
    fPCI = 0; fCtrlRx = fCtrlTx = fPortRx = fPortTx = 0;
    fWorkLoop = 0; fTimer = 0; fRingLock = fTxLock = 0;
    fRxHead = fRxTail = 0; fPortId = 0; fCtrlRxDesc = fPortRxDesc = 0;
    fChannelNamed = fHostOpen = fUserOpen = fPortRxPosted = fOnline = false;
    fMajor = -1; fDevNode = 0;
    bzero(&fCtrlRxQ, sizeof(fCtrlRxQ)); bzero(&fCtrlTxQ, sizeof(fCtrlTxQ));
    bzero(&fPortRxQ, sizeof(fPortRxQ)); bzero(&fPortTxQ, sizeof(fPortTxQ));
    bzero(fRxRing, sizeof(fRxRing));
    bzero(&fSelInfo, sizeof(fSelInfo));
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
    if (!fTransport.initQueue(&fCtrlRxQ, 0, 16) ||
        !fTransport.initQueue(&fCtrlTxQ, 1, 16) ||
        !fTransport.initQueue(&fPortRxQ, 2, 16) ||
        !fTransport.initQueue(&fPortTxQ, 3, 16)) {
        IOLog("IOVirtIOSerial: failed to initialize console queues\n");
        return false;
    }
    fTransport.enableFreeList(&fCtrlRxQ);
    fTransport.enableFreeList(&fCtrlTxQ);
    fTransport.enableFreeList(&fPortRxQ);
    fTransport.enableFreeList(&fPortTxQ);

    fCtrlRx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kControlSize, 0xffffffffULL);
    fCtrlTx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kControlSize, 0xffffffffULL);
    fPortRx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kBufferSize, 0xffffffffULL);
    fPortTx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kBufferSize, 0xffffffffULL);
    fRingLock = IOLockAlloc(); fTxLock = IOLockAlloc();
    if (!fCtrlRx || !fCtrlTx || !fPortRx || !fPortTx || !fRingLock || !fTxLock)
        return false;
    bzero(fCtrlRx->getBytesNoCopy(), kControlSize);
    bzero(fCtrlTx->getBytesNoCopy(), kControlSize);
    bzero(fPortRx->getBytesNoCopy(), kBufferSize);
    bzero(fPortTx->getBytesNoCopy(), kBufferSize);

    if (!postControlRx()) return false;
    fTransport.setDriverOk();
    fTransport.notify(&fCtrlRxQ);

    fWorkLoop = getWorkLoop();
    if (!fWorkLoop) return false;
    fTimer = IOTimerEventSource::timerEventSource(this, &IOVirtIOSerial::timerAction);
    if (!fTimer || fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) return false;
    fOnline = true;
    gSerial = this;
    fTimer->setTimeoutMS(5);
    IOLog("IOVirtIOSerial: VirtIO console ready; waiting for com.redhat.spice.0\n");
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

bool IOVirtIOSerial::postPortRx()
{
    VirtIOChainEntry e = { fPortRx->getPhysicalAddress(), kBufferSize, true, false };
    int id = fTransport.addDescChainFree(&fPortRxQ, &e, 1);
    if (id < 0) return false;
    fPortRxDesc = (uint16_t)id;
    fPortRxPosted = true;
    fTransport.notify(&fPortRxQ);
    return true;
}

bool IOVirtIOSerial::sendControl(uint16_t event, uint16_t value)
{
    if (!fOnline) return false;
    IOLockLock(fTxLock);
    ConsoleControl *msg = (ConsoleControl *)fCtrlTx->getBytesNoCopy();
    msg->id = fPortId; msg->event = event; msg->value = value;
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

bool IOVirtIOSerial::sendPortData(const void *bytes, size_t length)
{
    if (!fOnline || !fChannelNamed || length == 0 || length > kBufferSize)
        return false;
    IOLockLock(fTxLock);
    bcopy(bytes, fPortTx->getBytesNoCopy(), length);
    VirtIOChainEntry e = { fPortTx->getPhysicalAddress(), (uint32_t)length, false, false };
    int head = fTransport.addDescChainFree(&fPortTxQ, &e, 1);
    bool ok = head >= 0;
    if (ok) {
        fTransport.notify(&fPortTxQ);
        uint16_t completed = 0;
        ok = fTransport.pollForCompletion(&fPortTxQ, 1000, 0, &completed);
        if (ok) fTransport.freeDescChain(&fPortTxQ, completed);
        else fOnline = false;
    }
    IOLockUnlock(fTxLock);
    return ok;
}

void IOVirtIOSerial::appendReceived(const uint8_t *bytes, size_t length)
{
    if (!fRingLock || !length) return;
    IOLockLock(fRingLock);
    for (size_t i = 0; i < length; i++) {
        uint32_t next = (fRxHead + 1) % kRxCapacity;
        if (next == fRxTail) break;
        fRxRing[fRxHead] = bytes[i];
        fRxHead = next;
    }
    IOLockUnlock(fRingLock);
    selwakeup(&fSelInfo);
}

void IOVirtIOSerial::pollControl()
{
    uint32_t length = 0; uint16_t id = 0;
    while (fTransport.pollForCompletion(&fCtrlRxQ, 0, &length, &id)) {
        if (length >= sizeof(ConsoleControl)) {
            const uint8_t *raw = (const uint8_t *)fCtrlRx->getBytesNoCopy();
            const ConsoleControl *msg = (const ConsoleControl *)raw;
            if (msg->event == kConsolePortName && msg->id < 16 &&
                length > sizeof(ConsoleControl)) {
                const char *name = (const char *)(raw + sizeof(ConsoleControl));
                size_t n = length - sizeof(ConsoleControl);
                if (n >= sizeof("com.redhat.spice.0") - 1 &&
                    !strncmp(name, "com.redhat.spice.0", sizeof("com.redhat.spice.0") - 1)) {
                    fPortId = (uint16_t)msg->id;
                    fChannelNamed = true;
                    IOLog("IOVirtIOSerial: found SPICE port id=%u\n", fPortId);
                    sendControl(kConsolePortReady, 1);
                    if (!fPortRxPosted) postPortRx();
                    registerDeviceNode();
                }
            } else if (msg->event == kConsolePortOpen && msg->id == fPortId) {
                fHostOpen = msg->value != 0;
                IOLog("IOVirtIOSerial: SPICE port %s\n", fHostOpen ? "opened" : "closed");
            } else if (msg->event == kConsolePortRemove && msg->id == fPortId) {
                fHostOpen = false; fChannelNamed = false;
                unregisterDeviceNode();
            }
        }
        fTransport.freeDescChain(&fCtrlRxQ, id);
        if (!postControlRx()) { fOnline = false; return; }
        fTransport.notify(&fCtrlRxQ);
    }
}

void IOVirtIOSerial::pollPort()
{
    if (!fPortRxPosted) return;
    uint32_t length = 0; uint16_t id = 0;
    while (fTransport.pollForCompletion(&fPortRxQ, 0, &length, &id)) {
        if (length && length <= kBufferSize)
            appendReceived((const uint8_t *)fPortRx->getBytesNoCopy(), length);
        fTransport.freeDescChain(&fPortRxQ, id);
        fPortRxPosted = false;
        if (!postPortRx()) { fOnline = false; return; }
    }
}

void IOVirtIOSerial::openPort()
{
    fUserOpen = true;
    if (fChannelNamed) sendControl(kConsolePortOpen, 1);
}

void IOVirtIOSerial::closePort()
{
    fUserOpen = false;
    if (fChannelNamed) sendControl(kConsolePortOpen, 0);
}

bool IOVirtIOSerial::hasReceivedData()
{
    if (!fRingLock) return false;
    IOLockLock(fRingLock);
    bool ready = fRxHead != fRxTail;
    IOLockUnlock(fRingLock);
    return ready;
}

void IOVirtIOSerial::recordSelect(struct proc *p, void *wql)
{
    selrecord(p, &fSelInfo, wql);
}

void IOVirtIOSerial::pollQueues()
{
    if (!fOnline || !fTransport.isDeviceOk()) { fOnline = false; return; }
    pollControl();
    pollPort();
    if (fChannelNamed && !fDevNode && devfs_is_ready()) registerDeviceNode();
}

void IOVirtIOSerial::timerAction(OSObject *owner, IOTimerEventSource *sender)
{
    IOVirtIOSerial *self = OSDynamicCast(IOVirtIOSerial, owner);
    if (!self) return;
    self->pollQueues();
    if (self->fOnline) sender->setTimeoutMS(5);
}

bool IOVirtIOSerial::registerDeviceNode()
{
    if (fDevNode || !fChannelNamed || !devfs_is_ready()) return fDevNode != 0;
    if (!gCdevswInstalled) {
        gCdevsw.d_open = spiceOpen; gCdevsw.d_close = spiceClose;
        gCdevsw.d_read = spiceRead; gCdevsw.d_write = spiceWrite;
        gCdevsw.d_select = spiceSelect;
        gCdevsw.d_type = D_TTY;
        gCdevMajor = cdevsw_add(-1, &gCdevsw);
        if (gCdevMajor < 0) return false;
        gCdevswInstalled = true;
    }
    fMajor = gCdevMajor;
    fDevNode = devfs_make_node(makedev(fMajor, 0), DEVFS_CHAR, 0, 0, 0666,
        "tty.com.redhat.spice.0");
    if (!fDevNode) IOLog("IOVirtIOSerial: devfs node creation failed\n");
    else IOLog("IOVirtIOSerial: published /dev/tty.com.redhat.spice.0\n");
    return fDevNode != 0;
}

void IOVirtIOSerial::unregisterDeviceNode()
{
    if (fDevNode) { devfs_remove(fDevNode); fDevNode = 0; }
    if (gCdevswInstalled && gCdevMajor >= 0) {
        cdevsw_remove(gCdevMajor, &gCdevsw);
        gCdevswInstalled = false; gCdevMajor = -1; fMajor = -1;
    }
}

int IOVirtIOSerial::readData(struct uio *uio, int flags)
{
    if (uio_resid(uio) <= 0) return 0;
    for (;;) {
        IOLockLock(fRingLock);
        if (fRxTail != fRxHead) {
            size_t available = fRxHead >= fRxTail ? fRxHead - fRxTail : kRxCapacity - fRxTail;
            size_t n = MIN((size_t)uio_resid(uio), available);
            int error = uiomove(reinterpret_cast<const char *>(&fRxRing[fRxTail]), (int)n, uio);
            if (!error) fRxTail = (fRxTail + (uint32_t)n) % kRxCapacity;
            IOLockUnlock(fRingLock);
            return error;
        }
        IOLockUnlock(fRingLock);
        if (!fOnline) return EIO;
        if (flags & FNONBLOCK) return EWOULDBLOCK;
        IOSleep(1);
    }
}

int IOVirtIOSerial::writeData(struct uio *uio)
{
    uint8_t buffer[kBufferSize];
    while (uio_resid(uio) > 0) {
        size_t n = MIN((size_t)uio_resid(uio), (size_t)kBufferSize);
        int error = uiomove(reinterpret_cast<const char *>(buffer), (int)n, uio);
        if (error) return error;
        if (!sendPortData(buffer, n)) return EIO;
    }
    return 0;
}

static int spiceOpen(dev_t, int, int, struct proc *)
{
    if (!gSerial || !gSerial->isOnline()) return ENXIO;
    gSerial->openPort();
    return 0;
}
static int spiceClose(dev_t, int, int, struct proc *)
{
    if (gSerial) gSerial->closePort();
    return 0;
}
static int spiceRead(dev_t, struct uio *uio, int flags) { return gSerial ? gSerial->readData(uio, flags) : ENXIO; }
static int spiceWrite(dev_t, struct uio *uio, int) { return gSerial ? gSerial->writeData(uio) : ENXIO; }
static int spiceSelect(dev_t, int which, void *wql, struct proc *p)
{
    if (!gSerial) return 0;
    if (which == 1) {
        if (gSerial->hasReceivedData()) return 1;
        gSerial->recordSelect(p, wql);
        return gSerial->hasReceivedData() ? 1 : 0;
    }
    return which == 2;
}

void IOVirtIOSerial::stop(IOService *provider)
{
    fOnline = false;
    if (fTimer) fTimer->cancelTimeout();
    if (fWorkLoop && fTimer) fWorkLoop->removeEventSource(fTimer);
    unregisterDeviceNode();
    if (gSerial == this) gSerial = 0;
    super::stop(provider);
}

void IOVirtIOSerial::free()
{
    if (fCtrlRx) { fCtrlRx->release(); fCtrlRx = 0; }
    if (fCtrlTx) { fCtrlTx->release(); fCtrlTx = 0; }
    if (fPortRx) { fPortRx->release(); fPortRx = 0; }
    if (fPortTx) { fPortTx->release(); fPortTx = 0; }
    fTransport.freeQueue(&fCtrlRxQ); fTransport.freeQueue(&fCtrlTxQ);
    fTransport.freeQueue(&fPortRxQ); fTransport.freeQueue(&fPortTxQ);
    fTransport.detach();
    if (fTimer) { fTimer->release(); fTimer = 0; }
    if (fRingLock) { IOLockFree(fRingLock); fRingLock = 0; }
    if (fTxLock) { IOLockFree(fTxLock); fTxLock = 0; }
    if (fPCI) { fPCI->close(this); fPCI->release(); fPCI = 0; }
    super::free();
}
