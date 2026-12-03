//
//  IOAudioBridge.cpp
//  OpenHDA
//

#include "IOAudioBridge.hpp"
#include "OpenHDADevice.hpp"
#include "OpenHDAEngine.hpp"
#include <IOKit/IOLib.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSSymbol.h>

namespace OpenHDA {

namespace {
struct BridgePlacementTag {};
} // namespace
} // namespace OpenHDA

inline void *operator new(size_t, OpenHDA::BridgePlacementTag, void *ptr) noexcept {
    return ptr;
}

namespace OpenHDA {

bool               IOAudioBridge::sBound         = false;
const OSMetaClass *IOAudioBridge::sDevMC         = nullptr;
const OSMetaClass *IOAudioBridge::sEngMC         = nullptr;
const OSMetaClass *IOAudioBridge::sStrMC         = nullptr;
const OSMetaClass *IOAudioBridge::sLvlMC         = nullptr;
const OSMetaClass *IOAudioBridge::sTogMC         = nullptr;
void             **IOAudioBridge::sParentDevVptr = nullptr;
void             **IOAudioBridge::sParentEngVptr = nullptr;
void              *IOAudioBridge::sOurDevVtable[kIOAudioDeviceTotalSlots] = {};
void              *IOAudioBridge::sOurEngVtable[kIOAudioEngineTotalSlots] = {};

namespace {


inline void **objVptr(void *obj) {
    return *reinterpret_cast<void ***>(obj);
}

inline void *slotFn(void **vptr, size_t slot) {
    return vptr[slot - 2];
}

} // namespace

void IOAudioBridge::requestLoadFamily() {
    const OSReturn ret = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudioFamily");
    IOLog("OpenHDA: requested IOAudioFamily load (ret=0x%08X)\n", static_cast<unsigned>(ret));
}

void **IOAudioBridge::findEngineVptr(void **devVptr, void **strVptr, const OSMetaClass *engMC) {
    if (!devVptr || !strVptr || !engMC) return nullptr;

    uintptr_t lo = reinterpret_cast<uintptr_t>(devVptr);
    uintptr_t hi = reinterpret_cast<uintptr_t>(strVptr);
    if (lo > hi) { uintptr_t t = lo; lo = hi; hi = t; }
    if (hi - lo > 256u * 1024u) return nullptr;

    const uintptr_t refText = reinterpret_cast<uintptr_t>(slotFn(devVptr, Slot::GetMetaClass));
    using GetMetaFn = const OSMetaClass *(*)(void *);

    auto checkCand = [&](void **cand) -> bool {
        if (cand[-2] != nullptr || cand[-1] != nullptr) return false;
        const uintptr_t fnAddr = reinterpret_cast<uintptr_t>(slotFn(cand, Slot::GetMetaClass));
        const uintptr_t delta  = (fnAddr > refText) ? (fnAddr - refText) : (refText - fnAddr);
        if (delta == 0 || delta > 512u * 1024u) return false;
        return reinterpret_cast<GetMetaFn>(fnAddr)(nullptr) == engMC;
    };

    // Fast-path: check verified IOAudioFamily 740.1 relative offset (+0xB30) before scanning
    const uintptr_t knownAddr = reinterpret_cast<uintptr_t>(devVptr) + 0xB30u;
    if (knownAddr > lo && knownAddr + 16 < hi) {
        auto **knownCand = reinterpret_cast<void **>(knownAddr);
        if (checkCand(knownCand)) {
            IOLog("OpenHDA: resolved IOAudioEngine vtable at verified offset +0xB30\n");
            return knownCand;
        }
    }

    for (uintptr_t addr = lo + 16; addr + 16 < hi; addr += 8) {
        auto **cand = reinterpret_cast<void **>(addr);
        if (checkCand(cand)) {
            IOLog("OpenHDA: resolved IOAudioEngine vtable via scan (delta=+0x%llX)\n",
                  static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(devVptr)));
            return cand;
        }
    }
    return nullptr;
}

