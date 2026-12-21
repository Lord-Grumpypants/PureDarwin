/*
 * IOVirtIOSerial.h - VirtIO console port for QEMU's SPICE vdagent channel.
 * SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <sys/select.h>
#include <IOKit/pci/IOPCIDevice.h>
#include "../IOVirtIOFamily/IOVirtIOTransport.h"

struct uio;
struct proc;

class IOVirtIOSerial : public IOService {
    OSDeclareDefaultStructors(IOVirtIOSerial)
public:
    bool init(OSDictionary *properties = 0) override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    int readData(struct uio *uio, int flags);
    int writeData(struct uio *uio);
    bool isOnline() const { return fOnline; }
    void openPort();
    void closePort();
    bool hasReceivedData();
    void recordSelect(struct proc *p, void *wql);
private:
    enum { kRxCapacity = 65536, kBufferSize = 4096, kControlSize = 128 };
    IOPCIDevice *fPCI;
    IOVirtIOTransport fTransport;
    VirtQueue fCtrlRxQ, fCtrlTxQ, fPortRxQ, fPortTxQ;
    IOBufferMemoryDescriptor *fCtrlRx, *fCtrlTx, *fPortRx, *fPortTx;
    IOWorkLoop *fWorkLoop;
    IOTimerEventSource *fTimer;
    IOLock *fRingLock, *fTxLock;
    struct selinfo fSelInfo;
    uint8_t fRxRing[kRxCapacity];
    uint32_t fRxHead, fRxTail;
    uint16_t fPortId, fCtrlRxDesc, fPortRxDesc;
    bool fChannelNamed, fHostOpen, fUserOpen, fPortRxPosted, fOnline;
    int fMajor;
    void *fDevNode;
    bool postControlRx();
    bool postPortRx();
    bool sendControl(uint16_t event, uint16_t value);
    bool sendPortData(const void *bytes, size_t length);
    void pollQueues();
    void pollControl();
    void pollPort();
    void appendReceived(const uint8_t *bytes, size_t length);
    bool registerDeviceNode();
    void unregisterDeviceNode();
    static void timerAction(OSObject *owner, IOTimerEventSource *sender);
};
