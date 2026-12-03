//
//  IOAudioBridge.hpp
//  OpenHDA
//
//  Zero-link-dependency runtime dynamic binder for com.apple.iokit.IOAudioFamily.
//  Allows OpenHDA.kext to be injected cleanly via OpenCore EFI (BootKernelExtensions.kc)
//  while binding dynamically to Apple's native IOAudioFamily once SystemKernelExtensions.kc
//  loads — keeping SIP enabled AND preserving AppleUSBAudio (USB audio).
//
//  All vtable slot indices are ABI-verified against macOS 26.7.1 IOAudioFamily 740.1.
//

#ifndef OPENHDA_IOAUDIO_BRIDGE_HPP
#define OPENHDA_IOAUDIO_BRIDGE_HPP

#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/audio/IOAudioTypes.h>
#include <libkern/c++/OSMetaClass.h>
#include <stdint.h>

class IOAudioControl;
struct _IOAudioStreamFormatExtension;
typedef struct _IOAudioStreamFormatExtension IOAudioStreamFormatExtension;

namespace OpenHDA {

// Matches Apple's enum _AudioDevicePowerState in IOAudioDevice.h without pulling in IOAudioDevice.h
enum AudioDevicePowerState : uint32_t {
    kAudioDeviceSleep  = 0,
    kAudioDeviceIdle   = 1,
    kAudioDeviceActive = 2,
};

// ABI-verified instance sizes & vtable slot counts (macOS 26.7.1 IOAudioFamily 740.1)
static constexpr size_t kIOAudioDeviceSize       = 0xE0;   // 224 bytes
static constexpr size_t kIOAudioEngineSize       = 0x118;  // 280 bytes
static constexpr size_t kIOAudioDeviceTotalSlots = 326;    // 2 header + 324 fn slots
static constexpr size_t kIOAudioEngineTotalSlots = 385;    // 2 header + 383 fn slots

// Exact vtable slot numbers (0-based from vtable start; vptr points to slot 2)
namespace Slot {
    // Inherited OSObject / IOService slots
    static constexpr size_t D1_Dtor            = 2;
    static constexpr size_t D0_Dtor            = 3;
    static constexpr size_t GetMetaClass       = 9;
    static constexpr size_t Free               = 20;
    static constexpr size_t InitWithDict       = 75;
    static constexpr size_t Start              = 186;
    static constexpr size_t Stop               = 187;
    static constexpr size_t GetWorkLoop        = 211;

    // IOAudioDevice
    static constexpr size_t Dev_SetDeviceTransportType = 268;
    static constexpr size_t Dev_InitHardware           = 300;
    static constexpr size_t Dev_SetDeviceName        = 301;
    static constexpr size_t Dev_SetDeviceShortName   = 302;
    static constexpr size_t Dev_SetManufacturerName  = 303;
    static constexpr size_t Dev_ActivateAudioEngine  = 305;
    static constexpr size_t Dev_SetFamilyManagePower = 308;
    static constexpr size_t Dev_PerformPowerChange   = 310;
    static constexpr size_t Dev_FlushAudioControls   = 317;

    // IOAudioEngine
    static constexpr size_t Eng_PerformFormatChangeExt    = 268;
    static constexpr size_t Eng_EraseOutputSamples        = 273;
    static constexpr size_t Eng_SetClockIsStable          = 274;
    static constexpr size_t Eng_InitHardware              = 318;
    static constexpr size_t Eng_SetDescription            = 321;
    static constexpr size_t Eng_AddAudioStream            = 322;
    static constexpr size_t Eng_GetCurrentSampleFrame     = 329;
    static constexpr size_t Eng_PerformAudioEngineStart   = 334;
    static constexpr size_t Eng_PerformAudioEngineStop    = 335;
    static constexpr size_t Eng_MixOutputSamples          = 346;
    static constexpr size_t Eng_ClipOutputSamples         = 347;
    static constexpr size_t Eng_ConvertInputSamples       = 349;
    static constexpr size_t Eng_TakeTimeStamp             = 350;
    static constexpr size_t Eng_PerformFormatChange       = 353;
    static constexpr size_t Eng_AddDefaultAudioControl    = 357;
    static constexpr size_t Eng_SetNumSampleFramesPerBuf  = 362;
    static constexpr size_t Eng_SetState                  = 364;
    static constexpr size_t Eng_GetLocalUniqueID          = 361;
    static constexpr size_t Eng_SetSampleRate             = 365;
    static constexpr size_t Eng_SetSampleLatency          = 366;
    static constexpr size_t Eng_SetSampleOffset           = 369;
    static constexpr size_t Eng_SetRunEraseHead           = 370;
    static constexpr size_t Eng_SendFormatChangeNotif     = 374;