bool IOAudioBridge::bind() {
    if (sBound) return true;

    auto lookupMC = [](const char *name) -> const OSMetaClass * {
        const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
        if (!sym) return nullptr;
        const OSMetaClass *mc = OSMetaClass::getMetaClassWithName(sym);
        sym->release();
        return mc;
    };

    sDevMC = lookupMC("IOAudioDevice");
    sEngMC = lookupMC("IOAudioEngine");
    sStrMC = lookupMC("IOAudioStream");
    sLvlMC = lookupMC("IOAudioLevelControl");
    sTogMC = lookupMC("IOAudioToggleControl");

    if (!sDevMC || !sEngMC || !sStrMC || !sLvlMC || !sTogMC) {
        return false;
    }

    // Probe live vtable pointers from concrete classes
    OSObject *tmpDev = sDevMC->alloc();
    OSObject *tmpStr = sStrMC->alloc();
    if (!tmpDev || !tmpStr) {
        if (tmpDev) tmpDev->release();
        if (tmpStr) tmpStr->release();
        return false;
    }
    sParentDevVptr = objVptr(tmpDev);
    void **strVptr = objVptr(tmpStr);
    tmpDev->release();
    tmpStr->release();

    // Locate abstract IOAudioEngine vtable dynamically between devVptr and strVptr
    sParentEngVptr = findEngineVptr(sParentDevVptr, strVptr, sEngMC);
    if (!sParentEngVptr) {
        IOLog("OpenHDA: failed to locate IOAudioEngine vtable dynamically\n");
        return false;
    }

    // Clone full parent vtables (including 2-slot Itanium header at [-2], [-1])
    memcpy(sOurDevVtable, sParentDevVptr - 2, kIOAudioDeviceTotalSlots * sizeof(void *));
    memcpy(sOurEngVtable, sParentEngVptr - 2, kIOAudioEngineTotalSlots * sizeof(void *));

    // Patch overridden slots on OpenHDADevice vtable
    sOurDevVtable[Slot::D1_Dtor]                = reinterpret_cast<void *>(&hookDevD1);
    sOurDevVtable[Slot::D0_Dtor]                = reinterpret_cast<void *>(&hookDevD0);
    sOurDevVtable[Slot::GetMetaClass]           = reinterpret_cast<void *>(&hookDevGetMetaClass);
    sOurDevVtable[Slot::Free]                   = reinterpret_cast<void *>(&hookDevFree);
    sOurDevVtable[Slot::Stop]                   = reinterpret_cast<void *>(&hookDevStop);
    sOurDevVtable[Slot::Dev_InitHardware]       = reinterpret_cast<void *>(&hookDevInitHardware);
    sOurDevVtable[Slot::Dev_PerformPowerChange] = reinterpret_cast<void *>(&hookDevPerformPowerChange);

    // Patch overridden slots on OpenHDAEngine vtable
    sOurEngVtable[Slot::D1_Dtor]                      = reinterpret_cast<void *>(&hookEngD1);
    sOurEngVtable[Slot::D0_Dtor]                      = reinterpret_cast<void *>(&hookEngD0);
    sOurEngVtable[Slot::GetMetaClass]                 = reinterpret_cast<void *>(&hookEngGetMetaClass);
    sOurEngVtable[Slot::Free]                         = reinterpret_cast<void *>(&hookEngFree);
    sOurEngVtable[Slot::InitWithDict]                 = reinterpret_cast<void *>(&hookEngInit);
    sOurEngVtable[Slot::Stop]                         = reinterpret_cast<void *>(&hookEngStop);
    sOurEngVtable[Slot::Eng_InitHardware]             = reinterpret_cast<void *>(&hookEngInitHardware);
    sOurEngVtable[Slot::Eng_GetCurrentSampleFrame]    = reinterpret_cast<void *>(&hookEngGetCurrentSampleFrame);
    sOurEngVtable[Slot::Eng_PerformAudioEngineStart]  = reinterpret_cast<void *>(&hookEngStart);
    sOurEngVtable[Slot::Eng_PerformAudioEngineStop]   = reinterpret_cast<void *>(&hookEngStopEngine);
    sOurEngVtable[Slot::Eng_MixOutputSamples]         = reinterpret_cast<void *>(&hookEngMixOutput);
    sOurEngVtable[Slot::Eng_EraseOutputSamples]       = reinterpret_cast<void *>(&hookEngEraseOutput);
    sOurEngVtable[Slot::Eng_ClipOutputSamples]        = reinterpret_cast<void *>(&hookEngClipOutput);
    sOurEngVtable[Slot::Eng_GetLocalUniqueID]         = reinterpret_cast<void *>(&hookEngGetLocalUniqueID);
    sOurEngVtable[Slot::Eng_ConvertInputSamples]      = reinterpret_cast<void *>(&hookEngConvertInput);
    sOurEngVtable[Slot::Eng_PerformFormatChangeExt]   = reinterpret_cast<void *>(&hookEngPerformFormatChangeExt);
    sOurEngVtable[Slot::Eng_PerformFormatChange]      = reinterpret_cast<void *>(&hookEngPerformFormatChange);

    // Use live postModLoad-registered sDevMC / sEngMC directly so className OSSymbol is valid

    sBound = true;
    IOLog("OpenHDA: dynamically bound to SystemKernelExtensions.kc IOAudioFamily!\n");
    return true;
}

