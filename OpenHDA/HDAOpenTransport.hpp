//
//  HDAOpenTransport.hpp
//  OpenHDA
//
//  Minimal hardware transport layer: BAR0 MMIO, CORB/RIRB verb bus,
//  contiguous BDL-DMA ring buffers, and PCI MSI/Legacy IRQ dispatch.
//

#ifndef OPENHDA_TRANSPORT_HPP
#define OPENHDA_TRANSPORT_HPP

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>
#include "HDARegs.hpp"

namespace OpenHDA {

struct HDABdlEntry {
    uint64_t address;
    uint32_t length;
    uint32_t ioc; // bit 0 = Interrupt on Completion
} __attribute__((packed));

struct HDAStreamDMA {
    bool                        active       = false;
    bool                        isInput      = false;
    uint8_t                     streamIndex  = 0;    // hardware SD index
    uint8_t                     streamTag    = 1;    // 1..15
    IOBufferMemoryDescriptor   *ringDesc     = nullptr;
    IOBufferMemoryDescriptor   *bdlDesc      = nullptr;
    void                       *ringVirt     = nullptr;
    uint64_t                    ringPhys     = 0;
    uint32_t                    ringCapacity = 0;    // allocated bytes (max frame size)
    uint32_t                    activeBytes  = 0;    // current cyclic buffer length (CBL)
    HDABdlEntry                *bdlVirt      = nullptr;
    uint64_t                    bdlPhys      = 0;
};

using UnsolCallback      = void (*)(void *ctx, uint8_t cad, uint8_t tag);
using StreamWrapCallback = void (*)(void *ctx, uint8_t streamIndex);

class HDAOpenTransport {
public:
    static constexpr uint32_t kBdlEntryCount = 4;

    HDAOpenTransport() = default;
    ~HDAOpenTransport();

    // Lifecycle
    bool init(OSObject *owner, IOInterruptEventSource::Action intrAction, IOPCIDevice *pci, IOWorkLoop *workLoop, bool debugLog = false);
    void release();

    // Controller reset & power transitions
    bool resetController();
    void stopController();
    bool resumeController();

    // Codec discovery & verb bus
    uint16_t getCodecMask() const { return mCodecMask; }
    bool     sendVerb(uint8_t cad, uint8_t nid, uint32_t verb, uint32_t param, uint32_t *outResp = nullptr);

    // Called from owner's IOInterruptEventSource trampoline
    void handleInterrupt();

    // Callbacks (invoked on IOWorkLoop)
    void setCallbacks(void *ctx, UnsolCallback unsolCb, StreamWrapCallback wrapCb);

    // Zero-copy DMA Ring management
    bool     allocStream(bool isInput, uint8_t slotOrdinal, uint32_t maxBufferBytes, HDAStreamDMA &outStream);
    void     freeStream(HDAStreamDMA &stream);
    bool     configureStream(HDAStreamDMA &stream, uint32_t cyclicBytes, uint16_t formatWord);
    bool     startStream(HDAStreamDMA &stream);
    void     stopStream(HDAStreamDMA &stream);
    uint32_t getStreamLPIB(const HDAStreamDMA &stream) const;

    // Raw BAR0 accessors (kept public for geek debugging / quirks)
    uint8_t  read8(uint32_t off) const;
    uint16_t read16(uint32_t off) const;
    uint32_t read32(uint32_t off) const;
    void     write8(uint32_t off, uint8_t val);
    void     write16(uint32_t off, uint16_t val);
    void     write32(uint32_t off, uint32_t val);

    bool     isDebugEnabled() const { return mDebugLog; }

private:
    bool initCorbRirb();
    void stopCorbRirb();
    void drainRirbUnsolicited();


    OSObject                 *mOwner       = nullptr;
    IOPCIDevice              *mPci         = nullptr;
    IOWorkLoop               *mWorkLoop    = nullptr;
    IOMemoryMap              *mBar0Map     = nullptr;
    volatile uint8_t         *mRegs        = nullptr;
    IOInterruptEventSource   *mIntrSource  = nullptr;
    IOLock                   *mVerbLock    = nullptr;

    IOBufferMemoryDescriptor *mCorbRirbMem = nullptr;
    uint32_t                 *mCorbVirt    = nullptr;
    uint64_t                 *mRirbVirt    = nullptr;
    uint64_t                  mCorbPhys    = 0;
    uint64_t                  mRirbPhys    = 0;
    uint16_t                  mCorbWp      = 0;
    uint16_t                  mRirbRp      = 0;

    uint16_t                  mCodecMask   = 0;
    uint8_t                   mNumInStreams  = 0;
    uint8_t                   mNumOutStreams = 0;
    uint64_t                  mDmaMask     = 0xFFFFFFFFULL;

    uint32_t                  mActiveStreamMask = 0;
    uint32_t                  mStreamErrorCount = 0; // FIFOE/DESE events since load

    void                     *mCbCtx       = nullptr;
    UnsolCallback             mUnsolCb     = nullptr;
    StreamWrapCallback        mWrapCb      = nullptr;
    bool                      mDebugLog    = false;
};

} // namespace OpenHDA

#endif // OPENHDA_TRANSPORT_HPP