    // IOAudioStream
    static constexpr size_t Str_SetTerminalType     = 274;
    static constexpr size_t Str_InitWithAudioEngine = 316;
    static constexpr size_t Str_SetSampleBuffer     = 318;
    static constexpr size_t Str_SetMixBuffer        = 321;
    static constexpr size_t Str_GetMixBufferSize    = 323;
    static constexpr size_t Str_SetFormat           = 329;
    static constexpr size_t Str_AddAvailableFormat  = 333;
    static constexpr size_t Str_SetStreamAvailable  = 339;

    // IOAudioControl (shared by Level & Toggle)
    static constexpr size_t Ctl_SetReadOnlyFlag          = 269;
    static constexpr size_t Ctl_SetIntValueChangeHandler = 299;
    static constexpr size_t Ctl_HardwareValueChanged     = 306;
    static constexpr size_t Ctl_GetChannelID             = 312;

    // IOAudioLevelControl / IOAudioToggleControl
    static constexpr size_t Lvl_Init = 348;
    static constexpr size_t Tog_Init = 348;
} // namespace Slot

// Function pointer types for virtual dispatch
// Matches SDK IOAudioControl::IntValueChangeHandler (slot 299, 4-arg overload)
using AudioControlIntHandler = IOReturn (*)(OSObject *target, IOAudioControl *audioControl, SInt32 oldValue, SInt32 newValue);
using AudioIOFunction        = IOReturn (*)(const void *mixBuf, void *sampleBuf, UInt32 firstSampleFrame, UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat, OSObject *audioStream);

// Forward declarations for our clean C++ impl classes
class DeviceImpl;
class EngineImpl;

// Runtime-subclassed IOKit objects (exact parent prefix + impl pointer)
struct DynamicAudioDeviceObj {
    uint8_t     superBytes[kIOAudioDeviceSize];
    DeviceImpl *impl;
};

struct DynamicAudioEngineObj {
    uint8_t     superBytes[kIOAudioEngineSize];
    EngineImpl *impl;
};

static_assert(sizeof(DynamicAudioDeviceObj) == kIOAudioDeviceSize + sizeof(void *), "Device layout drift");
static_assert(sizeof(DynamicAudioEngineObj) == kIOAudioEngineSize + sizeof(void *), "Engine layout drift");

class IOAudioBridge {
public:
    // Request kernelmanagerd/XNU to load com.apple.iokit.IOAudioFamily if not yet loaded
    static void requestLoadFamily();

    // Try binding to loaded IOAudioFamily. Returns true once all MetaClasses & vtables are bound.
    static bool bind();
    static bool isBound() { return sBound; }

    // Allocate our dynamic subclasses (registered as real OSMetaClass children of IOAudioDevice/Engine)
    static DynamicAudioDeviceObj *allocDevice(DeviceImpl *impl);
    static DynamicAudioEngineObj *allocEngine(EngineImpl *impl);

    // Allocate concrete IOAudioFamily objects via their live OSMetaClass
    static OSObject *allocStream();
    static OSObject *allocLevelControl();
    static OSObject *allocToggleControl();