DynamicAudioDeviceObj *IOAudioBridge::allocDevice(DeviceImpl *impl) {
    if (!sBound || !sDevMC) return nullptr;
    void *mem = IOMalloc(sizeof(DynamicAudioDeviceObj));
    if (!mem) return nullptr;
    bzero(mem, sizeof(DynamicAudioDeviceObj));
    ::new (BridgePlacementTag{}, mem) IOService();
    auto *obj = static_cast<DynamicAudioDeviceObj *>(mem);
    *reinterpret_cast<void ***>(obj) = &sOurDevVtable[2];
    obj->impl = impl;
    sDevMC->instanceConstructed();
    return obj;
}

DynamicAudioEngineObj *IOAudioBridge::allocEngine(EngineImpl *impl) {
    if (!sBound || !sEngMC) return nullptr;
    void *mem = IOMalloc(sizeof(DynamicAudioEngineObj));
    if (!mem) return nullptr;
    bzero(mem, sizeof(DynamicAudioEngineObj));
    ::new (BridgePlacementTag{}, mem) IOService();
    auto *obj = static_cast<DynamicAudioEngineObj *>(mem);
    *reinterpret_cast<void ***>(obj) = &sOurEngVtable[2];
    obj->impl = impl;
    sEngMC->instanceConstructed();
    return obj;
}

OSObject *IOAudioBridge::allocStream()        { return sStrMC ? sStrMC->alloc() : nullptr; }
OSObject *IOAudioBridge::allocLevelControl()  { return sLvlMC ? sLvlMC->alloc() : nullptr; }
OSObject *IOAudioBridge::allocToggleControl() { return sTogMC ? sTogMC->alloc() : nullptr; }

// --- Typed virtual dispatch helpers ---
bool IOAudioBridge::devInit(DynamicAudioDeviceObj *dev, OSDictionary *props) {
    using Fn = bool (*)(void *, OSDictionary *);
    return reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::InitWithDict))(dev, props);
}

bool IOAudioBridge::devStart(DynamicAudioDeviceObj *dev, IOService *provider) {
    using Fn = bool (*)(void *, IOService *);
    return reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Start))(dev, provider);
}

IOWorkLoop *IOAudioBridge::devGetWorkLoop(DynamicAudioDeviceObj *dev) {
    using Fn = IOWorkLoop *(*)(const void *);
    return reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::GetWorkLoop))(dev);
}

void IOAudioBridge::devSetName(DynamicAudioDeviceObj *dev, const char *name) {
    using Fn = void (*)(void *, const char *);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Dev_SetDeviceName))(dev, name);
}

void IOAudioBridge::devSetShortName(DynamicAudioDeviceObj *dev, const char *name) {
    using Fn = void (*)(void *, const char *);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Dev_SetDeviceShortName))(dev, name);
}

void IOAudioBridge::devSetManufacturer(DynamicAudioDeviceObj *dev, const char *name) {
    using Fn = void (*)(void *, const char *);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Dev_SetManufacturerName))(dev, name);
}

