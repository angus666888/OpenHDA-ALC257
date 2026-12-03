//
//  OpenHDAEngine.cpp
//  OpenHDA
//

#include "OpenHDAEngine.hpp"
#include "OpenHDADspHook.hpp"
#include <IOKit/IOLib.h>
#include <kern/clock.h>

namespace OpenHDA {

static constexpr UInt32 kJackControlSubType = 0x6A61636Bu; // 'jack'

namespace {

// RAII MXCSR guard matching AppleHDAEngine::clipOutputSamples / convertInputSamples:
// masks all SSE FP exceptions and enables FTZ/DAZ (0x9FC0) to prevent denormal stalls.
struct ScopedMxcsrGuard {
    uint32_t saved = 0;
    ScopedMxcsrGuard() {
        __asm__ volatile("stmxcsr %0" : "=m"(saved));
        uint32_t masked = (saved & 0xFFFF803Fu) | 0x9FC0u; // FTZ (bit 15) + DAZ (bit 6) + masked (12:7)
        __asm__ volatile("ldmxcsr %0" :: "m"(masked));
    }
    ~ScopedMxcsrGuard() {
        __asm__ volatile("ldmxcsr %0" :: "m"(saved));
    }
};

} // namespace

bool EngineImpl::configure(HDAOpenTransport *transport, HDACore *core, EndpointKind kind, uint8_t dmaSlotOrdinal) {
    if (!transport || !core) return false;
    mTransport = transport;
    mCore      = core;
    mKind      = kind;
    mDmaSlot   = dmaSlotOrdinal;
    return true;
}

const char *EngineImpl::endpointName() const {
    switch (mKind) {
        case EndpointKind::Speaker:     return "Internal Speakers";
        case EndpointKind::Headphone:   return "External Headphones";
        case EndpointKind::InternalMic: return "Internal Microphone";
        case EndpointKind::ExternalMic: return "External Microphone";
    }
    return "OpenHDA Audio";
}

const char *EngineImpl::localUniqueId() const {
    switch (mKind) {
        case EndpointKind::Speaker:     return "OpenHDA-SPK";
        case EndpointKind::Headphone:   return "OpenHDA-HP";
        case EndpointKind::InternalMic: return "OpenHDA-IMIC";
        case EndpointKind::ExternalMic: return "OpenHDA-EMIC";
    }
    return "OpenHDA-DEV";
}

UInt32 EngineImpl::terminalType() const {
    switch (mKind) {
        case EndpointKind::Speaker:     return 0x0301u; // OUTPUT_SPEAKER
        case EndpointKind::Headphone:   return 0x0302u; // OUTPUT_HEADPHONES
        case EndpointKind::InternalMic: return 0x0201u; // INPUT_MICROPHONE
        case EndpointKind::ExternalMic: return 0x0201u; // INPUT_MICROPHONE
    }
    return 0x0301u;
}

void EngineImpl::recalculateTimingOffsets() {
    if (!mOwner) return;
    // Align with AppleHDAEngine::recalculateEnginesSampleOffset: ~5.3 ms safety offset (>= 256 frames)
    const UInt32 safetyFrames = (mSampleRate >= 88200) ? ((mSampleRate / 187u) & ~15u) : 256u;
    const UInt32 latencyFrames = isInput() ? 256u : 512u;
    IOAudioBridge::engSetSampleOffset(mOwner, safetyFrames < 256u ? 256u : safetyFrames);
    IOAudioBridge::engSetSampleLatency(mOwner, latencyFrames);
}

void EngineImpl::onFree() {
    performAudioEngineStop();
    if (mTransport) {
        mTransport->freeStream(mDma);
    }
    if (mJackCtrl) { mJackCtrl->release(); mJackCtrl = nullptr; }
    if (mStream)   { mStream->release();   mStream   = nullptr; }
    if (mMixBuf)   { IOFree(mMixBuf, mMixBytes); mMixBuf = nullptr; mMixBytes = 0; }
}

bool EngineImpl::initHardware(DynamicAudioEngineObj *owner, IOService *) {
    if (!owner || !mTransport || !mCore) return false;
    mOwner = owner;

    IOAudioBridge::engSetDescription(mOwner, endpointName());
    IOAudioBridge::engSetNumSampleFramesPerBuffer(mOwner, kNumSampleFramesPerBuffer);
    IOAudioBridge::engSetRunEraseHead(mOwner, false);
    IOAudioBridge::engSetClockIsStable(mOwner, true);

    if (!createAudioStream()) {
        IOLog("OpenHDA: failed to create stream for %s\n", endpointName());
        return false;
    }

    recalculateTimingOffsets();
    IOAudioBridge::engSetNumSampleFramesPerBuffer(mOwner, kNumSampleFramesPerBuffer);
    createAudioControls();

    IOAudioSampleRate initialRate{ mSampleRate, 0 };
    IOAudioBridge::engSetSampleRate(mOwner, &initialRate);
    return true;
}

bool EngineImpl::registerStreamFormats(OSObject *stream, uint16_t ratesMask, uint16_t bitsMask, UInt32 &outDefaultRate) {
    struct RateEntry { uint16_t bit; UInt32 hz; };
    static constexpr RateEntry kRates[] = {
        { HDA_RATE_BIT_44100,   44100 },
        { HDA_RATE_BIT_48000,   48000 },
        { HDA_RATE_BIT_88200,   88200 },
        { HDA_RATE_BIT_96000,   96000 },
        { HDA_RATE_BIT_176400, 176400 },
        { HDA_RATE_BIT_192000, 192000 },
    };

    if (ratesMask == 0) ratesMask = HDA_RATE_BIT_44100 | HDA_RATE_BIT_48000;
    if (bitsMask  == 0) bitsMask  = HDA_BITS_16 | HDA_BITS_24;
    outDefaultRate = (ratesMask & HDA_RATE_BIT_48000) ? 48000 : 44100;

    IOAudioStreamFormat fmt24{};
    fmt24.fNumChannels           = kNumChannels;
    fmt24.fSampleFormat          = kIOAudioStreamSampleFormatLinearPCM;
    fmt24.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    fmt24.fBitDepth              = 24;
    fmt24.fBitWidth              = 32;
    fmt24.fAlignment             = kIOAudioStreamAlignmentHighByte;
    fmt24.fByteOrder             = kIOAudioStreamByteOrderLittleEndian;
    fmt24.fIsMixable             = true;
    fmt24.fDriverTag             = 24;

    IOAudioStreamFormat fmt16{};
    fmt16.fNumChannels           = kNumChannels;
    fmt16.fSampleFormat          = kIOAudioStreamSampleFormatLinearPCM;
    fmt16.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    fmt16.fBitDepth              = 16;
    fmt16.fBitWidth              = 16;
    fmt16.fAlignment             = kIOAudioStreamAlignmentLowByte;
    fmt16.fByteOrder             = kIOAudioStreamByteOrderLittleEndian;
    fmt16.fIsMixable             = true;
    fmt16.fDriverTag             = 16;

    for (const auto &re : kRates) {
        if ((ratesMask & re.bit) == 0) continue;
        IOAudioSampleRate sr{ re.hz, 0 };
        // Array overload (slot 333) with (nullptr, 0) like AppleHDA -> native IOAudioEngine clip/convert dispatch
        if (bitsMask & HDA_BITS_24) IOAudioBridge::strAddAvailableFormat(stream, &fmt24, &sr, &sr, nullptr, 0);
        if (bitsMask & HDA_BITS_16) IOAudioBridge::strAddAvailableFormat(stream, &fmt16, &sr, &sr, nullptr, 0);
    }

    const IOReturn ret = IOAudioBridge::strSetFormat(stream, (bitsMask & HDA_BITS_24) ? &fmt24 : &fmt16, false);
    return ret == kIOReturnSuccess;
}

bool EngineImpl::createAudioStream() {
    const UInt32 maxBytes = kNumSampleFramesPerBuffer * kMaxBytesPerFrame;
    if (!mTransport->allocStream(isInput(), mDmaSlot, maxBytes, mDma)) return false;

    mStream = IOAudioBridge::allocStream();
    const IOAudioStreamDirection dir = isInput() ? kIOAudioStreamDirectionInput : kIOAudioStreamDirectionOutput;
    if (!mStream || !IOAudioBridge::strInitWithAudioEngine(mStream, mOwner, dir, 1, endpointName())) {
        if (mStream) { mStream->release(); mStream = nullptr; }
        return false;
    }

    const auto &prof = mCore->profile();
    const uint16_t ratesMask = isInput() ? prof.inPcmRates : prof.outPcmRates;
    const uint16_t bitsMask  = isInput() ? prof.inPcmBits  : prof.outPcmBits;
    const bool use24 = (bitsMask & HDA_BITS_24) != 0;
    mBitDepth      = use24 ? 24 : 16;
    mBitWidth      = use24 ? 32 : 16;
    mBytesPerFrame = kNumChannels * (mBitWidth / 8);

    const UInt32 cyclicBytes = kNumSampleFramesPerBuffer * mBytesPerFrame;
    IOAudioBridge::strSetSampleBuffer(mStream, mDma.ringVirt, cyclicBytes);

    if (!isInput()) {
        mMixBytes = kNumSampleFramesPerBuffer * kNumChannels * sizeof(float);
        mMixBuf   = IOMalloc(mMixBytes);
        if (!mMixBuf) return false;
        bzero(mMixBuf, mMixBytes);
        IOAudioBridge::strSetMixBuffer(mStream, mMixBuf, mMixBytes);
    }

    UInt32 defaultRate = 48000;
    if (!registerStreamFormats(mStream, ratesMask, bitsMask, defaultRate)) return false;
    IOAudioBridge::strSetTerminalType(mStream, terminalType());
    IOAudioBridge::strSetStreamAvailable(mStream, true);
    mSampleRate = defaultRate;

    const uint16_t fmtWord = hdaMakeStreamFormat(mSampleRate, mBitDepth, kNumChannels);
    mTransport->configureStream(mDma, cyclicBytes, fmtWord);
    if (isInput()) {
        mCore->configureInputPathStream(isExternal(), mDma.streamTag, fmtWord);
    } else {
        mCore->configureOutputPathStream(isExternal(), mDma.streamTag, fmtWord);
    }
    IOAudioBridge::engAddAudioStream(mOwner, mStream);
    return true;
}

bool EngineImpl::createAudioControls() {
    auto *targetObj = reinterpret_cast<OSObject *>(mOwner);
    const auto &prof = mCore->profile();
    const UInt32 usage = isInput() ? kIOAudioControlUsageInput : kIOAudioControlUsageOutput;

    HDAAmpCaps amp{};
    switch (mKind) {
        case EndpointKind::Speaker:     amp = prof.speaker.amp;     break;
        case EndpointKind::Headphone:   amp = prof.headphone.amp;   break;
        case EndpointKind::InternalMic: amp = prof.internalMic.amp; break;
        case EndpointKind::ExternalMic: amp = prof.externalMic.amp; break;
    }

    if (amp.nsteps > 0) {
        SInt32 initVol = static_cast<SInt32>((amp.nsteps * 3) / 4);

        // Prefer the volume the user already set for this path: the external
        // engines are rebuilt on every plug, and starting from a computed
        // default threw away the user's setting (the mic came back "silent").
        bool haveStored = false;
        uint8_t stored  = 0;
        if (mCore) {
            switch (mKind) {
                case EndpointKind::Speaker:     stored = mCore->speakerVolumeL();   haveStored = true; break;
                case EndpointKind::Headphone:   stored = mCore->headphoneVolumeL(); haveStored = true; break;
                case EndpointKind::InternalMic: stored = mCore->intMicVolumeL();    haveStored = true; break;
                case EndpointKind::ExternalMic: stored = mCore->extMicVolumeL();    haveStored = true; break;
            }
        }

        if (haveStored && stored > 0) {
            initVol = stored;
        } else if (isInput()) {
            const SInt32 ofs = static_cast<SInt32>(amp.offset <= amp.nsteps ? amp.offset : (amp.nsteps / 2));
            if (isExternal()) {
                // Headset mic needs real gain; offset+8 was ~24/87 and sounded silent.
                initVol = static_cast<SInt32>((amp.nsteps * 3) / 4);
            } else {
                initVol = (ofs >= 8) ? (ofs - 8) : ofs;
            }
        }
        mVolL = mVolR = static_cast<uint8_t>(initVol);
        const IOFixed minDB = HDACore::ampMinDbFixed(amp);
        const IOFixed maxDB = HDACore::ampMaxDbFixed(amp);

        if (isInput()) {
            if (OSObject *vol = IOAudioBridge::allocLevelControl()) {
                if (IOAudioBridge::lvlInit(vol, initVol, 0, amp.nsteps, minDB, maxDB,
                                           kIOAudioControlChannelIDAll, "All Channels", 0, usage)) {
                    IOAudioBridge::ctlSetIntValueChangeHandler(vol, &EngineImpl::volumeChanged, targetObj);
                    IOAudioBridge::engAddDefaultAudioControl(mOwner, vol);
                }
                vol->release();
            }
        } else {
            if (OSObject *volL = IOAudioBridge::allocLevelControl()) {
                if (IOAudioBridge::lvlInit(volL, initVol, 0, amp.nsteps, minDB, maxDB,
                                           kIOAudioControlChannelIDDefaultLeft, "Left", 0, usage)) {
                    IOAudioBridge::ctlSetIntValueChangeHandler(volL, &EngineImpl::volumeChanged, targetObj);
                    IOAudioBridge::engAddDefaultAudioControl(mOwner, volL);
                }
                volL->release();
            }
            if (OSObject *volR = IOAudioBridge::allocLevelControl()) {
                if (IOAudioBridge::lvlInit(volR, initVol, 0, amp.nsteps, minDB, maxDB,
                                           kIOAudioControlChannelIDDefaultRight, "Right", 0, usage)) {
                    IOAudioBridge::ctlSetIntValueChangeHandler(volR, &EngineImpl::volumeChanged, targetObj);
                    IOAudioBridge::engAddDefaultAudioControl(mOwner, volR);
                }
                volR->release();
            }
        }
    }

    if (OSObject *muteCtrl = IOAudioBridge::allocToggleControl()) {
        if (IOAudioBridge::togInit(muteCtrl, false, kIOAudioControlChannelIDAll, "All Channels", 0, usage)) {
            IOAudioBridge::ctlSetIntValueChangeHandler(muteCtrl, &EngineImpl::muteChanged, targetObj);
            IOAudioBridge::engAddDefaultAudioControl(mOwner, muteCtrl);
        }
        muteCtrl->release();
    }

    if (isExternal()) {
        if (OSObject *jc = IOAudioBridge::allocToggleControl()) {
            if (IOAudioBridge::togInitSubType(jc, false, kIOAudioControlChannelIDAll,
                                              "All Channels", 0, kJackControlSubType, usage)) {
                IOAudioBridge::engAddDefaultAudioControl(mOwner, jc);
                IOAudioBridge::ctlSetReadOnlyFlag(jc);
                mJackCtrl = jc;
            } else {
                jc->release();
            }
        }
    }

    return true;
}

void EngineImpl::updateJackConnected(bool connected) {
    if (mJackCtrl) {
        IOAudioBridge::ctlHardwareValueChanged(mJackCtrl, connected ? 1 : 0);
    }
}

IOReturn EngineImpl::performAudioEngineStart() {
    if (!mTransport || !mOwner) return kIOReturnNotReady;

    if (mDma.ringVirt) bzero(mDma.ringVirt, mDma.activeBytes);
    if (mMixBuf)       bzero(mMixBuf, mMixBytes);
    __asm__ volatile("sfence" ::: "memory");

    // Re-bind converter streamTag & format before starting DMA: performAudioEngineStop()
    // detaches input ADCs (streamId=0) to avoid SDI contention, so starting without re-binding
    // left both Internal Mic (0x07) and External Mic (0x08) permanently detached at stream=0!
    const uint16_t fmtWord = hdaMakeStreamFormat(mSampleRate, mBitDepth, kNumChannels);
    if (isInput()) {
        mCore->configureInputPathStream(isExternal(), mDma.streamTag, fmtWord);
    } else {
        mCore->configureOutputPathStream(isExternal(), mDma.streamTag, fmtWord);
    }

    // Hard-reset the HDA stream descriptor (SRST) before starting DMA.
    // stopStream() only clears RUN, leaving LPIB frozen at wherever the previous
    // sound stopped (e.g. frame 3584/4096). Resuming without SRST causes LPIB>0
    // immediately and fires the first wrap IRQ 10 ms later while CoreAudio thinks
    // frame 0 just started -> instant crackle/pop/stutter on sudden notifications
    // after idle! configureStream() resets LPIB to 0 and reloads CBL/LVI/FMT/BDL.
    const UInt32 cyclicBytes = kNumSampleFramesPerBuffer * mBytesPerFrame;
    mTransport->configureStream(mDma, cyclicBytes, fmtWord);

    // Match AppleHDAEngine::performAudioEngineStart: start DMA and wait for LPIB advance from 0
    mTransport->startStream(mDma);
    for (int w = 0; w < 200; ++w) {
        if (mTransport->getStreamLPIB(mDma) > 0) break;
        IODelay(10);
    }
    uint64_t startAbs = 0;
    clock_get_uptime(&startAbs);
    const UInt32 startFrame = getCurrentSampleFrame();
    if (startFrame > 0 && startFrame <= (kNumSampleFramesPerBuffer / 2) && mSampleRate > 0) {
        const uint64_t deltaNs = (static_cast<uint64_t>(startFrame) * 1000000000ULL) / static_cast<uint64_t>(mSampleRate);
        uint64_t deltaAbs = 0;
        nanoseconds_to_absolutetime(deltaNs, &deltaAbs);
        if (startAbs > deltaAbs) startAbs -= deltaAbs;
    }
    IOAudioBridge::engTakeTimeStamp(mOwner, false, reinterpret_cast<AbsoluteTime *>(&startAbs));

    mRunning   = true;
    IOAudioBridge::engSetState(mOwner, kIOAudioEngineRunning);
    mHpfPrevIn[0]  = mHpfPrevIn[1]  = 0.0f;
    mHpfPrevOut[0] = mHpfPrevOut[1] = 0.0f;
    dspNotifyReset(isInput(), isExternal(), mSampleRate);
    mMixCalls          = 0;
    mClipCalls         = 0;
    mConvCalls         = 0;
    mPeak              = 0;
    mWrapCount         = 0;
    mFramesClipped     = 0;
    mGapFrames         = 0;
    mGapCount          = 0;
    mBackCount         = 0;
    mLateCount         = 0;
    mLastClipEnd       = 0;
    mLastWrapClipCalls = 0;
    mLastClipValid     = false;

    const uint32_t sdBase = hdaStreamBase(mDma.streamIndex);
    char diagBuf[192];
    snprintf(diagBuf, sizeof(diagBuf), "%s sd=%u tag=%u CTL=0x%06X CBL=%u FMT=0x%04X",
             endpointName(), mDma.streamIndex, mDma.streamTag,
             mTransport->read32(sdBase + HDA_SD_CTL) & 0xFFFFFFu,
             mTransport->read32(sdBase + HDA_SD_CBL),
             mTransport->read16(sdBase + HDA_SD_FMT));
    reinterpret_cast<IOService *>(mOwner)->setProperty("OpenHDADiagStart", diagBuf);
    return kIOReturnSuccess;
}

IOReturn EngineImpl::performAudioEngineStop() {
    if (!mTransport) return kIOReturnSuccess;
    mRunning = false;
    if (mOwner) IOAudioBridge::engSetState(mOwner, kIOAudioEngineStopped);
    mTransport->stopStream(mDma);
    // Detach the converter from the stream. Every ADC defaults to SDI line 0,
    // and the controller's input streams all read SDI 0, so leaving a stale
    // stream tag on the other capture ADC makes it keep driving the same SDI
    // line and corrupts (or silences) whichever mic is actually recording.
    if (isInput() && mCore) mCore->clearInputPathStream(isExternal());
    if (mDma.ringVirt && mDma.activeBytes) {
        bzero(mDma.ringVirt, mDma.activeBytes);
    }
    if (mMixBuf && mMixBytes) {
        bzero(mMixBuf, mMixBytes);
    }
    __asm__ volatile("sfence" ::: "memory");
    return kIOReturnSuccess;
}

UInt32 EngineImpl::getCurrentSampleFrame() {
    if (!mTransport || mBytesPerFrame == 0) return 0;
    return (mTransport->getStreamLPIB(mDma) / mBytesPerFrame) % kNumSampleFramesPerBuffer;
}

IOReturn EngineImpl::performFormatChange(void *,
                                         const IOAudioStreamFormat *newFormat,
                                         const IOAudioSampleRate *newSampleRate) {
    if (!mTransport || !mCore) return kIOReturnNotReady;

    const bool wasRunning = mRunning;
    if (wasRunning) performAudioEngineStop();

    if (newSampleRate && newSampleRate->whole > 0) {
        mSampleRate = newSampleRate->whole;
    }
    if (newFormat) {
        mBitDepth      = static_cast<UInt8>(newFormat->fBitDepth);
        mBitWidth      = static_cast<UInt8>(newFormat->fBitWidth);
        mBytesPerFrame = newFormat->fNumChannels * (mBitWidth / 8);
    }

    const UInt32 cyclicBytes = kNumSampleFramesPerBuffer * mBytesPerFrame;
    if (mMixBuf && mMixBytes) bzero(mMixBuf, mMixBytes);
    if (mStream) IOAudioBridge::strSetSampleBuffer(mStream, mDma.ringVirt, cyclicBytes);
    recalculateTimingOffsets();
    if (mOwner) IOAudioBridge::engSetNumSampleFramesPerBuffer(mOwner, kNumSampleFramesPerBuffer);

    const uint16_t fmtWord = hdaMakeStreamFormat(mSampleRate, mBitDepth, kNumChannels);
    mTransport->configureStream(mDma, cyclicBytes, fmtWord);

    // Publish the new rate back to IOAudioEngine: erase-head timing and
    // takeTimeStamp tracking are derived from it, and leaving it stale makes
    // the reported position drift after a 44.1/48 kHz switch.
    if (mOwner) {
        IOAudioSampleRate applied{ mSampleRate, 0 };
        IOAudioBridge::engSetSampleRate(mOwner, &applied);
    }
    if (isInput()) {
        mCore->configureInputPathStream(isExternal(), mDma.streamTag, fmtWord);
    } else {
        mCore->configureOutputPathStream(isExternal(), mDma.streamTag, fmtWord);
    }

    if (wasRunning) performAudioEngineStart();
    return kIOReturnSuccess;
}

IOReturn EngineImpl::eraseOutputSamples(const void *mixBuf, void *sampleBuf,
                                        UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                        const IOAudioStreamFormat *streamFormat, void *) {
    if (!streamFormat || numSampleFrames == 0) return kIOReturnSuccess;
    if (firstSampleFrame + numSampleFrames > kNumSampleFramesPerBuffer) return kIOReturnBadArgument;
    if (mixBuf) {
        const UInt32 floatBytes = numSampleFrames * streamFormat->fNumChannels * sizeof(float);
        const UInt32 floatOff   = firstSampleFrame * streamFormat->fNumChannels * sizeof(float);
        bzero(const_cast<uint8_t *>(static_cast<const uint8_t *>(mixBuf)) + floatOff, floatBytes);
    }
    if (sampleBuf) {
        const UInt32 bytesPerFrame = streamFormat->fNumChannels * (streamFormat->fBitWidth / 8);
        bzero(static_cast<uint8_t *>(sampleBuf) + firstSampleFrame * bytesPerFrame, numSampleFrames * bytesPerFrame);
    }
    __asm__ volatile("sfence" ::: "memory");
    return kIOReturnSuccess;
}

IOReturn EngineImpl::clipOutputSamples(const void *mixBuf, void *sampleBuf,
                                       UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                       const IOAudioStreamFormat *streamFormat, void *) {
    mClipCalls = mClipCalls + 1;
    if (!mixBuf || !sampleBuf || !streamFormat || numSampleFrames == 0) return kIOReturnSuccess;
    if (streamFormat->fSampleFormat != kIOAudioStreamSampleFormatLinearPCM) return kIOReturnBadArgument;
    if (firstSampleFrame + numSampleFrames > kNumSampleFramesPerBuffer) return kIOReturnBadArgument;

    // Coverage accounting: consecutive clip regions should be contiguous. A
    // forward jump means frames were never converted (the DMA will underrun),
    // a backward jump means the same region was converted twice.
    {
        const UInt32 expected = mLastClipValid ? (mLastClipEnd % kNumSampleFramesPerBuffer)
                                               : firstSampleFrame;
        if (mLastClipValid) {
            if (firstSampleFrame > expected) {
                mGapFrames += firstSampleFrame - expected;
                ++mGapCount;
            } else if (firstSampleFrame < expected) {
                ++mBackCount;
            }
        }
        mLastClipEnd   = (firstSampleFrame + numSampleFrames) % kNumSampleFramesPerBuffer;
        mLastClipValid = true;
        mFramesClipped += numSampleFrames;

        // How far ahead of the DMA read head does this region sit? Writing a
        // region that is already being played is an instant glitch.
        const UInt32 cur   = getCurrentSampleFrame();
        const UInt32 ahead = (firstSampleFrame + kNumSampleFramesPerBuffer - cur) % kNumSampleFramesPerBuffer;
        if (ahead < 256u) ++mLateCount;
    }

    ScopedMxcsrGuard mxcsrGuard;

    const UInt32 ch = streamFormat->fNumChannels;
    const UInt32 startSample = firstSampleFrame * ch;
    const UInt32 sampleCount = numSampleFrames * ch;
    float *work = const_cast<float *>(static_cast<const float *>(mixBuf)) + startSample;
    dspProcessOutput(isExternal(), work, numSampleFrames, ch, mSampleRate);
    const float *src = work;

    if (streamFormat->fBitWidth == 32) {
        auto *dst = static_cast<int32_t *>(sampleBuf) + startSample;
        for (UInt32 i = 0; i < sampleCount; ++i) {
            float v = src[i];
            if (v >  1.0f) v =  1.0f;
            if (v < -1.0f) v = -1.0f;
            int32_t s24 = static_cast<int32_t>(v * 8388607.0f);
            dst[i] = static_cast<int32_t>(static_cast<uint32_t>(s24) << 8);
        }
    } else {
        auto *dst = static_cast<int16_t *>(sampleBuf) + startSample;
        for (UInt32 i = 0; i < sampleCount; ++i) {
            float v = src[i];
            if (v >  1.0f) v =  1.0f;
            if (v < -1.0f) v = -1.0f;
            dst[i] = static_cast<int16_t>(v * 32767.0f);
        }
    }

    __asm__ volatile("sfence" ::: "memory");

    // Track peak with a stride so the IORegistry diagnostics work without the
    // openhda_debug boot argument and without scanning every sample.
    {
        int32_t pk = mPeak;
        for (UInt32 i = 0; i < sampleCount; i += 8) {
            float a = src[i] < 0.0f ? -src[i] : src[i];
            int32_t pm = static_cast<int32_t>(a * 1000.0f);
            if (pm > pk) pk = pm;
        }
        mPeak = pk;
    }

    // The IOAudioEngine erase head cannot be used: this object is built with a
    // placement-new IOService (IOAudioEngine's constructor never runs), so
    // eraseHeadTimerEvent is NULL and runEraseHead must stay false. Without an
    // erase head IOAudioFamily's default mixOutputSamples keeps *adding* the
    // client audio on top of the previous lap, so the mix buffer ramps up until
    // it clips, then CoreAudio resyncs - heard as a pop every 1-1.5 s.
    // Do the erase head's job here: drop the region we just consumed.
    if (mixBuf) {
        bzero(const_cast<float *>(static_cast<const float *>(mixBuf)) + startSample,
              sampleCount * sizeof(float));
        __asm__ volatile("sfence" ::: "memory");
    }

    return kIOReturnSuccess;
}

IOReturn EngineImpl::convertInputSamples(const void *sampleBuf, void *destBuf,
                                         UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                         const IOAudioStreamFormat *streamFormat, void *) {
    mConvCalls = mConvCalls + 1;
    if (!sampleBuf || !destBuf || !streamFormat || numSampleFrames == 0) return kIOReturnSuccess;
    if (firstSampleFrame + numSampleFrames > kNumSampleFramesPerBuffer) return kIOReturnBadArgument;

    ScopedMxcsrGuard mxcsrGuard;

    const UInt32 ch = streamFormat->fNumChannels;
    const UInt32 startSample = firstSampleFrame * ch;
    const UInt32 sampleCount = numSampleFrames * ch;
    float *dst = static_cast<float *>(destBuf);

    constexpr float kHpfAlpha = 0.989f; // ~80 Hz 1st-order DC-blocker / rumble high-pass at 48 kHz
    if (streamFormat->fBitWidth == 32) {
        const auto *src = static_cast<const int32_t *>(sampleBuf) + startSample;
        constexpr float kScale24 = 1.0f / 8388608.0f;
        for (UInt32 i = 0; i < sampleCount; ++i) {
            const float x = static_cast<float>(src[i] >> 8) * kScale24;
            const UInt32 c = (ch == 2) ? (i & 1u) : 0u;
            float y = x - mHpfPrevIn[c] + kHpfAlpha * mHpfPrevOut[c];
            if (y >  1.0f) y =  1.0f;
            if (y < -1.0f) y = -1.0f;
            mHpfPrevIn[c]  = x;
            mHpfPrevOut[c] = y;
            dst[i] = y;
        }
    } else {
        const auto *src = static_cast<const int16_t *>(sampleBuf) + startSample;
        constexpr float kScale16 = 1.0f / 32768.0f;
        for (UInt32 i = 0; i < sampleCount; ++i) {
            const float x = static_cast<float>(src[i]) * kScale16;
            const UInt32 c = (ch == 2) ? (i & 1u) : 0u;
            float y = x - mHpfPrevIn[c] + kHpfAlpha * mHpfPrevOut[c];
            if (y >  1.0f) y =  1.0f;
            if (y < -1.0f) y = -1.0f;
            mHpfPrevIn[c]  = x;
            mHpfPrevOut[c] = y;
            dst[i] = y;
        }
    }

    dspProcessInput(isExternal(), dst, numSampleFrames, ch, mSampleRate);

    {
        int32_t pk = mPeak;
        for (UInt32 i = 0; i < sampleCount; i += 8) {
            float a = dst[i] < 0.0f ? -dst[i] : dst[i];
            int32_t pm = static_cast<int32_t>(a * 1000.0f);
            if (pm > pk) pk = pm;
        }
        mPeak = pk;
    }
    return kIOReturnSuccess;
}

void EngineImpl::handleBufferWrapInterrupt() {
    if (!mRunning || !mOwner) return;

    uint64_t nowAbs = 0;
    clock_get_uptime(&nowAbs);
    const UInt32 curFrame = getCurrentSampleFrame();
    uint64_t wrapAbs = nowAbs;
    // On Intel HDA output streams, DMA prefetches into the FIFO ahead of the link,
    // so IOC on the last BDL entry can fire while LPIB is still a few dozen frames
    // before frame 0 (e.g. curFrame = 4052 out of 4096). Back-dating by curFrame in
    // that case jumps wrapAbs backward by ~84 ms. Only back-date when LPIB has
    // already crossed 0 into the first half of the ring (curFrame <= N/2).
    if (curFrame > 0 && curFrame <= (kNumSampleFramesPerBuffer / 2) && mSampleRate > 0) {
        const uint64_t deltaNs = (static_cast<uint64_t>(curFrame) * 1000000000ULL) / static_cast<uint64_t>(mSampleRate);
        uint64_t deltaAbs = 0;
        nanoseconds_to_absolutetime(deltaNs, &deltaAbs);
        if (nowAbs > deltaAbs) wrapAbs = nowAbs - deltaAbs;
    }
    IOAudioBridge::engTakeTimeStamp(mOwner, true, reinterpret_cast<AbsoluteTime *>(&wrapAbs));

    // If an output engine runs idle with zero clipOutputSamples() calls across
    // an entire lap, clear the DMA ring so stale audio from a previous short
    // notification cannot loop or glitch when the next sound begins.
    if (!isInput()) {
        const uint32_t clipsNow = mClipCalls;
        if (clipsNow == mLastWrapClipCalls && mDma.ringVirt && mDma.activeBytes) {
            bzero(mDma.ringVirt, mDma.activeBytes);
            __asm__ volatile("sfence" ::: "memory");
        }
        mLastWrapClipCalls = clipsNow;
    }

    ++mWrapCount;
    if (mTransport && (mWrapCount == 1 || (mWrapCount % 100 == 0))) {
        char wbuf[220];
        snprintf(wbuf, sizeof(wbuf), "wraps=%u clip=%u conv=%u frames=%u gap=%u/%u back=%u late=%u peak=%d/1000 LPIB=%u",
                 mWrapCount, static_cast<unsigned>(mClipCalls), static_cast<unsigned>(mConvCalls),
                 static_cast<unsigned>(mFramesClipped),
                 static_cast<unsigned>(mGapCount), static_cast<unsigned>(mGapFrames),
                 static_cast<unsigned>(mBackCount), static_cast<unsigned>(mLateCount),
                 static_cast<int>(mPeak), mTransport->getStreamLPIB(mDma));
        reinterpret_cast<IOService *>(mOwner)->setProperty("OpenHDADiagWrap", wbuf);
        mPeak = 0; // report peak per 100-lap window instead of latching the max
    }
}

void EngineImpl::restoreStreamsAfterWake() {
    performFormatChange(mStream, nullptr, nullptr);
}

IOReturn EngineImpl::volumeChanged(OSObject *target, IOAudioControl *ctrl, SInt32, SInt32 newVal) {
    auto *obj = reinterpret_cast<DynamicAudioEngineObj *>(target);
    if (!obj || !obj->impl || !obj->impl->mCore || !ctrl) return kIOReturnBadArgument;
    EngineImpl *self = obj->impl;
    const uint8_t step = static_cast<uint8_t>(newVal < 0 ? 0 : (newVal > 127 ? 127 : newVal));
    const UInt32 chId = IOAudioBridge::ctlGetChannelID(ctrl);
    if (chId == kIOAudioControlChannelIDDefaultLeft)       self->mVolL = step;
    else if (chId == kIOAudioControlChannelIDDefaultRight) self->mVolR = step;
    else                                                   self->mVolL = self->mVolR = step;

    if (self->isInput()) {
        self->mCore->setPathInputVolume(self->isExternal(), self->mVolL, self->mVolR);
    } else {
        self->mCore->setPathOutputVolume(self->isExternal(), self->mVolL, self->mVolR);
    }
    return kIOReturnSuccess;
}

IOReturn EngineImpl::muteChanged(OSObject *target, IOAudioControl *, SInt32, SInt32 newVal) {
    auto *obj = reinterpret_cast<DynamicAudioEngineObj *>(target);
    if (!obj || !obj->impl || !obj->impl->mCore) return kIOReturnBadArgument;
    EngineImpl *self = obj->impl;
    if (self->isInput()) {
        self->mCore->setPathInputMute(self->isExternal(), newVal != 0);
    } else {
        self->mCore->setPathOutputMute(self->isExternal(), newVal != 0);
    }
    return kIOReturnSuccess;
}

} // namespace OpenHDA
