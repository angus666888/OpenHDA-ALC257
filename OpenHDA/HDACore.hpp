//
//  HDACore.hpp
//  OpenHDA
//
//  Portable, zero-STL HDA codec core:
//    Layer 1: Built-in exact profile lookup (Generated/CodecProfiles.inc)
//    Layer 2: Universal HDA Pin Default auto-router fallback
//  Designed with flat POD structs so geeks can add/tweak any codec in minutes.
//

#ifndef OPENHDA_CORE_HPP
#define OPENHDA_CORE_HPP

#include "HDARegs.hpp"

namespace OpenHDA {

class HDAOpenTransport;

enum class HDAJackType : uint8_t {
    None          = 0,
    Headphone_TRS = 1,
    Headset_CTIA  = 2,
    Headset_OMTP  = 3,
};

struct HDAAmpCaps {
    uint8_t offset;    // 0 dB step index
    uint8_t nsteps;    // max step value (0..127)
    uint8_t stepSize;  // dB per step = (stepSize + 1) * 0.25 dB
    bool    canMute;   // node supports hardware mute bit
};

struct HDAOutputPath {
    uint8_t    dacNid;
    uint8_t    pinNid;
    uint8_t    connIndex;   // connection index selected on pinNid
    uint8_t    pinCtl;      // 0x40=OUT, 0xC0=OUT|HP
    bool       useEapd;     // enable EAPD (0x02) on pinNid
    bool       pinHasMute;  // pin has hardware Amp-Out mute switch
    uint8_t    unsolTag;    // non-zero enables jack-sense unsolicited response
    HDAAmpCaps amp;         // DAC (or Pin) volume amp capabilities
};

struct HDAInputPath {
    uint8_t    adcNid;
    uint8_t    mixerNid;    // 0 if direct ADC -> Pin
    uint8_t    pinNid;
    uint8_t    connIndex;   // input index on mixerNid (or adcNid)
    uint8_t    pinCtl;      // 0x20=IN, 0x24=IN|VREF_80
    uint8_t    unsolTag;    // non-zero enables mic jack-sense unsol response
    HDAAmpCaps amp;         // ADC capture amp capabilities
    // Index of mixerNid (or pinNid when mixerNid == 0) inside the ADC's own
    // connection list. Kept separate from connIndex on purpose: connIndex is an
    // index *inside the mixer*, this one is the ADC's selector. Conflating the
    // two left the ADC pointing at whatever the firmware had selected, which
    // made the headset mic capture pure silence.
    uint8_t    adcConnIndex;
};

struct HDAInitVerb {
    uint8_t  nid;
    uint16_t verb;
    uint16_t param;
};

struct HDACodecProfile {
    const char        *name;
    uint32_t           vendorId;
    uint32_t           subsystemId;   // 0 = wildcard match on vendorId
    uint8_t            afgNid;
    HDAOutputPath      speaker;
    HDAOutputPath      headphone;
    HDAInputPath       internalMic;
    HDAInputPath       externalMic;
    uint16_t           outPcmRates;   // HDA_PARAM_PCM rate bitmask
    uint16_t           outPcmBits;    // HDA_PARAM_PCM bit-depth mask
    uint16_t           inPcmRates;
    uint16_t           inPcmBits;
    const HDAInitVerb *initVerbs;
    uint32_t           initVerbCount;
};

class HDACore {
public:
    HDACore() = default;

    // Probe codec at `cad` (0..14). Uses built-in profile first unless `forceGeneric` is true.
    bool probe(HDAOpenTransport *transport, uint8_t cad, bool forceGeneric = false);

    // Query discovered profile & capabilities
    const HDACodecProfile &profile() const { return mProfile; }
    uint8_t  codecAddress() const { return mCad; }
    bool     usedBuiltinProfile() const { return mUsedBuiltin; }
    bool     hasOutput() const { return mProfile.speaker.dacNid != 0 || mProfile.headphone.dacNid != 0; }
    bool     hasInput() const  { return mProfile.internalMic.adcNid != 0 || mProfile.externalMic.adcNid != 0; }
    bool        isHeadphonePlugged() const;
    bool        isExternalMicPlugged() const;
    bool        currentHeadphonePlugged() const { return mHpPlugged; }
    bool        currentExtMicPlugged() const    { return mExtMicPlugged; }

