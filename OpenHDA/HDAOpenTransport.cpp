//
//  HDAOpenTransport.cpp
//  OpenHDA
//

#include "HDAOpenTransport.hpp"
#include <libkern/OSByteOrder.h>
#include <libkern/OSAtomic.h>

namespace OpenHDA {

static constexpr uint32_t kCorbEntries   = 256;
static constexpr uint32_t kRirbEntries   = 256;
static constexpr uint32_t kCorbRirbBytes = 4096; // CORB @ +0 (1024B), RIRB @ +2048 (2048B)
static constexpr uint32_t kRirbOffset    = 2048;

HDAOpenTransport::~HDAOpenTransport() {
    release();
}

uint8_t HDAOpenTransport::read8(uint32_t off) const {
    return mRegs ? *reinterpret_cast<const volatile uint8_t *>(mRegs + off) : 0;
}

uint16_t HDAOpenTransport::read16(uint32_t off) const {
    if (!mRegs) return 0;
    const uint16_t raw = *reinterpret_cast<const volatile uint16_t *>(mRegs + off);
    return OSSwapLittleToHostInt16(raw);
}

uint32_t HDAOpenTransport::read32(uint32_t off) const {
    if (!mRegs) return 0;
    const uint32_t raw = *reinterpret_cast<const volatile uint32_t *>(mRegs + off);
    return OSSwapLittleToHostInt32(raw);
}

void HDAOpenTransport::write8(uint32_t off, uint8_t val) {
    if (mRegs) {
        *(mRegs + off) = val;
        OSSynchronizeIO();
    }
}

void HDAOpenTransport::write16(uint32_t off, uint16_t val) {
    if (mRegs) {
        *reinterpret_cast<volatile uint16_t *>(mRegs + off) = OSSwapHostToLittleInt16(val);
        OSSynchronizeIO();
    }
}

void HDAOpenTransport::write32(uint32_t off, uint32_t val) {
    if (mRegs) {
        *reinterpret_cast<volatile uint32_t *>(mRegs + off) = OSSwapHostToLittleInt32(val);
        OSSynchronizeIO();
    }
}

bool HDAOpenTransport::init(OSObject *owner, IOInterruptEventSource::Action intrAction, IOPCIDevice *pci, IOWorkLoop *workLoop, bool debugLog) {
    if (!owner || !intrAction || !pci || !workLoop) return false;
    mOwner    = owner;
    mPci      = pci;
    mWorkLoop = workLoop;
    mDebugLog = debugLog;

    mPci->setMemoryEnable(true);
    mPci->setBusMasterEnable(true);

    // Intel PCH HDAS quirk: force TC0 (snooped DMA) via PCI config TCSEL (0x44)
    const uint16_t pciVendor = mPci->configRead16(kIOPCIConfigVendorID);
    if (pciVendor == 0x8086) {
        uint8_t tcsel = mPci->configRead8(0x44);
        mPci->configWrite8(0x44, static_cast<uint8_t>(tcsel & 0xF8u));
    }

    mBar0Map = mPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!mBar0Map) {
        IOLog("OpenHDA: failed to map BAR0\n");
        return false;
    }
    mRegs = reinterpret_cast<volatile uint8_t *>(mBar0Map->getVirtualAddress());

    const uint16_t gcap = read16(HDA_REG_GCAP);
    mNumInStreams  = static_cast<uint8_t>((gcap >> 8) & 0x0Fu);
    mNumOutStreams = static_cast<uint8_t>((gcap >> 12) & 0x0Fu);
    mDmaMask       = (gcap & 0x0001u) ? 0xFFFFFFFFFFFFFFFFULL : 0xFFFFFFFFULL;

    IOLog("OpenHDA: HDA controller v%u.%u GCAP=0x%04X (ISS=%u OSS=%u 64bit=%u)\n",
          read8(HDA_REG_VMAJ), read8(HDA_REG_VMIN), gcap,
          mNumInStreams, mNumOutStreams, (gcap & 1u));

    mVerbLock = IOLockAlloc();
    if (!mVerbLock) return false;

