//
//  OpenHDADevice.hpp
//  OpenHDA
//
//  - OpenHDABootDriver (IOService): matches PCI Class 0x0403 at early boot (BootKC),
//    waits for SystemKernelExtensions.kc IOAudioFamily, dynamically binds via IOAudioBridge,
//    and attaches OpenHDADevice directly to the PCI controller.
//  - OpenHDA::DeviceImpl: owns HDAOpenTransport, HDACore, and OpenHDA::EngineImpl.
//

#ifndef OPENHDA_DEVICE_HPP
#define OPENHDA_DEVICE_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>
#include "IOAudioBridge.hpp"
#include "HDAOpenTransport.hpp"
#include "HDACore.hpp"
#include "OpenHDAEngine.hpp"

namespace OpenHDA {

class DeviceImpl {
public:
    DeviceImpl() = default;
    ~DeviceImpl() = default;

    bool     initHardware(DynamicAudioDeviceObj *owner, IOService *provider);
    void     onStop(IOService *provider);
    void     onFree();
    IOReturn performPowerStateChange(AudioDevicePowerState oldPowerState,
                                     AudioDevicePowerState newPowerState,
                                     UInt32 *microsecondsUntilComplete);

private:
    static void onInterrupt(OSObject *owner, IOInterruptEventSource *src, int count);
    static void onUnsolEvent(void *ctx, uint8_t cad, uint8_t tag);
    static void onStreamWrap(void *ctx, uint8_t streamIndex);
    static void onJackPoll(OSObject *owner, IOTimerEventSource *sender);

    DynamicAudioDeviceObj *mOwner     = nullptr;
    HDAOpenTransport       mTransport;
    HDACore                mCore;
    static constexpr uint32_t kMaxEngines = 4;
    bool                   addEndpointEngine(EndpointKind kind, uint8_t dmaSlot);
    void                   removeEndpointEngine(EndpointKind kind);
    bool                   hasEndpointEngine(EndpointKind kind) const;
    void                   syncJackStates();

    DynamicAudioEngineObj *mEngineObjs[kMaxEngines] = {};
    EngineImpl            *mEngines[kMaxEngines]    = {};
    uint32_t               mEngineCount             = 0;
    bool                   mAllowInput              = true;
    IOWorkLoop            *mWorkLoop  = nullptr;
    IOTimerEventSource    *mJackTimer = nullptr;
};

} // namespace OpenHDA

// Lightweight early-boot IOService injected via OpenCore EFI (zero IOAudioFamily link dep)
class OpenHDABootDriver : public IOService {
    OSDeclareDefaultStructors(OpenHDABootDriver)

public:
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual void free() override;
    virtual IOReturn callPlatformFunction(const OSSymbol *functionName,
                                          bool waitForFunction,
                                          void *param1, void *param2,
                                          void *param3, void *param4) override;

private:
    static void onPollTimer(OSObject *owner, IOTimerEventSource *sender);
    void        tryBindAndStartAudio();

    IOPCIDevice                     *mPci         = nullptr;
    IOWorkLoop                      *mWorkLoop    = nullptr;
    IOTimerEventSource              *mTimer       = nullptr;
    OpenHDA::DynamicAudioDeviceObj  *mAudioDev    = nullptr;
    uint32_t                         mPollTicks   = 0;
    bool                             mRequestedLoad = false;
};

#endif // OPENHDA_DEVICE_HPP