void IOAudioBridge::devSetTransportType(DynamicAudioDeviceObj *dev, UInt32 transportType) {
    using Fn = void (*)(void *, UInt32);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Dev_SetDeviceTransportType))(dev, transportType);
}

void IOAudioBridge::devFlushAudioControls(DynamicAudioDeviceObj *dev) {
    using Fn = void (*)(void *);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Dev_FlushAudioControls))(dev);
}

void IOAudioBridge::devSetFamilyManagePower(DynamicAudioDeviceObj *dev, bool manage) {
    using Fn = void (*)(void *, bool);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Dev_SetFamilyManagePower))(dev, manage);
}

IOReturn IOAudioBridge::devActivateEngine(DynamicAudioDeviceObj *dev, DynamicAudioEngineObj *eng) {
    using Fn = IOReturn (*)(void *, void *);
    return reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Dev_ActivateAudioEngine))(dev, eng);
}

bool IOAudioBridge::engInit(DynamicAudioEngineObj *eng, OSDictionary *props) {
    using Fn = bool (*)(void *, OSDictionary *);
    return reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::InitWithDict))(eng, props);
}

void IOAudioBridge::engSetDescription(DynamicAudioEngineObj *eng, const char *desc) {
    using Fn = void (*)(void *, const char *);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetDescription))(eng, desc);
}

void IOAudioBridge::engSetNumSampleFramesPerBuffer(DynamicAudioEngineObj *eng, UInt32 frames) {
    using Fn = void (*)(void *, UInt32);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetNumSampleFramesPerBuf))(eng, frames);
}

void IOAudioBridge::engSetState(DynamicAudioEngineObj *eng, UInt32 state) {
    using Fn = void (*)(void *, UInt32);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetState))(eng, state);
}

void IOAudioBridge::engSetSampleLatency(DynamicAudioEngineObj *eng, UInt32 numSamples) {
    using Fn = void (*)(void *, UInt32);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetSampleLatency))(eng, numSamples);
}

void IOAudioBridge::engSetClockIsStable(DynamicAudioEngineObj *eng, bool stable) {
    using Fn = void (*)(void *, bool);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetClockIsStable))(eng, stable);
}

void IOAudioBridge::engSendFormatChangeNotification(DynamicAudioEngineObj *eng, OSObject *stream) {
    using Fn = void (*)(void *, OSObject *);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SendFormatChangeNotif))(eng, stream);
}

void IOAudioBridge::engSetSampleRate(DynamicAudioEngineObj *eng, const IOAudioSampleRate *rate) {
    using Fn = void (*)(void *, const IOAudioSampleRate *);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetSampleRate))(eng, rate);
}

void IOAudioBridge::engSetSampleOffset(DynamicAudioEngineObj *eng, UInt32 offset) {
    using Fn = void (*)(void *, UInt32);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetSampleOffset))(eng, offset);
}

void IOAudioBridge::engSetRunEraseHead(DynamicAudioEngineObj *eng, bool run) {
    using Fn = void (*)(void *, bool);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_SetRunEraseHead))(eng, run);
}

IOReturn IOAudioBridge::engAddAudioStream(DynamicAudioEngineObj *eng, OSObject *stream) {
    using Fn = IOReturn (*)(void *, OSObject *);
    return reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_AddAudioStream))(eng, stream);
}

IOReturn IOAudioBridge::engAddDefaultAudioControl(DynamicAudioEngineObj *eng, OSObject *ctrl) {
    using Fn = IOReturn (*)(void *, OSObject *);
    return reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_AddDefaultAudioControl))(eng, ctrl);
}

void IOAudioBridge::engTakeTimeStamp(DynamicAudioEngineObj *eng, bool incrementLoopCount, AbsoluteTime *ts) {
    using Fn = void (*)(void *, bool, AbsoluteTime *);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Eng_TakeTimeStamp))(eng, incrementLoopCount, ts);
}

bool IOAudioBridge::strInitWithAudioEngine(OSObject *stream, DynamicAudioEngineObj *eng,
                                           IOAudioStreamDirection dir, UInt32 startCh, const char *desc) {
    using Fn = bool (*)(void *, void *, IOAudioStreamDirection, UInt32, const char *, OSDictionary *);
    return reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_InitWithAudioEngine))(stream, eng, dir, startCh, desc, nullptr);
}