    // Allocate 1 contiguous page for CORB + RIRB
    mCorbRirbMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kCorbRirbBytes,
        mDmaMask
    );
    if (!mCorbRirbMem || mCorbRirbMem->prepare() != kIOReturnSuccess) {
        IOLog("OpenHDA: failed to allocate CORB/RIRB DMA page\n");
        return false;
    }
    bzero(mCorbRirbMem->getBytesNoCopy(), kCorbRirbBytes);

    IOByteCount segLen = 0;
    const IOPhysicalAddress basePhys = mCorbRirbMem->getPhysicalSegment(0, &segLen);
    if (!basePhys || segLen < kCorbRirbBytes) {
        IOLog("OpenHDA: CORB/RIRB physical segment invalid\n");
        return false;
    }
    auto *baseVirt = reinterpret_cast<uint8_t *>(mCorbRirbMem->getBytesNoCopy());
    mCorbVirt = reinterpret_cast<uint32_t *>(baseVirt);
    mRirbVirt = reinterpret_cast<uint64_t *>(baseVirt + kRirbOffset);
    mCorbPhys = static_cast<uint64_t>(basePhys);
    mRirbPhys = static_cast<uint64_t>(basePhys + kRirbOffset);

    if (!resetController()) {
        return false;
    }

    // Prefer MSI interrupt when available, fall back to legacy INTx index 0
    int intrIndex = 0;
    for (int idx = 0; idx < 8; ++idx) {
        int type = 0;
        if (mPci->getInterruptType(idx, &type) != kIOReturnSuccess) break;
        if (type & kIOInterruptTypePCIMessaged) {
            intrIndex = idx;
            break;
        }
    }

    mIntrSource = IOInterruptEventSource::interruptEventSource(
        owner,
        intrAction,
        mPci,
        intrIndex
    );
    if (mIntrSource && mWorkLoop->addEventSource(mIntrSource) == kIOReturnSuccess) {
        mIntrSource->enable();
        write32(HDA_REG_INTCTL, HDA_INT_GIE | HDA_INT_CIE);
    } else {
        IOLog("OpenHDA: warning: IRQ registration failed (falling back to polling)\n");
    }

    return true;
}

void HDAOpenTransport::release() {
    stopController();

    if (mIntrSource) {
        mIntrSource->disable();
        if (mWorkLoop) mWorkLoop->removeEventSource(mIntrSource);
        mIntrSource->release();
        mIntrSource = nullptr;
    }
    if (mCorbRirbMem) {
        mCorbRirbMem->complete();
        mCorbRirbMem->release();
        mCorbRirbMem = nullptr;
    }
    if (mVerbLock) {
        IOLockFree(mVerbLock);
        mVerbLock = nullptr;
    }
    if (mBar0Map) {
        mBar0Map->release();
        mBar0Map = nullptr;
    }
    mRegs     = nullptr;
    mOwner    = nullptr;
    mPci      = nullptr;
    mWorkLoop = nullptr;
}

bool HDAOpenTransport::resetController() {
    stopCorbRirb();
    write32(HDA_REG_INTCTL, 0);

    // Enter reset (CRST = 0)
    write32(HDA_REG_GCTL, read32(HDA_REG_GCTL) & ~HDA_GCTL_CRST);
    for (int i = 0; i < 500; ++i) {
        if ((read32(HDA_REG_GCTL) & HDA_GCTL_CRST) == 0) break;
        IODelay(100);
    }

    // Clear STATESTS before exiting reset
    write16(HDA_REG_STATESTS, 0x7FFFu);

    // Exit reset (CRST = 1)
    write32(HDA_REG_GCTL, read32(HDA_REG_GCTL) | HDA_GCTL_CRST);
    bool ready = false;
    for (int i = 0; i < 500; ++i) {
        if (read32(HDA_REG_GCTL) & HDA_GCTL_CRST) {
            ready = true;
            break;
        }
        IODelay(100);
    }
    if (!ready) {
        IOLog("OpenHDA: controller reset timeout\n");
        return false;
    }

    // Wait >= 521us per HDA spec §4.3 for codecs to report presence
    IOSleep(2);
    mCodecMask = static_cast<uint16_t>(read16(HDA_REG_STATESTS) & 0x7FFFu);
    write16(HDA_REG_STATESTS, mCodecMask);

    if (!initCorbRirb()) {
        return false;
    }

    // Enable unsolicited responses (jack sense)
    write32(HDA_REG_GCTL, read32(HDA_REG_GCTL) | HDA_GCTL_UNSOL);
    return true;
}