    // --- Clean typed wrappers over live vtable slots ---
    // IOService / IOAudioDevice
    static bool        devInit(DynamicAudioDeviceObj *dev, OSDictionary *props);
    static bool        devStart(DynamicAudioDeviceObj *dev, IOService *provider);
    static IOWorkLoop *devGetWorkLoop(DynamicAudioDeviceObj *dev);
    static void        devSetName(DynamicAudioDeviceObj *dev, const char *name);
    static void        devSetShortName(DynamicAudioDeviceObj *dev, const char *name);
    static void        devSetManufacturer(DynamicAudioDeviceObj *dev, const char *name);
    static void        devSetTransportType(DynamicAudioDeviceObj *dev, UInt32 transportType);
    static void        devSetFamilyManagePower(DynamicAudioDeviceObj *dev, bool manage);
    static void        devFlushAudioControls(DynamicAudioDeviceObj *dev);
    static IOReturn    devActivateEngine(DynamicAudioDeviceObj *dev, DynamicAudioEngineObj *eng);

    // IOAudioEngine
    static bool     engInit(DynamicAudioEngineObj *eng, OSDictionary *props);
    static void     engSetDescription(DynamicAudioEngineObj *eng, const char *desc);
    static void     engSetNumSampleFramesPerBuffer(DynamicAudioEngineObj *eng, UInt32 frames);
    static void     engSetState(DynamicAudioEngineObj *eng, UInt32 state);
    static void     engSetSampleRate(DynamicAudioEngineObj *eng, const IOAudioSampleRate *rate);
    static void     engSetSampleLatency(DynamicAudioEngineObj *eng, UInt32 numSamples);
    static void     engSetClockIsStable(DynamicAudioEngineObj *eng, bool stable);
    static void     engSendFormatChangeNotification(DynamicAudioEngineObj *eng, OSObject *stream);
    static void     engSetSampleOffset(DynamicAudioEngineObj *eng, UInt32 offset);
    static void     engSetRunEraseHead(DynamicAudioEngineObj *eng, bool run);
    static IOReturn engAddAudioStream(DynamicAudioEngineObj *eng, OSObject *stream);
    static IOReturn engAddDefaultAudioControl(DynamicAudioEngineObj *eng, OSObject *ctrl);
    static void     engTakeTimeStamp(DynamicAudioEngineObj *eng, bool incrementLoopCount = true, AbsoluteTime *ts = nullptr);

    // IOAudioStream
    static bool     strInitWithAudioEngine(OSObject *stream, DynamicAudioEngineObj *eng,
                                           IOAudioStreamDirection dir, UInt32 startCh, const char *desc);
    static void     strSetSampleBuffer(OSObject *stream, void *buf, UInt32 size);
    static void     strSetMixBuffer(OSObject *stream, void *buf, UInt32 size);
    static UInt32   strGetMixBufferSize(OSObject *stream);
    static void     strSetTerminalType(OSObject *stream, UInt32 terminalType);
    static void     strAddAvailableFormat(OSObject *stream, const IOAudioStreamFormat *fmt,
                                          const IOAudioSampleRate *minRate, const IOAudioSampleRate *maxRate,
                                          const AudioIOFunction *ioFuncList = nullptr, UInt32 numIOFuncs = 0);
    static IOReturn strSetFormat(OSObject *stream, const IOAudioStreamFormat *fmt, bool callDriver);
    static void     strSetStreamAvailable(OSObject *stream, bool available);

    // IOAudioLevelControl / IOAudioToggleControl / IOAudioControl
    static bool     lvlInit(OSObject *ctrl, SInt32 initVal, SInt32 minVal, SInt32 maxVal,
                            IOFixed minDB, IOFixed maxDB, UInt32 chID, const char *chName,
                            UInt32 cntrlID, UInt32 usage);
    static bool     togInit(OSObject *ctrl, bool initVal, UInt32 chID, const char *chName,
                            UInt32 cntrlID, UInt32 usage);
    static bool     togInitSubType(OSObject *ctrl, bool initVal, UInt32 chID, const char *chName,
                                   UInt32 cntrlID, UInt32 subType, UInt32 usage);
    static void     ctlSetIntValueChangeHandler(OSObject *ctrl, AudioControlIntHandler handler, OSObject *target);
    static void     ctlSetReadOnlyFlag(OSObject *ctrl);
    static IOReturn ctlHardwareValueChanged(OSObject *ctrl, SInt32 newVal);
    static UInt32   ctlGetChannelID(IOAudioControl *ctrl);

