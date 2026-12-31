/*
 * IOVirtIOSerial.cpp - VirtIO multiport console and SPICE vdagent stream.
 * Implements the named com.redhat.spice.0 port as /dev/tty.com.redhat.spice.0.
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
    fPCI = 0; fCtrlRx = fCtrlTx = 0;
    fWorkLoop = 0; fTimer = 0; fRingLock = fTxLock = 0;
    fRxHead = fRxTail = 0; fPortId = 0; fCtrlRxDesc = 0; fMaxPorts = 0;
    fChannelNamed = fHostOpen = fUserOpen = fOnline = false;
    for (unsigned i = 0; i < kMaxPorts; i++) {
        fPortRx[i] = fPortTx[i] = 0;
        fPortAdded[i] = fPortRxPosted[i] = false;
        bzero(&fPortRxQ[i], sizeof(VirtQueue));
        bzero(&fPortTxQ[i], sizeof(VirtQueue));
    }
    fMajor = -1; fDevNode = 0;
    bzero(&fCtrlRxQ, sizeof(fCtrlRxQ)); bzero(&fCtrlTxQ, sizeof(fCtrlTxQ));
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

    // virtio-console config: cols(0), rows(2), max_nr_ports(4), emerg_wr(8).
    volatile uint8_t *cfg = fTransport.deviceConfig();
    if (!cfg) {
        IOLog("IOVirtIOSerial: missing device configuration space\n");
        return false;
    }
    OSSynchronizeIO();
    fMaxPorts = OSSwapLittleToHostInt32(*(volatile uint32_t *)(cfg + 4));
    if (fMaxPorts == 0 || fMaxPorts > kMaxPorts) {
        IOLog("IOVirtIOSerial: invalid max_nr_ports=%u (supported 1..%u)\n",
              fMaxPorts, kMaxPorts);
        return false;
    }

    // Linux ordering: port 0 = queues 0/1; control = 2/3;
    // port N >= 1 = queues 2*N+2 / 2*N+3.
    if (!fTransport.initQueue(&fPortRxQ[0], 0, 16) ||
        !fTransport.initQueue(&fPortTxQ[0], 1, 16) ||
        !fTransport.initQueue(&fCtrlRxQ, 2, 16) ||
        !fTransport.initQueue(&fCtrlTxQ, 3, 16)) {
        IOLog("IOVirtIOSerial: failed to initialize port 0/control queues\n");
        return false;
    }
    for (uint32_t i = 1; i < fMaxPorts; i++) {
        if (!fTransport.initQueue(&fPortRxQ[i], (uint16_t)(2 * i + 2), 16) ||
            !fTransport.initQueue(&fPortTxQ[i], (uint16_t)(2 * i + 3), 16)) {
            IOLog("IOVirtIOSerial: failed to initialize queues for port %u\n", i);
            return false;
        }
    }
    fTransport.enableFreeList(&fCtrlRxQ);
    fTransport.enableFreeList(&fCtrlTxQ);
    for (uint32_t i = 0; i < fMaxPorts; i++) {
        fTransport.enableFreeList(&fPortRxQ[i]);
        fTransport.enableFreeList(&fPortTxQ[i]);
    }

    fCtrlRx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kControlSize, 0xffffffffULL);
    fCtrlTx = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, kControlSize, 0xffffffffULL);
    fRingLock = IOLockAlloc(); fTxLock = IOLockAlloc();
    if (!fCtrlRx || !fCtrlTx || !fRingLock || !fTxLock) return false;
    bzero(fCtrlRx->getBytesNoCopy(), kControlSize);
    bzero(fCtrlTx->getBytesNoCopy(), kControlSize);

    for (uint32_t i = 0; i < fMaxPorts; i++) {
        fPortRx[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, kBufferSize, 0xffffffffULL);
        fPortTx[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, kBufferSize, 0xffffffffULL);
        if (!fPortRx[i] || !fPortTx[i]) {
            IOLog("IOVirtIOSerial: failed to allocate buffers for port %u\n", i);
            return false;
        }
        bzero(fPortRx[i]->getBytesNoCopy(), kBufferSize);
        bzero(fPortTx[i]->getBytesNoCopy(), kBufferSize);
    }

    if (!postControlRx()) return false;
    fTransport.setDriverOk();
    // Make the control receive buffer visible before telling the host that
    // the guest is ready to receive PORT_ADD and other control messages.
    fTransport.notify(&fCtrlRxQ);
    // sendControl() requires the transport to be marked online. The workloop
    // is installed below, before any control packets can be consumed.
    fOnline = true;
    // DEVICE_READY uses the reserved BAD_ID value, not a real port ID.
    if (!sendControl(0xffffffffU, kConsoleDeviceReady, 1)) {
        IOLog("IOVirtIOSerial: failed to announce DEVICE_READY\n");
        return false;
    }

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

bool IOVirtIOSerial::postPortRx(uint16_t portId)
{
    if (portId >= fMaxPorts || fPortRxPosted[portId]) return false;
    VirtIOChainEntry e = { fPortRx[portId]->getPhysicalAddress(), kBufferSize, true, false };
    int id = fTransport.addDescChainFree(&fPortRxQ[portId], &e, 1);
    if (id < 0) return false;
    fPortRxPosted[portId] = true;
    fTransport.notify(&fPortRxQ[portId]);
    return true;
}

bool IOVirtIOSerial::sendControl(uint32_t portId, uint16_t event, uint16_t value)
{
    if (!fOnline) return false;
    IOLockLock(fTxLock);
    ConsoleControl *msg = (ConsoleControl *)fCtrlTx->getBytesNoCopy();
    msg->id = OSSwapHostToLittleInt32(portId);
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

bool IOVirtIOSerial::sendPortData(uint16_t portId, const void *bytes, size_t length)
{
    if (!fOnline || !fChannelNamed || portId >= fMaxPorts ||
        !fPortAdded[portId] || length == 0 || length > kBufferSize)
        return false;
    IOLockLock(fTxLock);
    bcopy(bytes, fPortTx[portId]->getBytesNoCopy(), length);
    VirtIOChainEntry e = { fPortTx[portId]->getPhysicalAddress(), (uint32_t)length, false, false };
    int head = fTransport.addDescChainFree(&fPortTxQ[portId], &e, 1);
    bool ok = head >= 0;
    if (ok) {
        fTransport.notify(&fPortTxQ[portId]);
        uint16_t completed = 0;
        ok = fTransport.pollForCompletion(&fPortTxQ[portId], 1000, 0, &completed);
        if (ok) fTransport.freeDescChain(&fPortTxQ[portId], completed);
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
    uint32_t length = 0; uint16_t descId = 0;
    while (fTransport.pollForCompletion(&fCtrlRxQ, 0, &length, &descId)) {
        // QEMU may respond immediately to PORT_READY with PORT_NAME. Return
        // the completed control-RX descriptor before sending that response,
        // otherwise the host can find no receive buffer and drop the message.
        // Preserve the packet first because reposting reuses fCtrlRx.
        uint8_t packet[kControlSize];
        uint32_t packetLength = MIN(length, (uint32_t)kControlSize);
        if (packetLength)
            bcopy(fCtrlRx->getBytesNoCopy(), packet, packetLength);

        fTransport.freeDescChain(&fCtrlRxQ, descId);
        if (!postControlRx()) { fOnline = false; return; }
        fTransport.notify(&fCtrlRxQ);

        if (packetLength >= sizeof(ConsoleControl)) {
            const uint8_t *raw = packet;
            const ConsoleControl *msg = (const ConsoleControl *)raw;
            const uint32_t portId = OSSwapLittleToHostInt32(msg->id);
            const uint16_t event = OSSwapLittleToHostInt16(msg->event);
            const uint16_t value = OSSwapLittleToHostInt16(msg->value);

            if (event == kConsolePortAdd) {
                if (portId < fMaxPorts) {
                    if (!fPortAdded[portId]) {
                        fPortAdded[portId] = true;
                        // A removed port may still have its single RX
                        // descriptor queued; reuse it when the host re-adds
                        // the same port ID instead of posting a duplicate.
                        if (fPortRxPosted[portId] || postPortRx((uint16_t)portId)) {
                            IOLog("IOVirtIOSerial: added port id=%u\\n", portId);
                            sendControl(portId, kConsolePortReady, 1);
                        } else {
                            fPortAdded[portId] = false;
                            sendControl(portId, kConsolePortReady, 0);
                        }
                    } else {
                        sendControl(portId, kConsolePortReady, 1);
                    }
                } else {
                    IOLog("IOVirtIOSerial: out-of-range PORT_ADD id=%u max=%u\\n", portId, fMaxPorts);
                    sendControl(portId, kConsolePortReady, 0);
                }
            } else if (event == kConsolePortName && portId < fMaxPorts &&
                       packetLength > sizeof(ConsoleControl) && fPortAdded[portId]) {
                const char *name = (const char *)(raw + sizeof(ConsoleControl));
                size_t n = packetLength - sizeof(ConsoleControl);
                const size_t wanted = sizeof("com.redhat.spice.0") - 1;
                if (n >= wanted && !strncmp(name, "com.redhat.spice.0", wanted) &&
                    (n == wanted || name[wanted] == '\\0')) {
                    fPortId = (uint16_t)portId;
                    fChannelNamed = true;
                    IOLog("IOVirtIOSerial: found SPICE port id=%u\\n", fPortId);
                    registerDeviceNode();
                } else {
                    IOLog("IOVirtIOSerial: port %u name=%.*s\\n", portId,
                          (int)MIN(n, (size_t)64), name);
                }
            } else if (event == kConsolePortOpen && portId == fPortId && fChannelNamed) {
                fHostOpen = value != 0;
                IOLog("IOVirtIOSerial: SPICE port %s\\n", fHostOpen ? "opened" : "closed");
            } else if (event == kConsolePortRemove && portId < fMaxPorts) {
                if (portId == fPortId) {
                    fHostOpen = false; fChannelNamed = false;
                    unregisterDeviceNode();
                    IOLog("IOVirtIOSerial: SPICE port removed\\n");
                }
                fPortAdded[portId] = false;
                // Keep the RX descriptor ownership state: an outstanding
                // descriptor cannot be reclaimed until its used-ring entry arrives.
            }
        }
    }
}

void IOVirtIOSerial::pollPort()
{
    if (!fChannelNamed || fPortId >= fMaxPorts || !fPortRxPosted[fPortId]) return;
    const uint16_t portId = fPortId;
    uint32_t length = 0; uint16_t descId = 0;
    while (fTransport.pollForCompletion(&fPortRxQ[portId], 0, &length, &descId)) {
        if (length && length <= kBufferSize)
            appendReceived((const uint8_t *)fPortRx[portId]->getBytesNoCopy(), length);
        fTransport.freeDescChain(&fPortRxQ[portId], descId);
        fPortRxPosted[portId] = false;
        if (!postPortRx(portId)) { fOnline = false; return; }
    }
}

void IOVirtIOSerial::openPort()
{
    fUserOpen = true;
    if (fChannelNamed) sendControl(fPortId, kConsolePortOpen, 1);
}

void IOVirtIOSerial::closePort()
{
    fUserOpen = false;
    if (fChannelNamed) sendControl(fPortId, kConsolePortOpen, 0);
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
        if (!sendPortData(fPortId, buffer, n)) return EIO;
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
    for (unsigned i = 0; i < kMaxPorts; i++) {
        if (fPortRx[i]) { fPortRx[i]->release(); fPortRx[i] = 0; }
        if (fPortTx[i]) { fPortTx[i]->release(); fPortTx[i] = 0; }
        fTransport.freeQueue(&fPortRxQ[i]);
        fTransport.freeQueue(&fPortTxQ[i]);
    }
    fTransport.freeQueue(&fCtrlRxQ); fTransport.freeQueue(&fCtrlTxQ);
    fTransport.detach();
    if (fTimer) { fTimer->release(); fTimer = 0; }
    if (fRingLock) { IOLockFree(fRingLock); fRingLock = 0; }
    if (fTxLock) { IOLockFree(fTxLock); fTxLock = 0; }
    if (fPCI) { fPCI->close(this); fPCI->release(); fPCI = 0; }
    super::free();
}