void HDAOpenTransport::stopController() {
    if (!mRegs) return;
    write32(HDA_REG_INTCTL, 0);
    stopCorbRirb();
}

bool HDAOpenTransport::resumeController() {
    if (!mRegs) return false;
    if (!resetController()) return false;
    write32(HDA_REG_INTCTL, HDA_INT_GIE | HDA_INT_CIE | mActiveStreamMask);
    return true;
}

bool HDAOpenTransport::initCorbRirb() {
    stopCorbRirb();

    // Select 256-entry CORB/RIRB (size code 0x02)
    write8(HDA_REG_CORBSIZE, 0x02);
    write8(HDA_REG_RIRBSIZE, 0x02);

    write32(HDA_REG_CORBLBASE, static_cast<uint32_t>(mCorbPhys & 0xFFFFFFFFULL));
    write32(HDA_REG_CORBUBASE, static_cast<uint32_t>(mCorbPhys >> 32));
    write32(HDA_REG_RIRBLBASE, static_cast<uint32_t>(mRirbPhys & 0xFFFFFFFFULL));
    write32(HDA_REG_RIRBUBASE, static_cast<uint32_t>(mRirbPhys >> 32));

    // Reset CORBRP (bit 15 = 1, then 0)
    write16(HDA_REG_CORBRP, 0x8000);
    for (int i = 0; i < 100; ++i) {
        if (read16(HDA_REG_CORBRP) & 0x8000) break;
        IODelay(20);
    }
    write16(HDA_REG_CORBRP, 0x0000);
    for (int i = 0; i < 100; ++i) {
        if ((read16(HDA_REG_CORBRP) & 0x8000) == 0) break;
        IODelay(20);
    }
    write16(HDA_REG_CORBWP, 0);
    mCorbWp = 0;

    // Reset RIRBWP (bit 15 = 1)
    write16(HDA_REG_RIRBWP, 0x8000);
    mRirbRp = 0;

    write16(HDA_REG_RINTCNT, 1);
    write8(HDA_REG_CORBSTS, 0x01);
    write8(HDA_REG_RIRBSTS, 0x05);

    write8(HDA_REG_CORBCTL, HDA_CORBCTL_RUN);
    write8(HDA_REG_RIRBCTL, HDA_RIRBCTL_DMAEN | HDA_RIRBCTL_INT);
    return true;
}

void HDAOpenTransport::stopCorbRirb() {
    if (!mRegs) return;
    write8(HDA_REG_CORBCTL, 0);
    write8(HDA_REG_RIRBCTL, 0);
    for (int i = 0; i < 100; ++i) {
        if ((read8(HDA_REG_CORBCTL) & HDA_CORBCTL_RUN) == 0 &&
            (read8(HDA_REG_RIRBCTL) & HDA_RIRBCTL_DMAEN) == 0) {
            break;
        }
        IODelay(20);
    }
}