    // Parent vptrs (exposed for super:: calls from our hooks)
    static void **parentDevVptr() { return sParentDevVptr; }
    static void **parentEngVptr() { return sParentEngVptr; }

private:
    static void **findEngineVptr(void **devVptr, void **strVptr, const OSMetaClass *engMC);

    // Dynamic vtable hook trampolines
    static const OSMetaClass *hookDevGetMetaClass(void *self);
    static void               hookDevD1(void *self);
    static void               hookDevD0(void *self);
    static void               hookDevFree(void *self);
    static void               hookDevStop(void *self, IOService *provider);
    static bool               hookDevInitHardware(void *self, IOService *provider);
    static IOReturn           hookDevPerformPowerChange(void *self, AudioDevicePowerState oldState,
                                                        AudioDevicePowerState newState, UInt32 *us);

    static const OSMetaClass *hookEngGetMetaClass(void *self);
    static void               hookEngD1(void *self);
    static void               hookEngD0(void *self);
    static bool               hookEngInit(void *self, OSDictionary *props);
    static void               hookEngFree(void *self);
    static void               hookEngStop(void *self, IOService *provider);
    static bool               hookEngInitHardware(void *self, IOService *provider);
    static UInt32             hookEngGetCurrentSampleFrame(void *self);
    static IOReturn           hookEngStart(void *self);
    static IOReturn           hookEngStopEngine(void *self);
    static IOReturn           hookEngMixOutput(void *self, const void *sourceBuf, void *mixBuf,
                                               UInt32 firstFrame, UInt32 numFrames,
                                               const IOAudioStreamFormat *fmt, void *stream);
    static IOReturn           hookEngEraseOutput(void *self, const void *mixBuf, void *sampleBuf,
                                                 UInt32 firstFrame, UInt32 numFrames,
                                                 const IOAudioStreamFormat *fmt, void *stream);
    static IOReturn           hookEngClipOutput(void *self, const void *mixBuf, void *sampleBuf,
                                                UInt32 firstFrame, UInt32 numFrames,
                                                const IOAudioStreamFormat *fmt, void *stream);
    static OSString          *hookEngGetLocalUniqueID(void *self);
    static IOReturn           hookEngConvertInput(void *self, const void *sampleBuf, void *destBuf,
                                                  UInt32 firstFrame, UInt32 numFrames,
                                                  const IOAudioStreamFormat *fmt, void *stream);
    static IOReturn           hookEngPerformFormatChangeExt(void *self, void *stream,
                                                            const IOAudioStreamFormat *newFmt,
                                                            const IOAudioStreamFormatExtension *newExt,
                                                            const IOAudioSampleRate *newRate);
    static IOReturn           hookEngPerformFormatChange(void *self, void *stream,
                                                         const IOAudioStreamFormat *newFmt,
                                                         const IOAudioSampleRate *newRate);

    static bool               sBound;
    static const OSMetaClass *sDevMC;
    static const OSMetaClass *sEngMC;
    static const OSMetaClass *sStrMC;
    static const OSMetaClass *sLvlMC;
    static const OSMetaClass *sTogMC;

    static void             **sParentDevVptr;
    static void             **sParentEngVptr;
    static void              *sOurDevVtable[kIOAudioDeviceTotalSlots];
    static void              *sOurEngVtable[kIOAudioEngineTotalSlots];
};

} // namespace OpenHDA

#endif // OPENHDA_IOAUDIO_BRIDGE_HPP