void IOAudioBridge::strSetSampleBuffer(OSObject *stream, void *buf, UInt32 size) {
    using Fn = void (*)(void *, void *, UInt32);
    reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_SetSampleBuffer))(stream, buf, size);
}

void IOAudioBridge::strSetMixBuffer(OSObject *stream, void *buf, UInt32 size) {
    using Fn = void (*)(void *, void *, UInt32);
    reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_SetMixBuffer))(stream, buf, size);
}

UInt32 IOAudioBridge::strGetMixBufferSize(OSObject *stream) {
    using Fn = UInt32 (*)(void *);
    return reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_GetMixBufferSize))(stream);
}

void IOAudioBridge::strSetTerminalType(OSObject *stream, UInt32 terminalType) {
    using Fn = void (*)(void *, UInt32);
    reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_SetTerminalType))(stream, terminalType);
}

void IOAudioBridge::strAddAvailableFormat(OSObject *stream, const IOAudioStreamFormat *fmt,
                                          const IOAudioSampleRate *minRate, const IOAudioSampleRate *maxRate,
                                          const AudioIOFunction *ioFuncList, UInt32 numIOFuncs) {
    using Fn = void (*)(void *, const IOAudioStreamFormat *, const IOAudioSampleRate *, const IOAudioSampleRate *, const AudioIOFunction *, UInt32);
    reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_AddAvailableFormat))(stream, fmt, minRate, maxRate, ioFuncList, numIOFuncs);
}

IOReturn IOAudioBridge::strSetFormat(OSObject *stream, const IOAudioStreamFormat *fmt, bool callDriver) {
    using Fn = IOReturn (*)(void *, const IOAudioStreamFormat *, bool);
    return reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_SetFormat))(stream, fmt, callDriver);
}

void IOAudioBridge::strSetStreamAvailable(OSObject *stream, bool available) {
    using Fn = void (*)(void *, bool);
    reinterpret_cast<Fn>(slotFn(objVptr(stream), Slot::Str_SetStreamAvailable))(stream, available);
}

bool IOAudioBridge::lvlInit(OSObject *ctrl, SInt32 initVal, SInt32 minVal, SInt32 maxVal,
                            IOFixed minDB, IOFixed maxDB, UInt32 chID, const char *chName,
                            UInt32 cntrlID, UInt32 usage) {
    using Fn = bool (*)(void *, SInt32, SInt32, SInt32, IOFixed, IOFixed, UInt32, const char *, UInt32, UInt32, UInt32, OSDictionary *);
    return reinterpret_cast<Fn>(slotFn(objVptr(ctrl), Slot::Lvl_Init))(
        ctrl, initVal, minVal, maxVal, minDB, maxDB, chID, chName, cntrlID,
        kIOAudioLevelControlSubTypeVolume, usage, nullptr);
}

bool IOAudioBridge::togInit(OSObject *ctrl, bool initVal, UInt32 chID, const char *chName,
                            UInt32 cntrlID, UInt32 usage) {
    return togInitSubType(ctrl, initVal, chID, chName, cntrlID, kIOAudioToggleControlSubTypeMute, usage);
}

bool IOAudioBridge::togInitSubType(OSObject *ctrl, bool initVal, UInt32 chID, const char *chName,
                                   UInt32 cntrlID, UInt32 subType, UInt32 usage) {
    using Fn = bool (*)(void *, bool, UInt32, const char *, UInt32, UInt32, UInt32, OSDictionary *);
    return reinterpret_cast<Fn>(slotFn(objVptr(ctrl), Slot::Tog_Init))(
        ctrl, initVal, chID, chName, cntrlID, subType, usage, nullptr);
}

void IOAudioBridge::ctlSetIntValueChangeHandler(OSObject *ctrl, AudioControlIntHandler handler, OSObject *target) {
    using Fn = void (*)(void *, AudioControlIntHandler, OSObject *);
    reinterpret_cast<Fn>(slotFn(objVptr(ctrl), Slot::Ctl_SetIntValueChangeHandler))(ctrl, handler, target);
}

