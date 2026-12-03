//
//  OpenHDADevice.cpp
//  OpenHDA
//

#include "OpenHDADevice.hpp"
#include "OpenHDADspHook.hpp"
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

namespace OpenHDA {

namespace {
struct DevPlacementTag {};
} // namespace
} // namespace OpenHDA

inline void *operator new(size_t, OpenHDA::DevPlacementTag, void *ptr) noexcept {
    return ptr;
}

namespace OpenHDA {

void DeviceImpl::onInterrupt(OSObject *owner, IOInterruptEventSource *, int) {
    auto *obj = reinterpret_cast<DynamicAudioDeviceObj *>(owner);
    if (obj && obj->impl) {
        obj->impl->mTransport.handleInterrupt();
    }
}

void DeviceImpl::onUnsolEvent(void *ctx, uint8_t cad, uint8_t tag) {
    auto *self = static_cast<DeviceImpl *>(ctx);
    if (self && cad == self->mCore.codecAddress()) {
        if (self->mCore.handleUnsolEvent(tag)) {
            self->syncJackStates();
        }
    }
}

void DeviceImpl::onStreamWrap(void *ctx, uint8_t streamIndex) {
    auto *self = static_cast<DeviceImpl *>(ctx);
    if (!self) return;
    for (uint32_t i = 0; i < self->mEngineCount; ++i) {
        if (self->mEngines[i] && self->mEngines[i]->streamIndex() == streamIndex) {
            self->mEngines[i]->handleBufferWrapInterrupt();
            break;
        }
    }
}

void DeviceImpl::onJackPoll(OSObject *owner, IOTimerEventSource *sender) {
    auto *obj = reinterpret_cast<DynamicAudioDeviceObj *>(owner);
    if (obj && obj->impl) {
        if (obj->impl->mCore.pollJackSense()) {
            obj->impl->syncJackStates();
        }
        if (sender) sender->setTimeoutMS(2000);
    }
}

bool DeviceImpl::hasEndpointEngine(EndpointKind kind) const {
    for (uint32_t i = 0; i < mEngineCount; ++i) {
        if (mEngines[i] && mEngines[i]->kind() == kind) return true;
    }
    return false;
}

void DeviceImpl::removeEndpointEngine(EndpointKind kind) {
    for (uint32_t i = 0; i < mEngineCount; ++i) {
        if (!mEngines[i] || mEngines[i]->kind() != kind) continue;
        EngineImpl *eng = mEngines[i];
        DynamicAudioEngineObj *engObj = mEngineObjs[i];
        for (uint32_t j = i; j + 1 < mEngineCount; ++j) {
            mEngines[j]    = mEngines[j + 1];
            mEngineObjs[j] = mEngineObjs[j + 1];
        }
        --mEngineCount;
        mEngines[mEngineCount]    = nullptr;
        mEngineObjs[mEngineCount] = nullptr;

        if (eng) eng->performAudioEngineStop();
        if (engObj) {
            auto *svc = reinterpret_cast<IOService *>(engObj);
            svc->terminate();
            if (mOwner) svc->detach(reinterpret_cast<IOService *>(mOwner));
            svc->release();
        }
        break;
    }
}

void DeviceImpl::syncJackStates() {
    const bool hpPlug  = mCore.currentHeadphonePlugged() && mCore.hasDualOutput();
    const bool micPlug = mAllowInput && mCore.currentExtMicPlugged() && mCore.hasDualInput();

    if (hpPlug && !hasEndpointEngine(EndpointKind::Headphone)) {
        if (addEndpointEngine(EndpointKind::Headphone, 1)) {
            IOSleep(50);
            for (uint32_t i = 0; i < mEngineCount; ++i) {
                if (mEngines[i] && mEngines[i]->kind() == EndpointKind::Headphone) {
                    mEngines[i]->updateJackConnected(true);
                }
            }
        }
    } else if (!hpPlug && hasEndpointEngine(EndpointKind::Headphone)) {
        removeEndpointEngine(EndpointKind::Headphone);
    }

    if (micPlug && !hasEndpointEngine(EndpointKind::ExternalMic)) {
        if (addEndpointEngine(EndpointKind::ExternalMic, 1)) {
            IOSleep(50);
            for (uint32_t i = 0; i < mEngineCount; ++i) {
                if (mEngines[i] && mEngines[i]->kind() == EndpointKind::ExternalMic) {
                    mEngines[i]->updateJackConnected(true);
                }
            }
        }
    } else if (!micPlug && hasEndpointEngine(EndpointKind::ExternalMic)) {
        removeEndpointEngine(EndpointKind::ExternalMic);
    }

    if (mOwner) {
        char jbuf[192];
        mCore.formatJackDiag(jbuf, sizeof(jbuf));
        reinterpret_cast<IOService *>(mOwner)->setProperty("OpenHDADiagJack", jbuf);

        char mbuf[288];
        mCore.formatMicDiag(mbuf, sizeof(mbuf));
        reinterpret_cast<IOService *>(mOwner)->setProperty("OpenHDADiagMic", mbuf);
    }
}

bool DeviceImpl::addEndpointEngine(EndpointKind kind, uint8_t dmaSlot) {
    if (mEngineCount >= kMaxEngines) return false;
    void *engMem = IOMalloc(sizeof(EngineImpl));
    if (!engMem) return false;
    auto *eng = ::new (DevPlacementTag{}, engMem) EngineImpl();
    if (!eng->configure(&mTransport, &mCore, kind, dmaSlot)) {
        eng->~EngineImpl();
        IOFree(eng, sizeof(EngineImpl));
        return false;
    }

    DynamicAudioEngineObj *engObj = IOAudioBridge::allocEngine(eng);
    if (!engObj || !IOAudioBridge::engInit(engObj, nullptr)) {
        if (engObj) {
            reinterpret_cast<OSObject *>(engObj)->release();
        } else {
            eng->~EngineImpl();
            IOFree(eng, sizeof(EngineImpl));
        }
        return false;
    }

    if (IOAudioBridge::devActivateEngine(mOwner, engObj) != kIOReturnSuccess) {
        reinterpret_cast<OSObject *>(engObj)->release();
        return false;
    }

    mEngines[mEngineCount]    = eng;
    mEngineObjs[mEngineCount] = engObj;
    ++mEngineCount;
    return true;
}

bool DeviceImpl::initHardware(DynamicAudioDeviceObj *owner, IOService *provider) {
    if (!owner || !provider) return false;
    mOwner = owner;

    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return false;

    int debugFlag = 0;
    int forceGen  = 0;
    int disableIn = 0;
    PE_parse_boot_argn("openhda_debug",   &debugFlag, sizeof(debugFlag));
    PE_parse_boot_argn("openhda_generic", &forceGen,  sizeof(forceGen));
    PE_parse_boot_argn("openhda_noinput", &disableIn, sizeof(disableIn));
    mAllowInput = (disableIn == 0);

    IOWorkLoop *wl = IOAudioBridge::devGetWorkLoop(mOwner);
    if (!wl) return false;
    mWorkLoop = wl;

    mTransport.setCallbacks(this, &DeviceImpl::onUnsolEvent, &DeviceImpl::onStreamWrap);
    if (!mTransport.init(reinterpret_cast<OSObject *>(mOwner), &DeviceImpl::onInterrupt, pci, wl, debugFlag != 0)) {
        return false;
    }

    const uint16_t codecMask = mTransport.getCodecMask();
    bool probed = false;
    for (uint8_t cad = 0; cad < 15; ++cad) {
        if ((codecMask & (1u << cad)) == 0) continue;
        if (mCore.probe(&mTransport, cad, forceGen != 0)) {
            probed = true;
            break;
        }
    }
    if (!probed) {
        mTransport.release();
        return false;
    }

    IOAudioBridge::devSetName(mOwner, mCore.profile().name ? mCore.profile().name : "OpenHDA Audio");
    IOAudioBridge::devSetShortName(mOwner, "OpenHDA");
    IOAudioBridge::devSetManufacturer(mOwner, "OpenHDA");
    IOAudioBridge::devSetTransportType(mOwner, kIOAudioDeviceTransportTypeBuiltIn);
    IOAudioBridge::devSetFamilyManagePower(mOwner, true);

    const auto &prof = mCore.profile();
    if (prof.speaker.dacNid) {
        addEndpointEngine(EndpointKind::Speaker, 0);
    }
    if (disableIn == 0 && prof.internalMic.adcNid) {
        addEndpointEngine(EndpointKind::InternalMic, 0);
    }
    // External Headphones & External Microphone are dynamically activated only when plugged in

    if (mEngineCount == 0) {
        mTransport.release();
        return false;
    }

    syncJackStates();

    mJackTimer = IOTimerEventSource::timerEventSource(reinterpret_cast<OSObject *>(mOwner), &DeviceImpl::onJackPoll);
    if (mJackTimer && mWorkLoop->addEventSource(mJackTimer) == kIOReturnSuccess) {
        mJackTimer->setTimeoutMS(2000);
    } else if (mJackTimer) {
        mJackTimer->release();
        mJackTimer = nullptr;
    }

    IOLog("OpenHDA: ready (%s, %u independent audio engines)\n", prof.name, mEngineCount);
    return true;
}

void DeviceImpl::onStop(IOService *) {
    if (mJackTimer) mJackTimer->cancelTimeout();
    for (uint32_t i = 0; i < mEngineCount; ++i) {
        if (mEngines[i]) mEngines[i]->performAudioEngineStop();
    }
    mTransport.stopController();
}

void DeviceImpl::onFree() {
    if (mJackTimer) {
        mJackTimer->cancelTimeout();
        if (mWorkLoop) mWorkLoop->removeEventSource(mJackTimer);
        mJackTimer->release();
        mJackTimer = nullptr;
    }
    mWorkLoop = nullptr;
    for (uint32_t i = 0; i < mEngineCount; ++i) {
        if (mEngineObjs[i]) {
            reinterpret_cast<OSObject *>(mEngineObjs[i])->release();
            mEngineObjs[i] = nullptr;
            mEngines[i]    = nullptr;
        }
    }
    mEngineCount = 0;
    mTransport.release();
}

IOReturn DeviceImpl::performPowerStateChange(AudioDevicePowerState oldPowerState,
                                             AudioDevicePowerState newPowerState,
                                             UInt32 *microsecondsUntilComplete) {
    if (microsecondsUntilComplete) *microsecondsUntilComplete = 0;

    if (newPowerState == kAudioDeviceSleep && oldPowerState != kAudioDeviceSleep) {
        if (mJackTimer) mJackTimer->cancelTimeout();
        for (uint32_t i = 0; i < mEngineCount; ++i) {
            if (mEngines[i]) mEngines[i]->performAudioEngineStop();
        }
        mCore.setPowerState(false);
        mTransport.stopController();
    } else if (oldPowerState == kAudioDeviceSleep && newPowerState != kAudioDeviceSleep) {
        if (mTransport.resumeController()) {
            mCore.setPowerState(true);
            syncJackStates();
            for (uint32_t i = 0; i < mEngineCount; ++i) {
                if (mEngines[i]) mEngines[i]->restoreStreamsAfterWake();
            }
            if (mOwner) IOAudioBridge::devFlushAudioControls(mOwner);
            if (mJackTimer) mJackTimer->setTimeoutMS(2000);
        }
    }
    return kIOReturnSuccess;
}


// ============================================================================
// Optional runtime DSP plugin hook registry (lock-free read path)
// ============================================================================
namespace {
const OpenHDADspHook *gDspHook        = nullptr;
volatile int32_t      gDspActiveCalls = 0;
} // namespace

bool registerDspHook(const OpenHDADspHook *hook) {
    if (!hook || hook->version != kOpenHDADspHookVersion || hook->structSize < sizeof(OpenHDADspHook)) {
        return false;
    }
    __atomic_store_n(&gDspHook, hook, __ATOMIC_RELEASE);
    IOLog("OpenHDA: DSP hook registered (%s)\n", hook->name ? hook->name : "unnamed");
    return true;
}

bool unregisterDspHook(const OpenHDADspHook *hook) {
    const OpenHDADspHook *cur = __atomic_load_n(&gDspHook, __ATOMIC_ACQUIRE);
    if (hook && cur != hook) return false;
    __atomic_store_n(&gDspHook, static_cast<const OpenHDADspHook *>(nullptr), __ATOMIC_RELEASE);
    // Drain any in-flight real-time audio callback before the DSP kext unloads
    for (int i = 0; i < 2000; ++i) {
        if (__atomic_load_n(&gDspActiveCalls, __ATOMIC_ACQUIRE) == 0) break;
        IODelay(10);
    }
    IOLog("OpenHDA: DSP hook unregistered\n");
    return true;
}

void dspProcessOutput(bool isExternal,
                      float *interleavedSamples,
                      uint32_t numFrames,
                      uint32_t numChannels,
                      uint32_t sampleRate) {
    if (!__atomic_load_n(&gDspHook, __ATOMIC_RELAXED)) return;
    __atomic_add_fetch(&gDspActiveCalls, 1, __ATOMIC_ACQ_REL);
    const OpenHDADspHook *hook = __atomic_load_n(&gDspHook, __ATOMIC_ACQUIRE);
    if (hook && hook->processOutput) {
        hook->processOutput(hook->context, isExternal, interleavedSamples, numFrames, numChannels, sampleRate);
    }
    __atomic_sub_fetch(&gDspActiveCalls, 1, __ATOMIC_RELEASE);
}

void dspProcessInput(bool isExternal,
                     float *interleavedSamples,
                     uint32_t numFrames,
                     uint32_t numChannels,
                     uint32_t sampleRate) {
    if (!__atomic_load_n(&gDspHook, __ATOMIC_RELAXED)) return;
    __atomic_add_fetch(&gDspActiveCalls, 1, __ATOMIC_ACQ_REL);
    const OpenHDADspHook *hook = __atomic_load_n(&gDspHook, __ATOMIC_ACQUIRE);
    if (hook && hook->processInput) {
        hook->processInput(hook->context, isExternal, interleavedSamples, numFrames, numChannels, sampleRate);
    }
    __atomic_sub_fetch(&gDspActiveCalls, 1, __ATOMIC_RELEASE);
}

void dspNotifyReset(bool isInput, bool isExternal, uint32_t sampleRate) {
    if (!__atomic_load_n(&gDspHook, __ATOMIC_RELAXED)) return;
    __atomic_add_fetch(&gDspActiveCalls, 1, __ATOMIC_ACQ_REL);
    const OpenHDADspHook *hook = __atomic_load_n(&gDspHook, __ATOMIC_ACQUIRE);
    if (hook && hook->resetState) {
        hook->resetState(hook->context, isInput, isExternal, sampleRate);
    }
    __atomic_sub_fetch(&gDspActiveCalls, 1, __ATOMIC_RELEASE);
}

} // namespace OpenHDA