    // Last applied per-path volumes. The engines are created/destroyed on every
    // plug event, so a newly built IOAudioControl must start from these values
    // instead of a computed default, otherwise the user's setting is lost.
    uint8_t     extMicVolumeL() const { return mExtMicVolL; }
    uint8_t     extMicVolumeR() const { return mExtMicVolR; }
    uint8_t     intMicVolumeL() const { return mIntMicVolL; }
    uint8_t     intMicVolumeR() const { return mIntMicVolR; }
    uint8_t     headphoneVolumeL() const { return mHpVolL; }
    uint8_t     headphoneVolumeR() const { return mHpVolR; }
    uint8_t     speakerVolumeL() const { return mSpkVolL; }
    uint8_t     speakerVolumeR() const { return mSpkVolR; }
    HDAJackType currentJackType() const         { return mJackType; }
    bool        hasDualOutput() const {
        return mProfile.speaker.dacNid != 0 && mProfile.headphone.dacNid != 0 &&
               mProfile.speaker.dacNid != mProfile.headphone.dacNid;
    }
    bool        hasDualInput() const {
        return mProfile.internalMic.adcNid != 0 && mProfile.externalMic.adcNid != 0 &&
               mProfile.internalMic.adcNid != mProfile.externalMic.adcNid;
    }

    // Jack detection (Realtek ALC255/256/257 COEF TRS vs CTIA/OMTP + generic Pin Sense)
    bool handleUnsolEvent(uint8_t tag);
    bool pollJackSense();

    // Independent per-path Volume, Mute & Stream binding (enables simultaneous dual output & dual input)
    void setPathOutputVolume(bool isHeadphone, uint8_t stepL, uint8_t stepR);
    void setPathOutputMute(bool isHeadphone, bool muted);
    void setPathInputVolume(bool isExtMic, uint8_t stepL, uint8_t stepR);
    void setPathInputMute(bool isExtMic, bool muted);
    void configureOutputPathStream(bool isHeadphone, uint8_t streamTag, uint16_t formatWord);
    void configureInputPathStream(bool isExtMic, uint8_t streamTag, uint16_t formatWord);
    void clearInputPathStream(bool isExtMic);
    void formatJackDiag(char *buf, size_t len) const;
    void formatMicDiag(char *buf, size_t len) const;

    // D0 / D3 Power Management
    void setPowerState(bool d0);

    // Read back live codec registers to IOLog for bring-up diagnostics
    void dumpHardwareState() const;
    void formatCodecDiag(char *buf, size_t len) const;

    // Helpers for IOAudioLevelControl (exact 16.16 fixed-point dB, zero float)
    static inline int32_t ampMinDbFixed(const HDAAmpCaps &amp) {
        const int32_t stepQ = static_cast<int32_t>(amp.stepSize) + 1;
        return (-static_cast<int32_t>(amp.offset) * stepQ) << 14;
    }
    static inline int32_t ampMaxDbFixed(const HDAAmpCaps &amp) {
        const int32_t stepQ = static_cast<int32_t>(amp.stepSize) + 1;
        return ((static_cast<int32_t>(amp.nsteps) - static_cast<int32_t>(amp.offset)) * stepQ) << 14;
    }

private:
    bool findBuiltinProfile(uint32_t vendorId, uint32_t subsysId);
    bool buildGenericProfile(uint8_t afgNid);
    void initCodecHardware();
    void configureOutputPath(const HDAOutputPath &path, bool enable);
    void configureInputPath(const HDAInputPath &path, bool enable);
    void     setNodePower(uint8_t nid, uint8_t state);
    void     setAmpGain(uint8_t nid, bool isOut, bool left, bool right, uint8_t idx, uint8_t gain, bool mute);
    void     writeCoef(uint8_t idx, uint16_t val);
    void     writeCoefEx(uint8_t nid, uint8_t idx, uint16_t val);
    uint16_t readCoef(uint8_t idx) const;
    uint16_t readCoefEx(uint8_t nid, uint8_t idx) const;
    void     updateCoef(uint8_t idx, uint16_t mask, uint16_t val);
    void     updateCoefEx(uint8_t nid, uint8_t idx, uint16_t mask, uint16_t val);
    bool     isRealtekComboCodec() const;
    void     runComboJackDetect();
    uint32_t readParam(uint8_t nid, uint8_t param) const;
    uint8_t  readConnList(uint8_t nid, uint8_t *outList, uint8_t maxCount) const;
    static HDAAmpCaps decodeAmpCaps(uint32_t raw);

    HDAOpenTransport *mTransport   = nullptr;
    uint8_t           mCad         = 0;
    bool              mUsedBuiltin = false;
    HDACodecProfile   mProfile{};

    bool              mHpPlugged     = false;
    bool              mExtMicPlugged = false;
    HDAJackType       mJackType      = HDAJackType::None;
    uint16_t          mLastCoef46    = 0;
    uint8_t           mSpkVolL       = 0;
    uint8_t           mSpkVolR       = 0;
    bool              mSpkMuted      = false;
    uint8_t           mHpVolL        = 0;
    uint8_t           mHpVolR        = 0;
    bool              mHpMuted       = false;
    uint8_t           mIntMicVolL    = 0;
    uint8_t           mIntMicVolR    = 0;
    bool              mIntMicMuted   = false;
    uint8_t           mExtMicVolL    = 0;
    uint8_t           mExtMicVolR    = 0;
    bool              mExtMicMuted   = false;
};

} // namespace OpenHDA

#endif // OPENHDA_CORE_HPP
