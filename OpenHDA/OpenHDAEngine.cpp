//
//  OpenHDAEngine.cpp
//  OpenHDA
//

#include "OpenHDAEngine.hpp"
#include <IOKit/IOLib.h>
#include <kern/clock.h>

namespace OpenHDA {

static constexpr UInt32 kJackControlSubType = 0x6A61636Bu; // 'jack' (kIOAudioToggleControlSubTypeJack)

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

UInt32 EngineImpl::terminalType() const {
    switch (mKind) {
        case EndpointKind::Speaker:     return 0x0301u; // OUTPUT_SPEAKER
        case EndpointKind::Headphone:   return 0x0302u; // OUTPUT_HEADPHONES
        case EndpointKind::InternalMic: return 0x0201u; // INPUT_MICROPHONE
        case EndpointKind::ExternalMic: return 0x0201u; // INPUT_MICROPHONE
    }
    return 0x0301u;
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
    // 256-frame (~5.3 ms @ 48 kHz) safety offset prevents burst audio from colliding with HDA DMA prefetch
    IOAudioBridge::engSetSampleOffset(mOwner, 256);
    IOAudioBridge::engSetSampleLatency(mOwner, 512);
    IOAudioBridge::engSetClockIsStable(mOwner, true);
    // The dynamic engine object bypasses the real IOAudioEngine constructor, so both
    // numErasesPerBuffer and runEraseHead stay 0. IOAudioFamily only zeroes the mix/sample
    // buffers when the erase head runs; without it the last buffer keeps looping after
    // clients stop ("previous sound stuck at the back") and burst playback collides with
    // stale samples.
    if (!isInput()) {
        IOAudioBridge::engSetNumErasesPerBuffer(mOwner, 4); // IOAUDIOENGINE_DEFAULT_NUM_ERASES_PER_BUFFER
        IOAudioBridge::engSetRunEraseHead(mOwner, true);
    }

    if (!createAudioStream()) {
        IOLog("OpenHDA: failed to create stream for %s\n", endpointName());
        return false;
    }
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
        if (isInput()) {
            const SInt32 ofs = static_cast<SInt32>(amp.offset <= amp.nsteps ? amp.offset : (amp.nsteps / 2));
            if (isExternal()) {
                initVol = (ofs + 8 <= static_cast<SInt32>(amp.nsteps)) ? (ofs + 8) : ofs;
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

    // Native AppleHDA-style 'jack' IOAudioToggleControl for Headphone & External Mic
    // CoreAudio automatically switches default output/input when this transitions 0 <-> 1!
    if (isExternal()) {
        // Initialize 'jack' to 0 so post-activation updateJackConnected(true) emits a live 0->1 edge to coreaudiod
        if (OSObject *jc = IOAudioBridge::allocToggleControl()) {
            if (IOAudioBridge::togInitSubType(jc, false, kIOAudioControlChannelIDAll,
                                              "All Channels", 0, kJackControlSubType, usage)) {
                IOAudioBridge::engAddDefaultAudioControl(mOwner, jc);
                IOAudioBridge::ctlSetReadOnlyFlag(jc);
                mJackCtrl = jc; // retain for live hardwareValueChanged updates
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
    if (mStream && isExternal()) {
        IOAudioBridge::strSetStreamAvailable(mStream, connected);
        if (mOwner) {
            IOAudioBridge::engSendFormatChangeNotification(mOwner, mStream);
        }
    }
}

IOReturn EngineImpl::performAudioEngineStart() {
    if (!mTransport || !mOwner) return kIOReturnNotReady;

    // Do NOT zero the DMA ring here. CoreAudio may already have mixed samples
    // into the mix buffer before start() fires; clearing the ring at this point
    // discarded those samples and produced a click on every short playback.
    // The ring is cleared in performAudioEngineStop() instead.
    IOAudioBridge::engTakeTimeStamp(mOwner, false);
    mTransport->startStream(mDma);
    mRunning   = true;
    IOAudioBridge::engSetState(mOwner, kIOAudioEngineRunning);
    mHpfPrevIn[0]  = mHpfPrevIn[1]  = 0.0f;
    mHpfPrevOut[0] = mHpfPrevOut[1] = 0.0f;
    mMixCalls  = 0;
    mClipCalls = 0;
    mConvCalls = 0;
    mPeak      = 0;
    mWrapCount = 0;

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
    // Clear while the stream is stopped. This prevents the previous short
    // playback from lingering in the ring and lets the next start go straight
    // to freshly mixed samples without a start-time bzero discontinuity.
    if (mDma.ringVirt && mDma.activeBytes) bzero(mDma.ringVirt, mDma.activeBytes);
    if (mMixBuf && mMixBytes) bzero(mMixBuf, mMixBytes);
    return kIOReturnSuccess;
}

UInt32 EngineImpl::getCurrentSampleFrame() {
    if (!mTransport || mBytesPerFrame == 0) return 0;
    const UInt32 frames = mTransport->getStreamLPIB(mDma) / mBytesPerFrame;
    // AppleHDAEngine::getCurrentSampleFrame() reports 0 once LPIB reaches the
    // cyclic buffer length instead of returning the modulo remainder. Keeping
    // the modulo introduced a small positive position right at each wrap, which
    // shifts the erase head/clip window and can crackle at the loop boundary.
    return (frames < kNumSampleFramesPerBuffer) ? frames : 0;
}

IOReturn EngineImpl::performFormatChange(void *,
                                         const IOAudioStreamFormat *newFormat,
                                         const IOAudioSampleRate *newSampleRate) {
    if (!mTransport || !mCore) return kIOReturnNotReady;

    const bool wasRunning = mRunning;
    if (wasRunning) performAudioEngineStop();

    if (newSampleRate && newSampleRate->whole > 0) {
        mSampleRate = newSampleRate->whole;
        // performFormatChange() used to reconfigure the HDA controller but leave
        // IOAudioEngine's own sampleRate at the old value. The erase-head timer,
        // timestamp loop period and CoreAudio's rate tracking then disagree with
        // the hardware after a 44.1/48 kHz switch, producing intermittent
        // position drift and tearing. Publish the new rate back to the engine.
        if (mOwner) {
            IOAudioSampleRate engineRate{ mSampleRate, newSampleRate->fraction };
            IOAudioBridge::engSetSampleRate(mOwner, &engineRate);
        }
    }
    if (newFormat) {
        mBitDepth      = static_cast<UInt8>(newFormat->fBitDepth);
        mBitWidth      = static_cast<UInt8>(newFormat->fBitWidth);
        mBytesPerFrame = newFormat->fNumChannels * (mBitWidth / 8);
    }

    const UInt32 cyclicBytes = kNumSampleFramesPerBuffer * mBytesPerFrame;
    if (mStream) IOAudioBridge::strSetSampleBuffer(mStream, mDma.ringVirt, cyclicBytes);
    const uint16_t fmtWord = hdaMakeStreamFormat(mSampleRate, mBitDepth, kNumChannels);
    mTransport->configureStream(mDma, cyclicBytes, fmtWord);
    if (isInput()) {
        mCore->configureInputPathStream(isExternal(), mDma.streamTag, fmtWord);
    } else {
        mCore->configureOutputPathStream(isExternal(), mDma.streamTag, fmtWord);
    }

    if (mOwner) {
        char fbuf[128];
        snprintf(fbuf, sizeof(fbuf), "%s rate=%u bits=%u width=%u bpf=%u FMT=0x%04X",
                 endpointName(), mSampleRate, mBitDepth, mBitWidth, mBytesPerFrame, fmtWord);
        reinterpret_cast<IOService *>(mOwner)->setProperty("OpenHDADiagFormat", fbuf);
    }

    if (wasRunning) performAudioEngineStart();
    return kIOReturnSuccess;
}

IOReturn EngineImpl::clipOutputSamples(const void *mixBuf, void *sampleBuf,
                                       UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                       const IOAudioStreamFormat *streamFormat, void *) {
    mClipCalls = mClipCalls + 1;
    if (!mixBuf || !sampleBuf || !streamFormat || numSampleFrames == 0) return kIOReturnSuccess;

    const UInt32 ch = streamFormat->fNumChannels;
    const UInt32 startSample = firstSampleFrame * ch;
    const UInt32 sampleCount = numSampleFrames * ch;
    const float *src = static_cast<const float *>(mixBuf) + startSample;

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

    int32_t pk = mPeak;
    for (UInt32 i = 0; i < sampleCount; ++i) {
        float a = src[i] < 0.0f ? -src[i] : src[i];
        int32_t pm = static_cast<int32_t>(a * 1000.0f);
        if (pm > pk) pk = pm;
    }
    mPeak = pk;
    return kIOReturnSuccess;
}

IOReturn EngineImpl::convertInputSamples(const void *sampleBuf, void *destBuf,
                                         UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                         const IOAudioStreamFormat *streamFormat, void *) {
    mConvCalls = mConvCalls + 1;
    if (!sampleBuf || !destBuf || !streamFormat || numSampleFrames == 0) return kIOReturnSuccess;

    const UInt32 ch = streamFormat->fNumChannels;
    const UInt32 startSample = firstSampleFrame * ch;
    const UInt32 sampleCount = numSampleFrames * ch;
    float *dst = static_cast<float *>(destBuf);

    constexpr float kHpfAlpha = 0.989f; // ~80 Hz 1st-order DC-blocker / rumble high-pass at 48 kHz
    const float hpfAlpha = (mSampleRate >= 176400) ? 0.99725f
                         : (mSampleRate >= 88200)  ? 0.99452f
                         : kHpfAlpha;
    if (streamFormat->fBitWidth == 32) {
        const auto *src = static_cast<const int32_t *>(sampleBuf) + startSample;
        constexpr float kScale24 = 1.0f / 8388608.0f;
        for (UInt32 i = 0; i < sampleCount; ++i) {
            const float x = static_cast<float>(src[i] >> 8) * kScale24;
            const UInt32 c = (ch == 2) ? (i & 1u) : 0u;
            const float y = x - mHpfPrevIn[c] + hpfAlpha * mHpfPrevOut[c];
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
            const float y = x - mHpfPrevIn[c] + hpfAlpha * mHpfPrevOut[c];
            mHpfPrevIn[c]  = x;
            mHpfPrevOut[c] = y;
            dst[i] = y;
        }
    }

    int32_t pk = mPeak;
    for (UInt32 i = 0; i < sampleCount; ++i) {
        float a = dst[i] < 0.0f ? -dst[i] : dst[i];
        int32_t pm = static_cast<int32_t>(a * 1000.0f);
        if (pm > pk) pk = pm;
    }
    mPeak = pk;
    return kIOReturnSuccess;
}

void EngineImpl::handleBufferWrapInterrupt() {
    if (!mRunning || !mOwner) return;

    // AppleHDA-exact LPIB-compensated wrap timestamp (must run FIRST, zero locks/allocs before takeTimeStamp)
    uint64_t nowAbs = 0;
    clock_get_uptime(&nowAbs);
    const UInt32 curFrame = getCurrentSampleFrame();
    const UInt32 halfBuf  = kNumSampleFramesPerBuffer / 2;
    const UInt32 deltaFrames = (curFrame <= halfBuf) ? curFrame : (kNumSampleFramesPerBuffer - curFrame);
    const uint64_t deltaNs = (mSampleRate > 0)
        ? (static_cast<uint64_t>(deltaFrames) * 1000000000ULL) / static_cast<uint64_t>(mSampleRate)
        : 0ULL;
    uint64_t deltaAbs = 0;
    nanoseconds_to_absolutetime(deltaNs, &deltaAbs);
    uint64_t wrapAbs = (curFrame <= halfBuf) ? (nowAbs - deltaAbs) : (nowAbs + deltaAbs);
    IOAudioBridge::engTakeTimeStamp(mOwner, true, reinterpret_cast<AbsoluteTime *>(&wrapAbs));

    ++mWrapCount;
    // Publish periodically even without openhda_debug so loop/timestamp health
    // can be checked from IORegistry on a normal boot.
    if (mTransport && (mWrapCount == 1 || (mWrapCount % 100 == 0))) {
        char wbuf[160];
        snprintf(wbuf, sizeof(wbuf), "wraps=%u mix=%u clip=%u conv=%u peak=%d/1000 LPIB=%u",
                 mWrapCount, static_cast<unsigned>(mMixCalls), static_cast<unsigned>(mClipCalls),
                 static_cast<unsigned>(mConvCalls), static_cast<int>(mPeak),
                 mTransport->getStreamLPIB(mDma));
        reinterpret_cast<IOService *>(mOwner)->setProperty("OpenHDADiagWrap", wbuf);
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