// ============================================================================
// OpenHDABootDriver: Early-boot PCI matcher that waits for IOAudioFamily
// ============================================================================
#define super IOService
OSDefineMetaClassAndStructors(OpenHDABootDriver, IOService)

bool OpenHDABootDriver::start(IOService *provider) {
    if (!super::start(provider)) return false;

    mPci = OSDynamicCast(IOPCIDevice, provider);
    if (!mPci) {
        IOLog("OpenHDA: boot driver provider is not IOPCIDevice\n");
        return false;
    }

    IOLog("OpenHDA: boot driver attached to PCI %04X:%04X, waiting for IOAudioFamily...\n",
          mPci->configRead16(kIOPCIConfigVendorID),
          mPci->configRead16(kIOPCIConfigDeviceID));

    // If IOAudioFamily is already loaded (e.g., manual kmutil load), bind immediately
    setProperty("OpenHDADspAttached", false);
    registerService();

    if (OpenHDA::IOAudioBridge::bind()) {
        tryBindAndStartAudio();
        return true;
    }

    mWorkLoop = IOWorkLoop::workLoop();
    if (!mWorkLoop) return false;

    mTimer = IOTimerEventSource::timerEventSource(this, &OpenHDABootDriver::onPollTimer);
    if (!mTimer || mWorkLoop->addEventSource(mTimer) != kIOReturnSuccess) {
        return false;
    }
    mTimer->setTimeoutMS(500);
    return true;
}

