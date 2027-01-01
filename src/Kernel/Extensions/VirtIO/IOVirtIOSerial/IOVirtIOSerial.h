/*
 * IOVirtIOSerial.h - Generic VirtIO multiport console.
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

struct VirtIOSerialPort {
    char name[128];
    uint8_t *rxRing;
    uint32_t rxHead, rxTail;
    IOLock *ringLock;
    struct selinfo selInfo;
    void *devNode;
    void *nameNode;
    bool added, named, rxPosted, hostOpen, guestOpen;
};

class IOVirtIOSerial : public IOService {
    OSDeclareDefaultStructors(IOVirtIOSerial)
public:
    bool init(OSDictionary *properties = 0) override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    bool isOnline() const { return fOnline; }
private:
    enum { kBufferSize = 4096, kControlSize = 128, kMaxPorts = 31, kRxCapacity = 65536 };
    IOPCIDevice *fPCI;
    IOVirtIOTransport fTransport;
    VirtQueue fCtrlRxQ, fCtrlTxQ;
    VirtQueue fPortRxQ[kMaxPorts], fPortTxQ[kMaxPorts];
    IOBufferMemoryDescriptor *fCtrlRx, *fCtrlTx;
    IOBufferMemoryDescriptor *fPortRx[kMaxPorts], *fPortTx[kMaxPorts];
    VirtIOSerialPort fPorts[kMaxPorts];
    IOWorkLoop *fWorkLoop;
    IOTimerEventSource *fTimer;
    IOLock *fTxLock;
    uint16_t fCtrlRxDesc;
    uint32_t fMaxPorts;
    bool fOnline;
    int fMajor;
    bool postControlRx();
    bool postPortRx(uint16_t portId);
    bool sendControl(uint32_t portId, uint16_t event, uint16_t value);
    bool sendPortData(uint16_t portId, const void *bytes, size_t length);
    void pollQueues();
    void pollControl();
    void pollPorts();
    void appendReceived(uint16_t portId, const uint8_t *bytes, size_t length);
    bool publishPort(uint16_t portId);
    void unpublishPort(uint16_t portId);
public:
    // Character-device entry points; the cdevsw callbacks dispatch by minor number.
    int readData(uint16_t portId, struct uio *uio, int flags);
    int writeData(uint16_t portId, struct uio *uio);
    void openPort(uint16_t portId);
    void closePort(uint16_t portId);
    bool hasReceivedData(uint16_t portId);
    void recordSelect(uint16_t portId, struct proc *p, void *wql);
    static void timerAction(OSObject *owner, IOTimerEventSource *sender);
};
