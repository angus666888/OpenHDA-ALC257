//
//  OpenHDAEngine.hpp
//  OpenHDA
//
//  AppleHDA-aligned software audio engine layer backed by IOAudioBridge:
//    - Independent per-endpoint engines (Internal Speakers, External Headphones,
//      Internal Microphone, External Microphone) with dynamic jack hot-plug.
//    - MXCSR/FTZ/DAZ kernel FPU guard during Float32 <-> PCM sample conversion.
//    - LPIB-synchronized startup & monotonic wrap timestamping + sfence DMA barrier.
//    - Dynamic sampleOffset / sampleLatency recalculation on rate/format changes.
//

#ifndef OPENHDA_ENGINE_HPP
#define OPENHDA_ENGINE_HPP

#include "IOAudioBridge.hpp"
#include "HDAOpenTransport.hpp"
#include "HDACore.hpp"

namespace OpenHDA {

enum class EndpointKind : uint8_t {
    Speaker     = 0,
    Headphone   = 1,
    InternalMic = 2,
    ExternalMic = 3,
};

class EngineImpl {
public:
    static constexpr UInt32 kNumSampleFramesPerBuffer = 4096;
    static constexpr UInt32 kNumChannels              = 2;
    static constexpr UInt32 kMaxBytesPerFrame         = kNumChannels * 4;

    EngineImpl() = default;
    ~EngineImpl() = default;

    bool configure(HDAOpenTransport *transport, HDACore *core, EndpointKind kind, uint8_t dmaSlotOrdinal);

    bool         isInput() const      { return mKind == EndpointKind::InternalMic || mKind == EndpointKind::ExternalMic; }
    bool         isExternal() const   { return mKind == EndpointKind::Headphone   || mKind == EndpointKind::ExternalMic; }
    EndpointKind kind() const         { return mKind; }
    uint8_t      streamIndex() const  { return mDma.streamIndex; }

    // Called from IOAudioBridge dynamic vtable hooks
    bool     initHardware(DynamicAudioEngineObj *owner, IOService *provider);
    void     onFree();
    IOReturn performAudioEngineStart();
    IOReturn performAudioEngineStop();
    UInt32   getCurrentSampleFrame();
    IOReturn performFormatChange(void *audioStream,
                                 const IOAudioStreamFormat *newFormat,
                                 const IOAudioSampleRate *newSampleRate);
    IOReturn eraseOutputSamples(const void *mixBuf, void *sampleBuf,
                                UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                const IOAudioStreamFormat *streamFormat, void *audioStream);
    const char *localUniqueId() const;
    IOReturn clipOutputSamples(const void *mixBuf, void *sampleBuf,
                               UInt32 firstSampleFrame, UInt32 numSampleFrames,
                               const IOAudioStreamFormat *streamFormat, void *audioStream);
    IOReturn convertInputSamples(const void *sampleBuf, void *destBuf,
                                 UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                 const IOAudioStreamFormat *streamFormat, void *audioStream);

    void noteMixCall() { mMixCalls = mMixCalls + 1; }
    void handleBufferWrapInterrupt();
    void updateJackConnected(bool connected);
    void restoreStreamsAfterWake();

private:
    bool createAudioStream();
    bool createAudioControls();
    bool registerStreamFormats(OSObject *stream, uint16_t ratesMask, uint16_t bitsMask, UInt32 &outDefaultRate);
    void recalculateTimingOffsets();
    const char *endpointName() const;
    UInt32      terminalType() const;

    static IOReturn volumeChanged(OSObject *target, IOAudioControl *ctrl, SInt32 oldVal, SInt32 newVal);
    static IOReturn muteChanged(OSObject *target, IOAudioControl *ctrl, SInt32 oldVal, SInt32 newVal);

    DynamicAudioEngineObj *mOwner         = nullptr;
    HDAOpenTransport      *mTransport     = nullptr;
    HDACore               *mCore          = nullptr;
    EndpointKind           mKind          = EndpointKind::Speaker;
    uint8_t                mDmaSlot       = 0;
    bool                   mRunning       = false;

    HDAStreamDMA           mDma{};
    OSObject              *mStream        = nullptr;
    OSObject              *mJackCtrl      = nullptr;
    void                  *mMixBuf        = nullptr;
    UInt32                 mMixBytes      = 0;

    UInt32                 mSampleRate    = 48000;
    UInt8                  mBitDepth      = 24;
    UInt8                  mBitWidth      = 32;
    UInt32                 mBytesPerFrame = kNumChannels * 4;

    uint8_t                mVolL          = 0;
    uint8_t                mVolR          = 0;
    float                  mHpfPrevIn[2]  = { 0.0f, 0.0f };
    float                  mHpfPrevOut[2] = { 0.0f, 0.0f };

    volatile uint32_t      mMixCalls      = 0;
    volatile uint32_t      mClipCalls     = 0;
    volatile uint32_t      mConvCalls     = 0;
    volatile int32_t       mPeak          = 0;
    uint32_t               mWrapCount     = 0;

    // Clip coverage accounting: how many frames actually reach the DMA ring and
    // whether consecutive clip regions are contiguous. Any shortfall shows up as
    // a periodic underrun because the ring is never completely refilled.
    volatile uint32_t      mFramesClipped = 0;
    volatile uint32_t      mGapFrames     = 0;
    volatile uint32_t      mGapCount      = 0;
    volatile uint32_t      mBackCount     = 0;
    volatile uint32_t      mLateCount     = 0;
    uint32_t               mLastClipEnd       = 0;
    uint32_t               mLastWrapClipCalls = 0;
    bool                   mLastClipValid     = false;
};

} // namespace OpenHDA

#endif // OPENHDA_ENGINE_HPP