void OpenHDABootDriver::onPollTimer(OSObject *owner, IOTimerEventSource *) {
    auto *self = OSDynamicCast(OpenHDABootDriver, owner);
    if (self) self->tryBindAndStartAudio();
}

void OpenHDABootDriver::tryBindAndStartAudio() {
    if (mAudioDev) return;

    ++mPollTicks;

    // After ~2s, explicitly ask kernelmanagerd to demand-load IOAudioFamily from SystemKC
    // (needed when no USB audio device is plugged in at boot)
    if (!mRequestedLoad && mPollTicks >= 4) {
        mRequestedLoad = true;
        OpenHDA::IOAudioBridge::requestLoadFamily();
    }

    if (!OpenHDA::IOAudioBridge::bind()) {
        if (mPollTicks < 120 && mTimer) {
            mTimer->setTimeoutMS(500);
        } else {
            IOLog("OpenHDA: timed out waiting for IOAudioFamily after 60s\n");
        }
        return;
    }

    void *devMem = IOMalloc(sizeof(OpenHDA::DeviceImpl));
    if (!devMem) return;
    auto *devImpl = ::new (OpenHDA::DevPlacementTag{}, devMem) OpenHDA::DeviceImpl();

    mAudioDev = OpenHDA::IOAudioBridge::allocDevice(devImpl);
    if (!mAudioDev) {
        devImpl->~DeviceImpl();
        IOFree(devImpl, sizeof(OpenHDA::DeviceImpl));
        return;
    }

    if (!OpenHDA::IOAudioBridge::devInit(mAudioDev, nullptr)) {
        IOLog("OpenHDA: dynamic OpenHDADevice::init failed\n");
        reinterpret_cast<OSObject *>(mAudioDev)->release();
        mAudioDev = nullptr;
        return;
    }

    auto *devService = reinterpret_cast<IOService *>(mAudioDev);
    if (!devService->attach(mPci)) {
        IOLog("OpenHDA: failed to attach OpenHDADevice to IOPCIDevice\n");
        devService->release();
        mAudioDev = nullptr;
        return;
    }

    if (!OpenHDA::IOAudioBridge::devStart(mAudioDev, mPci)) {
        IOLog("OpenHDA: dynamic OpenHDADevice::start failed\n");
        devService->detach(mPci);
        devService->release();
        mAudioDev = nullptr;
        return;
    }

    IOLog("OpenHDA: delayed binding complete; OpenHDADevice started under PCI controller\n");
}