bool HDAOpenTransport::sendVerb(uint8_t cad, uint8_t nid, uint32_t verb, uint32_t param, uint32_t *outResp) {
    if (!mRegs || !mCorbVirt || !mRirbVirt || !mVerbLock) return false;

    const uint32_t cmd = hdaMakeVerb(cad, nid, verb, param);
    struct DeferredUnsol { uint8_t cad; uint8_t tag; };
    DeferredUnsol deferred[8];
    uint32_t deferredCount = 0;

    bool ok = false;
    uint32_t respVal = 0;

    IOLockLock(mVerbLock);

    mCorbWp = static_cast<uint16_t>((mCorbWp + 1) % kCorbEntries);
    mCorbVirt[mCorbWp] = OSSwapHostToLittleInt32(cmd);
    OSSynchronizeIO();
    write16(HDA_REG_CORBWP, mCorbWp);

    // Poll RIRB up to 20ms for matching solicited response
    for (int iter = 0; iter < 2000; ++iter) {
        const uint16_t wp = static_cast<uint16_t>(read16(HDA_REG_RIRBWP) & 0xFFu);
        while (mRirbRp != wp) {
            mRirbRp = static_cast<uint16_t>((mRirbRp + 1) % kRirbEntries);
            const uint64_t raw = OSSwapLittleToHostInt64(mRirbVirt[mRirbRp]);
            const uint32_t resp   = static_cast<uint32_t>(raw & 0xFFFFFFFFULL);
            const uint32_t respEx = static_cast<uint32_t>(raw >> 32);

            if (respEx & 0x10u) {
                if (deferredCount < 8) {
                    deferred[deferredCount].cad = static_cast<uint8_t>(respEx & 0x0Fu);
                    deferred[deferredCount].tag = static_cast<uint8_t>((resp >> 26) & 0x3Fu);
                    ++deferredCount;
                }
                continue;
            }
            respVal = resp;
            ok = true;
            break;
        }
        if (ok) break;
        IODelay(10);
    }

    write8(HDA_REG_RIRBSTS, HDA_RIRBSTS_INT);
    IOLockUnlock(mVerbLock);

    // Dispatch any unsolicited events AFTER unlocking mVerbLock to prevent recursive lock deadlock
    if (mUnsolCb && deferredCount > 0) {
        for (uint32_t i = 0; i < deferredCount; ++i) {
            mUnsolCb(mCbCtx, deferred[i].cad, deferred[i].tag);
        }
    }

    if (mDebugLog && !ok) {
        IOLog("OpenHDA: verb timeout cad=%u nid=0x%02X verb=0x%03X param=0x%04X\n",
              cad, nid, verb, param);
    }
    if (outResp) *outResp = respVal;
    return ok;
}

void HDAOpenTransport::setCallbacks(void *ctx, UnsolCallback unsolCb, StreamWrapCallback wrapCb) {
    mCbCtx   = ctx;
    mUnsolCb = unsolCb;
    mWrapCb  = wrapCb;
}

void HDAOpenTransport::drainRirbUnsolicited() {
    if (!mRegs || !mRirbVirt || !mVerbLock) return;

    struct UnsolItem { uint8_t cad; uint8_t tag; };
    UnsolItem pending[16];
    uint32_t count = 0;

    IOLockLock(mVerbLock);
    const uint16_t wp = static_cast<uint16_t>(read16(HDA_REG_RIRBWP) & 0xFFu);
    while (mRirbRp != wp) {
        mRirbRp = static_cast<uint16_t>((mRirbRp + 1) % kRirbEntries);
        const uint64_t raw = OSSwapLittleToHostInt64(mRirbVirt[mRirbRp]);
        const uint32_t resp   = static_cast<uint32_t>(raw & 0xFFFFFFFFULL);
        const uint32_t respEx = static_cast<uint32_t>(raw >> 32);
        if ((respEx & 0x10u) && count < 16) {
            pending[count].cad = static_cast<uint8_t>(respEx & 0x0Fu);
            pending[count].tag = static_cast<uint8_t>((resp >> 26) & 0x3Fu);
            ++count;
        }
    }
    write8(HDA_REG_RIRBSTS, HDA_RIRBSTS_INT);
    IOLockUnlock(mVerbLock);

    if (mUnsolCb) {
        for (uint32_t i = 0; i < count; ++i) {
            mUnsolCb(mCbCtx, pending[i].cad, pending[i].tag);
        }
    }
}

void HDAOpenTransport::handleInterrupt() {
    if (!mRegs) return;
    const uint32_t intsts = read32(HDA_REG_INTSTS);
    if ((intsts & HDA_INT_GIE) == 0) return;

    if (intsts & HDA_INT_CIE) {
        const uint8_t rsts = read8(HDA_REG_RIRBSTS);
        if (rsts & HDA_RIRBSTS_INT) {
            drainRirbUnsolicited();
        }
    }

    uint32_t streamBits = intsts & mActiveStreamMask;
    for (uint8_t sd = 0; streamBits != 0 && sd < 30; ++sd) {
        const uint32_t bit = (1u << sd);
        if ((streamBits & bit) == 0) continue;
        streamBits &= ~bit;
        const uint32_t base = hdaStreamBase(sd);
        const uint8_t sts = read8(base + HDA_SD_STS);
        write8(base + HDA_SD_STS, HDA_SD_STS_CLEAR);
        if (sts & (HDA_SD_STS_FIFOE | HDA_SD_STS_DESE)) {
            ++mStreamErrorCount;
            if (mOwner) {
                char ebuf[96];
                snprintf(ebuf, sizeof(ebuf), "sd=%u sts=0x%02X errors=%u",
                         static_cast<unsigned>(sd), static_cast<unsigned>(sts),
                         static_cast<unsigned>(mStreamErrorCount));
                reinterpret_cast<IOService *>(mOwner)->setProperty("OpenHDADiagStreamError", ebuf);
            }
        }
        if ((sts & HDA_SD_STS_BCIS) && mWrapCb) {
            mWrapCb(mCbCtx, sd);
        }
    }
}