void IOAudioBridge::ctlSetReadOnlyFlag(OSObject *ctrl) {
    if (!ctrl) return;
    using Fn = void (*)(void *);
    reinterpret_cast<Fn>(slotFn(objVptr(ctrl), Slot::Ctl_SetReadOnlyFlag))(ctrl);
}

IOReturn IOAudioBridge::ctlHardwareValueChanged(OSObject *ctrl, SInt32 newVal) {
    if (!ctrl) return kIOReturnBadArgument;
    OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(newVal), 32);
    if (!num) return kIOReturnNoMemory;
    using Fn = IOReturn (*)(void *, OSObject *);
    const IOReturn ret = reinterpret_cast<Fn>(slotFn(objVptr(ctrl), Slot::Ctl_HardwareValueChanged))(ctrl, num);
    num->release();
    return ret;
}

UInt32 IOAudioBridge::ctlGetChannelID(IOAudioControl *ctrl) {
    using Fn = UInt32 (*)(void *);
    return reinterpret_cast<Fn>(slotFn(objVptr(ctrl), Slot::Ctl_GetChannelID))(ctrl);
}

// --- Dynamic vtable hooks ---
const OSMetaClass *IOAudioBridge::hookDevGetMetaClass(void *) { return sDevMC; }

void IOAudioBridge::hookDevD1(void *self) {
    auto *obj = static_cast<DynamicAudioDeviceObj *>(self);
    if (obj->impl) {
        obj->impl->~DeviceImpl();
        IOFree(obj->impl, sizeof(DeviceImpl));
        obj->impl = nullptr;
    }
    using Fn = void (*)(void *);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::D1_Dtor))(self);
}

void IOAudioBridge::hookDevD0(void *self) {
    hookDevD1(self);
    IOFree(self, sizeof(DynamicAudioDeviceObj));
}

void IOAudioBridge::hookDevFree(void *self) {
    auto *obj = static_cast<DynamicAudioDeviceObj *>(self);
    if (obj->impl) obj->impl->onFree();
    using Fn = void (*)(void *);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Free))(self);
}

void IOAudioBridge::hookDevStop(void *self, IOService *provider) {
    auto *obj = static_cast<DynamicAudioDeviceObj *>(self);
    if (obj->impl) obj->impl->onStop(provider);
    using Fn = void (*)(void *, IOService *);
    reinterpret_cast<Fn>(slotFn(sParentDevVptr, Slot::Stop))(self, provider);
}

bool IOAudioBridge::hookDevInitHardware(void *self, IOService *provider) {
    using SuperFn = bool (*)(void *, IOService *);
    if (!reinterpret_cast<SuperFn>(slotFn(sParentDevVptr, Slot::Dev_InitHardware))(self, provider)) {
        return false;
    }
    auto *obj = static_cast<DynamicAudioDeviceObj *>(self);
    return obj->impl ? obj->impl->initHardware(obj, provider) : false;
}

IOReturn IOAudioBridge::hookDevPerformPowerChange(void *self, AudioDevicePowerState oldState,
                                                  AudioDevicePowerState newState, UInt32 *us) {
    auto *obj = static_cast<DynamicAudioDeviceObj *>(self);
    return obj->impl ? obj->impl->performPowerStateChange(oldState, newState, us) : kIOReturnSuccess;
}

const OSMetaClass *IOAudioBridge::hookEngGetMetaClass(void *) { return sEngMC; }

void IOAudioBridge::hookEngD1(void *self) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    if (obj->impl) {
        obj->impl->~EngineImpl();
        IOFree(obj->impl, sizeof(EngineImpl));
        obj->impl = nullptr;
    }
    using Fn = void (*)(void *);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::D1_Dtor))(self);
}

void IOAudioBridge::hookEngD0(void *self) {
    hookEngD1(self);
    IOFree(self, sizeof(DynamicAudioEngineObj));
}

bool IOAudioBridge::hookEngInit(void *self, OSDictionary *props) {
    using Fn = bool (*)(void *, OSDictionary *);
    return reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::InitWithDict))(self, props);
}

void IOAudioBridge::hookEngFree(void *self) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    if (obj->impl) obj->impl->onFree();
    using Fn = void (*)(void *);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Free))(self);
}