IOReturn OpenHDABootDriver::callPlatformFunction(const OSSymbol *functionName,
                                                 bool waitForFunction,
                                                 void *param1, void *param2,
                                                 void *param3, void *param4) {
    if (functionName) {
        if (functionName->isEqualTo(OpenHDA::kOpenHDARegisterDspHookFunc)) {
            const auto *hook = static_cast<const OpenHDA::OpenHDADspHook *>(param1);
            if (!OpenHDA::registerDspHook(hook)) return kIOReturnBadArgument;
            setProperty("OpenHDADspAttached", true);
            if (hook->name) setProperty("OpenHDADspName", hook->name);
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo(OpenHDA::kOpenHDAUnregisterDspHookFunc)) {
            const auto *hook = static_cast<const OpenHDA::OpenHDADspHook *>(param1);
            if (!OpenHDA::unregisterDspHook(hook)) return kIOReturnNotFound;
            setProperty("OpenHDADspAttached", false);
            removeProperty("OpenHDADspName");
            return kIOReturnSuccess;
        }
    }
    return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void OpenHDABootDriver::stop(IOService *provider) {
    OpenHDA::unregisterDspHook(nullptr);
    if (mTimer) {
        mTimer->cancelTimeout();
    }
    if (mAudioDev) {
        auto *devService = reinterpret_cast<IOService *>(mAudioDev);
        devService->terminate();
        devService->detach(mPci);
        devService->release();
        mAudioDev = nullptr;
    }
    super::stop(provider);
}

void OpenHDABootDriver::free() {
    if (mTimer) {
        if (mWorkLoop) mWorkLoop->removeEventSource(mTimer);
        mTimer->release();
        mTimer = nullptr;
    }
    OSSafeReleaseNULL(mWorkLoop);
    super::free();
}
