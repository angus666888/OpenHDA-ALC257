//
//  HDARegs.hpp
//  OpenHDA
//
//  Pure Intel High Definition Audio (Rev 1.0a) register offsets, verbs, and helpers.
//  Zero IOKit / STL dependencies so HDACore stays portable and easy to read.
//

#ifndef OPENHDA_REGS_HPP
#define OPENHDA_REGS_HPP

#include <stdint.h>
#include <stddef.h>

namespace OpenHDA {

// ============================================================================
// 1. Controller MMIO Registers (BAR0)
// ============================================================================
static constexpr uint32_t HDA_REG_GCAP       = 0x00; // 16-bit Global Capabilities
static constexpr uint32_t HDA_REG_VMIN       = 0x02; // 8-bit Minor Version
static constexpr uint32_t HDA_REG_VMAJ       = 0x03; // 8-bit Major Version
static constexpr uint32_t HDA_REG_GCTL       = 0x08; // 32-bit Global Control
static constexpr uint32_t HDA_REG_WAKEEN     = 0x0C; // 16-bit Wake Enable
static constexpr uint32_t HDA_REG_STATESTS   = 0x0E; // 16-bit State Change Status
static constexpr uint32_t HDA_REG_INTCTL     = 0x20; // 32-bit Interrupt Control
static constexpr uint32_t HDA_REG_INTSTS     = 0x24; // 32-bit Interrupt Status

static constexpr uint32_t HDA_REG_CORBLBASE  = 0x40;
static constexpr uint32_t HDA_REG_CORBUBASE  = 0x44;
static constexpr uint32_t HDA_REG_CORBWP     = 0x48;
static constexpr uint32_t HDA_REG_CORBRP     = 0x4A;
static constexpr uint32_t HDA_REG_CORBCTL    = 0x4C;
static constexpr uint32_t HDA_REG_CORBSTS    = 0x4D;
static constexpr uint32_t HDA_REG_CORBSIZE   = 0x4E;

static constexpr uint32_t HDA_REG_RIRBLBASE  = 0x50;
static constexpr uint32_t HDA_REG_RIRBUBASE  = 0x54;
static constexpr uint32_t HDA_REG_RIRBWP     = 0x58;
static constexpr uint32_t HDA_REG_RINTCNT    = 0x5A;
static constexpr uint32_t HDA_REG_RIRBCTL    = 0x5C;
static constexpr uint32_t HDA_REG_RIRBSTS    = 0x5D;
static constexpr uint32_t HDA_REG_RIRBSIZE   = 0x5E;

// GCTL bits
static constexpr uint32_t HDA_GCTL_CRST      = (1u << 0); // Controller Reset
static constexpr uint32_t HDA_GCTL_UNSOL     = (1u << 8); // Accept Unsolicited Response

// INTCTL / INTSTS bits
static constexpr uint32_t HDA_INT_GIE        = (1u << 31); // Global Interrupt Enable
static constexpr uint32_t HDA_INT_CIE        = (1u << 30); // Controller Interrupt Enable

// CORB / RIRB control bits
static constexpr uint8_t  HDA_CORBCTL_RUN    = (1u << 1);
static constexpr uint8_t  HDA_RIRBCTL_INT    = (1u << 0);
static constexpr uint8_t  HDA_RIRBCTL_DMAEN  = (1u << 1);
static constexpr uint8_t  HDA_RIRBSTS_INT    = (1u << 0);

// Stream Descriptor Registers: base = 0x80 + streamIndex * 0x20
static inline uint32_t hdaStreamBase(uint32_t streamIdx) {
    return 0x80u + streamIdx * 0x20u;
}
static constexpr uint32_t HDA_SD_CTL         = 0x00; // 24-bit Control (written as 32-bit with STS in top byte)
static constexpr uint32_t HDA_SD_STS         = 0x03; // 8-bit Status
static constexpr uint32_t HDA_SD_LPIB        = 0x04; // 32-bit Link Position in Buffer
static constexpr uint32_t HDA_SD_CBL         = 0x08; // 32-bit Cyclic Buffer Length
static constexpr uint32_t HDA_SD_LVI         = 0x0C; // 16-bit Last Valid Index
static constexpr uint32_t HDA_SD_FMT         = 0x12; // 16-bit Stream Format
static constexpr uint32_t HDA_SD_BDPL        = 0x18; // 32-bit BDL Pointer Lower
static constexpr uint32_t HDA_SD_BDPU        = 0x1C; // 32-bit BDL Pointer Upper

// SDnCTL bits (low 24 bits)
static constexpr uint32_t HDA_SD_CTL_SRST    = (1u << 0);
static constexpr uint32_t HDA_SD_CTL_RUN     = (1u << 1);
static constexpr uint32_t HDA_SD_CTL_IOCE    = (1u << 2);
static constexpr uint32_t HDA_SD_CTL_FEIE    = (1u << 3);
static constexpr uint32_t HDA_SD_CTL_DEIE    = (1u << 4);
static constexpr uint32_t HDA_SD_CTL_TP      = (1u << 18); // Traffic Priority (Isochronous)
static constexpr uint32_t HDA_SD_CTL_STRM_SHIFT = 20;

// SDnSTS bits
static constexpr uint8_t  HDA_SD_STS_BCIS    = (1u << 2); // Buffer Completion Interrupt Status
static constexpr uint8_t  HDA_SD_STS_FIFOE   = (1u << 3);
static constexpr uint8_t  HDA_SD_STS_DESE    = (1u << 4);
static constexpr uint8_t  HDA_SD_STS_CLEAR   = (HDA_SD_STS_BCIS | HDA_SD_STS_FIFOE | HDA_SD_STS_DESE);

// ============================================================================
// 2. Codec Verbs & Parameters (Intel HDA Spec §7.3)
// ============================================================================
// 4-bit verbs (16-bit payload)
static constexpr uint32_t HDA_VERB_SET_STREAM_FORMAT     = 0x2;
static constexpr uint32_t HDA_VERB_SET_AMP_GAIN_MUTE     = 0x3;
static constexpr uint32_t HDA_VERB_SET_PROC_COEF         = 0x4;
static constexpr uint32_t HDA_VERB_SET_COEF_INDEX        = 0x5;
static constexpr uint32_t HDA_VERB_GET_PROC_COEF         = 0xC;
static constexpr uint32_t HDA_VERB_GET_STREAM_FORMAT     = 0xA;
static constexpr uint32_t HDA_VERB_GET_AMP_GAIN_MUTE     = 0xB;

// 12-bit verbs (8-bit payload)
static constexpr uint32_t HDA_VERB_GET_PARAMETER         = 0xF00;
static constexpr uint32_t HDA_VERB_GET_CONNECT_SEL       = 0xF01;
static constexpr uint32_t HDA_VERB_SET_CONNECT_SEL       = 0x701;
static constexpr uint32_t HDA_VERB_GET_CONNECT_LIST      = 0xF02;
static constexpr uint32_t HDA_VERB_SET_POWER_STATE       = 0x705;
static constexpr uint32_t HDA_VERB_GET_POWER_STATE       = 0xF05;
static constexpr uint32_t HDA_VERB_SET_CHANNEL_STREAMID  = 0x706;
static constexpr uint32_t HDA_VERB_GET_PIN_WIDGET_CTL    = 0xF07;
static constexpr uint32_t HDA_VERB_SET_PIN_WIDGET_CTL    = 0x707;
static constexpr uint32_t HDA_VERB_SET_UNSOLICITED_EN    = 0x708;
static constexpr uint32_t HDA_VERB_GET_PIN_SENSE         = 0xF09;
static constexpr uint32_t HDA_VERB_SET_EAPD_BTLENABLE    = 0x70C;
static constexpr uint32_t HDA_VERB_GET_EAPD_BTLENABLE    = 0xF0C;
static constexpr uint32_t HDA_VERB_GET_CONFIG_DEFAULT    = 0xF1C;
static constexpr uint32_t HDA_VERB_GET_SUBSYSTEM_ID      = 0xF20;

// Parameter IDs (for HDA_VERB_GET_PARAMETER)
static constexpr uint8_t  HDA_PARAM_VENDOR_ID            = 0x00;
static constexpr uint8_t  HDA_PARAM_REVISION_ID          = 0x02;
static constexpr uint8_t  HDA_PARAM_NODE_COUNT           = 0x04;
static constexpr uint8_t  HDA_PARAM_FUNC_GROUP_TYPE      = 0x05;
static constexpr uint8_t  HDA_PARAM_AUDIO_WIDGET_CAP     = 0x09;
static constexpr uint8_t  HDA_PARAM_PCM                  = 0x0A;
static constexpr uint8_t  HDA_PARAM_PIN_CAP              = 0x0C;
static constexpr uint8_t  HDA_PARAM_AMP_IN_CAP           = 0x0D;
static constexpr uint8_t  HDA_PARAM_CONNLIST_LEN         = 0x0E;
static constexpr uint8_t  HDA_PARAM_AMP_OUT_CAP          = 0x12;

// Widget types (Audio Widget Capabilities bits [23:20])
static constexpr uint8_t  HDA_WIDGET_AUD_OUT             = 0x0;
static constexpr uint8_t  HDA_WIDGET_AUD_IN              = 0x1;
static constexpr uint8_t  HDA_WIDGET_AUD_MIX             = 0x2;
static constexpr uint8_t  HDA_WIDGET_AUD_SEL             = 0x3;
static constexpr uint8_t  HDA_WIDGET_PIN                 = 0x4;

// Pin Widget Control bits
static constexpr uint8_t  HDA_PIN_CTL_VREF_80            = 0x04;
static constexpr uint8_t  HDA_PIN_CTL_IN_EN              = 0x20;
static constexpr uint8_t  HDA_PIN_CTL_OUT_EN             = 0x40;
static constexpr uint8_t  HDA_PIN_CTL_HP_EN              = 0x80;

// EAPD bits
static constexpr uint8_t  HDA_EAPD_ENABLE                = 0x02;

// Unsolicited Response Enable bit
static constexpr uint8_t  HDA_UNSOL_ENABLE               = 0x80;

// Amp Gain/Mute payload bits (for HDA_VERB_SET_AMP_GAIN_MUTE = 0x3)
static constexpr uint16_t HDA_AMP_SET_OUT                = (1u << 15);
static constexpr uint16_t HDA_AMP_SET_IN                 = (1u << 14);
static constexpr uint16_t HDA_AMP_SET_LEFT               = (1u << 13);
static constexpr uint16_t HDA_AMP_SET_RIGHT              = (1u << 12);
static constexpr uint16_t HDA_AMP_MUTE                   = (1u << 7);

// PCM Rate Capability Bits (HDA_PARAM_PCM bits [11:0])
static constexpr uint16_t HDA_RATE_BIT_44100             = (1u << 5);  // 0x0020
static constexpr uint16_t HDA_RATE_BIT_48000             = (1u << 6);  // 0x0040
static constexpr uint16_t HDA_RATE_BIT_88200             = (1u << 7);  // 0x0080
static constexpr uint16_t HDA_RATE_BIT_96000             = (1u << 8);  // 0x0100
static constexpr uint16_t HDA_RATE_BIT_176400            = (1u << 9);  // 0x0200
static constexpr uint16_t HDA_RATE_BIT_192000            = (1u << 10); // 0x0400

// PCM Bit Depth Capability Bits (HDA_PARAM_PCM bits [20:16] shifted down by 16)
static constexpr uint16_t HDA_BITS_16                    = (1u << 1);  // 0x0002
static constexpr uint16_t HDA_BITS_20                    = (1u << 2);  // 0x0004
static constexpr uint16_t HDA_BITS_24                    = (1u << 3);  // 0x0008

// Encode a 32-bit HDA CORB verb command (handles both 4-bit and 12-bit verbs automatically)
static inline uint32_t hdaMakeVerb(uint8_t cad, uint8_t nid, uint32_t verb, uint32_t param) {
    if (verb <= 0x0Fu) {
        return (static_cast<uint32_t>(cad & 0x0Fu) << 28) |
               (static_cast<uint32_t>(nid & 0xFFu) << 20) |
               ((verb & 0x0Fu) << 16) |
               (param & 0xFFFFu);
    }
    return (static_cast<uint32_t>(cad & 0x0Fu) << 28) |
           (static_cast<uint32_t>(nid & 0xFFu) << 20) |
           ((verb & 0x0FFFu) << 8) |
           (param & 0xFFu);
}

// Encode HDA 16-bit Stream Format word (SDnFMT / Converter Format)
//
// PCM field layout (HDA spec 3.7.1):
//   bits 15:14  format type    00 = PCM
//   bits 13:11  divisor        number of divisions, 0 = /1
//   bits 10:8   sample rate    0=48k 1=44.1k 2=96k 3=88.2k 4=192k 5=176.4k
//   bits  7:4   sample size    1=16 2=20 3=24 4=32
//   bits  3:0   channels - 1
//
// Sanity check against known-good words: 48k/16/2ch = 0x0011 and
// 48k/24/2ch = 0x0031, which is the value the output engines actually
// reported (FMT=0x0031) while audio played correctly. 44.1k/24/2ch = 0x0131,
// 192k/24/2ch = 0x0431.
//
// Do NOT go back to shifting base/mult/div into bits 15:8
// ((base<<14)|(mult<<11)|(div<<8)). That layout is wrong for PCM: 48 kHz
// happened to survive because base, mult and div are all zero there, so the
// word came out as the valid 0x0031. Every other rate produced garbage --
// 192 kHz became 0x1831, whose bits 12:11 are reserved for PCM, and the codec
// rejected the format outright, so the internal microphone (which CoreAudio
// opens at 192 kHz) captured pure silence. 44.1 kHz became 0x4031, i.e. format
// type 01 = AC'97, not PCM.
static inline uint16_t hdaMakeStreamFormat(uint32_t sampleRate, uint8_t bitDepth, uint8_t channels) {
    uint16_t rate = 0;
    switch (sampleRate) {
        case 44100:  rate = 1; break;
        case 48000:  rate = 0; break;
        case 88200:  rate = 3; break;
        case 96000:  rate = 2; break;
        case 176400: rate = 5; break;
        case 192000: rate = 4; break;
        case 352800: rate = 7; break;
        case 384000: rate = 6; break;
        default:     rate = 0; break;
    }

    uint16_t bits = 1; // 16-bit
    if (bitDepth == 24)      bits = 3; // 24-bit in 32-bit container
    else if (bitDepth == 20) bits = 2; // 20-bit in 32-bit container
    else if (bitDepth == 32) bits = 4; // 32-bit

    const uint16_t chan = (channels > 0) ? static_cast<uint16_t>((channels - 1) & 0x0Fu) : 0u;

    return static_cast<uint16_t>((rate << 8) | (bits << 4) | chan);
}

} // namespace OpenHDA

#endif // OPENHDA_REGS_HPP