bool HDAOpenTransport::allocStream(bool isInput, uint8_t slotOrdinal, uint32_t maxBufferBytes, HDAStreamDMA &outStream) {
    outStream = HDAStreamDMA{};
    outStream.isInput = isInput;

    if (isInput) {
        if (slotOrdinal >= mNumInStreams) return false;
        outStream.streamIndex = slotOrdinal;
        outStream.streamTag   = static_cast<uint8_t>(2u + slotOrdinal * 2u); // 2, 4, ...
    } else {
        if (slotOrdinal >= mNumOutStreams) return false;
        outStream.streamIndex = static_cast<uint8_t>(mNumInStreams + slotOrdinal);
        outStream.streamTag   = static_cast<uint8_t>(1u + slotOrdinal * 2u); // 1, 3, ...
    }
    mActiveStreamMask |= (1u << outStream.streamIndex);

    // Round up to 4096-byte page boundary
    const uint32_t allocBytes = (maxBufferBytes + 4095u) & ~4095u;

    outStream.ringDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        allocBytes,
        mDmaMask
    );
    if (!outStream.ringDesc || outStream.ringDesc->prepare() != kIOReturnSuccess) {
        freeStream(outStream);
        return false;
    }
    bzero(outStream.ringDesc->getBytesNoCopy(), allocBytes);

    IOByteCount segLen = 0;
    const IOPhysicalAddress ringPhys = outStream.ringDesc->getPhysicalSegment(0, &segLen);
    if (!ringPhys || segLen < allocBytes) {
        IOLog("OpenHDA: ring DMA buffer not single contiguous segment\n");
        freeStream(outStream);
        return false;
    }
    outStream.ringVirt     = outStream.ringDesc->getBytesNoCopy();
    outStream.ringPhys     = static_cast<uint64_t>(ringPhys);
    outStream.ringCapacity = allocBytes;

    // 1 page for BDL (128-byte aligned by page alignment)
    outStream.bdlDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        4096,
        mDmaMask
    );
    if (!outStream.bdlDesc || outStream.bdlDesc->prepare() != kIOReturnSuccess) {
        freeStream(outStream);
        return false;
    }
    bzero(outStream.bdlDesc->getBytesNoCopy(), 4096);
    const IOPhysicalAddress bdlPhys = outStream.bdlDesc->getPhysicalSegment(0, &segLen);
    if (!bdlPhys) {
        freeStream(outStream);
        return false;
    }
    outStream.bdlVirt = reinterpret_cast<HDABdlEntry *>(outStream.bdlDesc->getBytesNoCopy());
    outStream.bdlPhys = static_cast<uint64_t>(bdlPhys);
    return true;
}

void HDAOpenTransport::freeStream(HDAStreamDMA &stream) {
    stopStream(stream);
    if (stream.ringDesc || stream.bdlDesc) {
        mActiveStreamMask &= ~(1u << stream.streamIndex);
    }
    if (stream.bdlDesc) {
        stream.bdlDesc->complete();
        stream.bdlDesc->release();
        stream.bdlDesc = nullptr;
    }
    if (stream.ringDesc) {
        stream.ringDesc->complete();
        stream.ringDesc->release();
        stream.ringDesc = nullptr;
    }
    stream.ringVirt = nullptr;
    stream.bdlVirt  = nullptr;
}