void IOAudioBridge::hookEngStop(void *self, IOService *provider) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    if (obj->impl) obj->impl->performAudioEngineStop();
    using Fn = void (*)(void *, IOService *);
    reinterpret_cast<Fn>(slotFn(sParentEngVptr, Slot::Stop))(self, provider);
}

bool IOAudioBridge::hookEngInitHardware(void *self, IOService *provider) {
    using SuperFn = bool (*)(void *, IOService *);
    if (!reinterpret_cast<SuperFn>(slotFn(sParentEngVptr, Slot::Eng_InitHardware))(self, provider)) {
        return false;
    }
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->initHardware(obj, provider) : false;
}

UInt32 IOAudioBridge::hookEngGetCurrentSampleFrame(void *self) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->getCurrentSampleFrame() : 0;
}

IOReturn IOAudioBridge::hookEngStart(void *self) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->performAudioEngineStart() : kIOReturnNotReady;
}

IOReturn IOAudioBridge::hookEngStopEngine(void *self) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->performAudioEngineStop() : kIOReturnSuccess;
}

IOReturn IOAudioBridge::hookEngMixOutput(void *self, const void *sourceBuf, void *mixBuf,
                                         UInt32 firstFrame, UInt32 numFrames,
                                         const IOAudioStreamFormat *fmt, void *stream) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    if (obj && obj->impl) obj->impl->noteMixCall();
    using SuperFn = IOReturn (*)(void *, const void *, void *, UInt32, UInt32, const IOAudioStreamFormat *, void *);
    return reinterpret_cast<SuperFn>(slotFn(sParentEngVptr, Slot::Eng_MixOutputSamples))(
        self, sourceBuf, mixBuf, firstFrame, numFrames, fmt, stream);
}

IOReturn IOAudioBridge::hookEngEraseOutput(void *self, const void *mixBuf, void *sampleBuf,
                                           UInt32 firstFrame, UInt32 numFrames,
                                           const IOAudioStreamFormat *fmt, void *stream) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    if (obj && obj->impl) {
        return obj->impl->eraseOutputSamples(mixBuf, sampleBuf, firstFrame, numFrames, fmt, stream);
    }
    return kIOReturnSuccess;
}

OSString *IOAudioBridge::hookEngGetLocalUniqueID(void *self) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    if (obj && obj->impl) {
        return OSString::withCString(obj->impl->localUniqueId());
    }
    using SuperFn = OSString *(*)(void *);
    return reinterpret_cast<SuperFn>(slotFn(sParentEngVptr, Slot::Eng_GetLocalUniqueID))(self);
}

IOReturn IOAudioBridge::hookEngClipOutput(void *self, const void *mixBuf, void *sampleBuf,
                                          UInt32 firstFrame, UInt32 numFrames,
                                          const IOAudioStreamFormat *fmt, void *stream) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->clipOutputSamples(mixBuf, sampleBuf, firstFrame, numFrames, fmt, stream) : kIOReturnSuccess;
}

IOReturn IOAudioBridge::hookEngConvertInput(void *self, const void *sampleBuf, void *destBuf,
                                            UInt32 firstFrame, UInt32 numFrames,
                                            const IOAudioStreamFormat *fmt, void *stream) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->convertInputSamples(sampleBuf, destBuf, firstFrame, numFrames, fmt, stream) : kIOReturnSuccess;
}

IOReturn IOAudioBridge::hookEngPerformFormatChangeExt(void *self, void *stream,
                                                      const IOAudioStreamFormat *newFmt,
                                                      const IOAudioStreamFormatExtension *,
                                                      const IOAudioSampleRate *newRate) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->performFormatChange(stream, newFmt, newRate) : kIOReturnSuccess;
}

IOReturn IOAudioBridge::hookEngPerformFormatChange(void *self, void *stream,
                                                   const IOAudioStreamFormat *newFmt,
                                                   const IOAudioSampleRate *newRate) {
    auto *obj = static_cast<DynamicAudioEngineObj *>(self);
    return obj->impl ? obj->impl->performFormatChange(stream, newFmt, newRate) : kIOReturnSuccess;
}

} // namespace OpenHDA
