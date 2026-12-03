//
//  OpenHDADspHook.hpp
//  OpenHDA
//
//  Zero-dependency runtime DSP plugin interface between OpenHDA.kext and an
//  optional companion kext (e.g. OpenHDADSP.kext).
//
//  Discovery & registration use IOKit callPlatformFunction() on OpenHDABootDriver
//  so OpenHDADSP.kext needs NO static OSBundleLibraries dependency on OpenHDA.kext
//  and can load in any order. When no DSP kext is attached, OpenHDA executes a
//  single atomic pointer check with zero allocation and zero behavioral change.
//

#ifndef OPENHDA_DSP_HOOK_HPP
#define OPENHDA_DSP_HOOK_HPP

#include <stdint.h>

namespace OpenHDA {

static constexpr uint32_t kOpenHDADspHookVersion = 1u;

static constexpr const char *kOpenHDARegisterDspHookFunc   = "OpenHDARegisterDspHook";
static constexpr const char *kOpenHDAUnregisterDspHookFunc = "OpenHDAUnregisterDspHook";

struct OpenHDADspHook {
    uint32_t    version;        // Must equal kOpenHDADspHookVersion
    uint32_t    structSize;     // sizeof(OpenHDADspHook)
    const char *name;           // Human-readable DSP provider name (e.g. "OpenHDADSP")
    void       *context;        // Opaque provider pointer passed back to callbacks

    // In-place Float32 output processing inside clipOutputSamples() (under MXCSR FTZ/DAZ guard).
    // Runs on interleaved stereo/multi-channel Float32 samples before PCM conversion & clamp.
    // May be nullptr if output processing is not needed.
    void (*processOutput)(void *context,
                          bool isExternal,
                          float *interleavedSamples,
                          uint32_t numFrames,
                          uint32_t numChannels,
                          uint32_t sampleRate);

    // Optional in-place Float32 input processing inside convertInputSamples() (future mic DSP).
    // May be nullptr.
    void (*processInput)(void *context,
                         bool isExternal,
                         float *interleavedSamples,
                         uint32_t numFrames,
                         uint32_t numChannels,
                         uint32_t sampleRate);

    // Called on engine start / format change so IIR/compressor state resets cleanly.
    // May be nullptr.
    void (*resetState)(void *context,
                       bool isInput,
                       bool isExternal,
                       uint32_t sampleRate);
};

// Internal hook dispatch API implemented in OpenHDADevice.cpp
bool registerDspHook(const OpenHDADspHook *hook);
bool unregisterDspHook(const OpenHDADspHook *hook);
void dspProcessOutput(bool isExternal,
                      float *interleavedSamples,
                      uint32_t numFrames,
                      uint32_t numChannels,
                      uint32_t sampleRate);
void dspProcessInput(bool isExternal,
                     float *interleavedSamples,
                     uint32_t numFrames,
                     uint32_t numChannels,
                     uint32_t sampleRate);
void dspNotifyReset(bool isInput, bool isExternal, uint32_t sampleRate);

} // namespace OpenHDA

#endif // OPENHDA_DSP_HOOK_HPP