bool HDAOpenTransport::configureStream(HDAStreamDMA &stream, uint32_t cyclicBytes, uint16_t formatWord) {
    if (!mRegs || !stream.bdlVirt || cyclicBytes == 0 || cyclicBytes > stream.ringCapacity) {
        return false;
    }
    const uint32_t base = hdaStreamBase(stream.streamIndex);

    // Stop & reset stream descriptor
    write32(base + HDA_SD_CTL, 0);
    for (int i = 0; i < 200; ++i) {
        if ((read32(base + HDA_SD_CTL) & HDA_SD_CTL_RUN) == 0) break;
        IODelay(20);
    }

    write32(base + HDA_SD_CTL, HDA_SD_CTL_SRST);
    for (int i = 0; i < 200; ++i) {
        if (read32(base + HDA_SD_CTL) & HDA_SD_CTL_SRST) break;
        IODelay(20);
    }
    write32(base + HDA_SD_CTL, 0);
    for (int i = 0; i < 200; ++i) {
        if ((read32(base + HDA_SD_CTL) & HDA_SD_CTL_SRST) == 0) break;
        IODelay(20);
    }

    // Build BDL: split cyclicBytes into kBdlEntryCount chunks; IOC only on last entry (exact loop wrap!)
    const uint32_t chunk = cyclicBytes / kBdlEntryCount;
    for (uint32_t i = 0; i < kBdlEntryCount; ++i) {
        const uint32_t len = (i == kBdlEntryCount - 1) ? (cyclicBytes - chunk * i) : chunk;
        stream.bdlVirt[i].address = OSSwapHostToLittleInt64(stream.ringPhys + static_cast<uint64_t>(chunk) * i);
        stream.bdlVirt[i].length  = OSSwapHostToLittleInt32(len);
        stream.bdlVirt[i].ioc     = OSSwapHostToLittleInt32((i == kBdlEntryCount - 1) ? 1u : 0u);
    }
    OSSynchronizeIO();

    stream.activeBytes = cyclicBytes;
    write8(base + HDA_SD_STS, HDA_SD_STS_CLEAR);
    write32(base + HDA_SD_CBL, cyclicBytes);
    write16(base + HDA_SD_LVI, static_cast<uint16_t>(kBdlEntryCount - 1));
    write16(base + HDA_SD_FMT, formatWord);
    write32(base + HDA_SD_BDPL, static_cast<uint32_t>(stream.bdlPhys & 0xFFFFFFFFULL));
    write32(base + HDA_SD_BDPU, static_cast<uint32_t>(stream.bdlPhys >> 32));

    // Enable interrupt bit for this stream in INTCTL
    write32(HDA_REG_INTCTL, read32(HDA_REG_INTCTL) | (1u << stream.streamIndex));
    return true;
}

bool HDAOpenTransport::startStream(HDAStreamDMA &stream) {
    if (!mRegs) return false;
    const uint32_t base = hdaStreamBase(stream.streamIndex);
    write8(base + HDA_SD_STS, HDA_SD_STS_CLEAR);
    const uint32_t ctl =
        (static_cast<uint32_t>(stream.streamTag & 0x0Fu) << HDA_SD_CTL_STRM_SHIFT) |
        HDA_SD_CTL_IOCE | HDA_SD_CTL_FEIE | HDA_SD_CTL_DEIE | HDA_SD_CTL_RUN;
    write32(base + HDA_SD_CTL, ctl);
    stream.active = true;
    return true;
}

void HDAOpenTransport::stopStream(HDAStreamDMA &stream) {
    if (!mRegs) return;
    const uint32_t base = hdaStreamBase(stream.streamIndex);
    write32(base + HDA_SD_CTL, read32(base + HDA_SD_CTL) & ~(HDA_SD_CTL_RUN | HDA_SD_CTL_IOCE));
    for (int i = 0; i < 200; ++i) {
        if ((read32(base + HDA_SD_CTL) & HDA_SD_CTL_RUN) == 0) break;
        IODelay(20);
    }
    write8(base + HDA_SD_STS, HDA_SD_STS_CLEAR);
    stream.active = false;
}

uint32_t HDAOpenTransport::getStreamLPIB(const HDAStreamDMA &stream) const {
    if (!mRegs || !stream.active) return 0;
    return read32(hdaStreamBase(stream.streamIndex) + HDA_SD_LPIB);
}

} // namespace OpenHDA
