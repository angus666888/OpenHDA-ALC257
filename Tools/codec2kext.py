#!/usr/bin/env python3
"""codec2kext.py - One-click converter from Linux ALSA HDA codec dumps
(.txt / no-ext / .docx / .rtf) or JSON profiles into the zero-dependency C++
static lookup table (OpenHDA/Generated/CodecProfiles.inc).

Quick one-click usage:
  python3 Tools/codec2kext.py codec#0.txt
  python3 Tools/codec2kext.py Codec.docx --merge
  python3 Tools/codec2kext.py dump1.txt custom.json --export-json Tools/profiles -o OpenHDA/Generated/CodecProfiles.inc
"""

import argparse
import glob
import json
import os
import re
import sys
import xml.etree.ElementTree as ET
import zipfile
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple


# HDA Pin Default helpers (Intel HDA Spec §7.3.3.31)
def pin_connectivity(cfg: int) -> int:
    return (cfg >> 30) & 0x3  # 0=Jack, 1=NoConn, 2=Fixed, 3=Both

def pin_default_device(cfg: int) -> int:
    return (cfg >> 20) & 0xF  # 0=LineOut, 1=Speaker, 2=HP Out, 0xA=Mic In

def pin_location_gross(cfg: int) -> int:
    return (cfg >> 28) & 0x3  # 0=Ext, 1=Int, 2=Sep, 3=Other

def pin_misc_no_presence(cfg: int) -> bool:
    return bool((cfg >> 8) & 0x1)


@dataclass
class NodeInfo:
    nid: int
    kind: str = ""
    wcaps: int = 0
    has_amp_out_caps: bool = False
    amp_out_ofs: int = 0
    amp_out_nsteps: int = 0
    amp_out_stepsize: int = 0
    amp_out_mute: bool = False
    has_amp_in_caps: bool = False
    amp_in_ofs: int = 0
    amp_in_nsteps: int = 0
    amp_in_stepsize: int = 0
    amp_in_mute: bool = False
    pcm_rates: int = 0
    pcm_bits: int = 0
    pincap: int = 0
    pin_default: int = 0
    pin_ctls: int = 0
    eapd_capable: bool = False
    unsol_tag: int = 0
    unsol_enabled: bool = False
    connections: List[int] = field(default_factory=list)
    active_conn_idx: int = 0


def strip_rtf(raw: str) -> str:
    """Minimal RTF-to-text stripper for macOS TextEdit .rtf codec dumps."""
    text = raw.replace("\\\n", "\n").replace("\\par", "\n").replace("\\line", "\n")
    text = re.sub(r"\\'[0-9a-fA-F]{2}", "", text)
    text = re.sub(r"\\[a-zA-Z]+-?\d* ?", "", text)
    text = text.replace("{", "").replace("}", "")
    return text


def read_input_text(path: str) -> str:
    lower = path.lower()
    if lower.endswith(".docx"):
        with zipfile.ZipFile(path) as zf:
            xml_bytes = zf.read("word/document.xml")
        root = ET.fromstring(xml_bytes)
        ns = {"w": "http://schemas.openxmlformats.org/wordprocessingml/2006/main"}
        lines = []
        for p in root.findall(".//w:p", ns):
            lines.append("".join(t.text for t in p.findall(".//w:t", ns) if t.text))
        return "\n".join(lines)
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        data = f.read()
    if lower.endswith(".rtf") or data.lstrip().startswith("{\\rtf"):
        return strip_rtf(data)
    return data


def parse_codec_dump(text: str) -> dict:
    meta = {
        "name": "Generic HDA Codec",
        "vendorId": 0,
        "subsystemId": 0,
        "revisionId": 0,
        "afgNid": 1,
        "defaultPcmRates": 0x0060,  # 44.1k / 48k fallback
        "defaultPcmBits": 0x000E,   # 16 / 20 / 24
        "defaultAmpOut": {"offset": 0, "nsteps": 0, "stepSize": 0, "canMute": False},
        "defaultAmpIn": {"offset": 0, "nsteps": 0, "stepSize": 0, "canMute": False},
    }
    nodes: Dict[int, NodeInfo] = {}
    cur: Optional[NodeInfo] = None
    in_default_pcm = False
    in_node_pcm = False
    expect_conn_list = False

    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue

        m = re.match(r"^Codec:\s*(.+)$", line)
        if m:
            meta["name"] = m.group(1).strip()
            continue
        m = re.match(r"^Vendor Id:\s*0x([0-9a-fA-F]+)", line)
        if m:
            meta["vendorId"] = int(m.group(1), 16)
            continue
        m = re.match(r"^Subsystem Id:\s*0x([0-9a-fA-F]+)", line)
        if m:
            meta["subsystemId"] = int(m.group(1), 16)
            continue
        m = re.match(r"^Revision Id:\s*0x([0-9a-fA-F]+)", line)
        if m:
            meta["revisionId"] = int(m.group(1), 16)
            continue
        m = re.match(r"^State of AFG node 0x([0-9a-fA-F]+):", line)
        if m:
            meta["afgNid"] = int(m.group(1), 16)
            continue
        if line.startswith("Default PCM:"):
            in_default_pcm = True
            in_node_pcm = False
            continue
        m = re.match(
            r"^Default Amp-Out caps:\s*ofs=0x([0-9a-fA-F]+),\s*nsteps=0x([0-9a-fA-F]+),\s*stepsize=0x([0-9a-fA-F]+),\s*mute=(\d+)",
            line,
        )
        if m:
            meta["defaultAmpOut"] = {
                "offset": int(m.group(1), 16),
                "nsteps": int(m.group(2), 16),
                "stepSize": int(m.group(3), 16),
                "canMute": bool(int(m.group(4))),
            }
            continue
        m = re.match(
            r"^Default Amp-In caps:\s*ofs=0x([0-9a-fA-F]+),\s*nsteps=0x([0-9a-fA-F]+),\s*stepsize=0x([0-9a-fA-F]+),\s*mute=(\d+)",
            line,
        )
        if m:
            meta["defaultAmpIn"] = {
                "offset": int(m.group(1), 16),
                "nsteps": int(m.group(2), 16),
                "stepSize": int(m.group(3), 16),
                "canMute": bool(int(m.group(4))),
            }
            continue

        m = re.match(r"^Node 0x([0-9a-fA-F]+)\s+\[([^\]]+)\]\s+wcaps\s+0x([0-9a-fA-F]+)", line)
        if m:
            nid = int(m.group(1), 16)
            cur = NodeInfo(nid=nid, kind=m.group(2).strip(), wcaps=int(m.group(3), 16))
            nodes[nid] = cur
            in_default_pcm = False
            in_node_pcm = False
            expect_conn_list = False
            continue

        if in_default_pcm:
            m = re.match(r"^rates\s+\[0x([0-9a-fA-F]+)\]:", line)
            if m:
                meta["defaultPcmRates"] = int(m.group(1), 16)
                continue
            m = re.match(r"^bits\s+\[0x([0-9a-fA-F]+)\]:", line)
            if m:
                meta["defaultPcmBits"] = int(m.group(1), 16)
                continue
            if not line.startswith("formats"):
                in_default_pcm = False

        if cur is None:
            continue

        if expect_conn_list:
            tokens = re.findall(r"0x([0-9a-fA-F]+)(\*?)", line)
            if tokens:
                for tok, star in tokens:
                    idx = len(cur.connections)
                    cur.connections.append(int(tok, 16))
                    if star == "*":
                        cur.active_conn_idx = idx
                continue
            else:
                expect_conn_list = False

        if line == "PCM:":
            in_node_pcm = True
            continue
        if in_node_pcm:
            m = re.match(r"^rates\s+\[0x([0-9a-fA-F]+)\]:", line)
            if m:
                cur.pcm_rates = int(m.group(1), 16)
                continue
            m = re.match(r"^bits\s+\[0x([0-9a-fA-F]+)\]:", line)
            if m:
                cur.pcm_bits = int(m.group(1), 16)
                continue
            if not line.startswith("formats"):
                in_node_pcm = False

        m = re.match(
            r"^Amp-Out caps:\s*ofs=0x([0-9a-fA-F]+),\s*nsteps=0x([0-9a-fA-F]+),\s*stepsize=0x([0-9a-fA-F]+),\s*mute=(\d+)",
            line,
        )
        if m:
            cur.has_amp_out_caps = True
            cur.amp_out_ofs = int(m.group(1), 16)
            cur.amp_out_nsteps = int(m.group(2), 16)
            cur.amp_out_stepsize = int(m.group(3), 16)
            cur.amp_out_mute = bool(int(m.group(4)))
            continue

        m = re.match(
            r"^Amp-In caps:\s*ofs=0x([0-9a-fA-F]+),\s*nsteps=0x([0-9a-fA-F]+),\s*stepsize=0x([0-9a-fA-F]+),\s*mute=(\d+)",
            line,
        )
        if m:
            cur.has_amp_in_caps = True
            cur.amp_in_ofs = int(m.group(1), 16)
            cur.amp_in_nsteps = int(m.group(2), 16)
            cur.amp_in_stepsize = int(m.group(3), 16)
            cur.amp_in_mute = bool(int(m.group(4)))
            continue

        m = re.match(r"^Pincap\s+0x([0-9a-fA-F]+):", line)
        if m:
            cur.pincap = int(m.group(1), 16)
            if "EAPD" in line:
                cur.eapd_capable = True
            continue

        if line.startswith("EAPD "):
            cur.eapd_capable = True
            continue

        m = re.match(r"^Pin Default\s+0x([0-9a-fA-F]+):", line)
        if m:
            cur.pin_default = int(m.group(1), 16)
            continue

        m = re.match(r"^Pin-ctls:\s*0x([0-9a-fA-F]+):", line)
        if m:
            cur.pin_ctls = int(m.group(1), 16)
            continue

        m = re.match(r"^Unsolicited:\s*tag=([0-9a-fA-F]+),\s*enabled=(\d+)", line)
        if m:
            cur.unsol_tag = int(m.group(1), 16)
            cur.unsol_enabled = bool(int(m.group(2)))
            continue

        if line.startswith("Connection:"):
            expect_conn_list = True
            continue

    if not nodes:
        raise ValueError("No HDA widget nodes ('Node 0x..') found in input; is this an ALSA codec dump?")

    return build_profile(meta, nodes)


def find_dac_for_pin(pin: NodeInfo, nodes: Dict[int, NodeInfo], used_dacs: set) -> Tuple[int, int]:
    """Return (dacNid, connIndex) for a given output Pin Complex."""
    # Direct 1-hop: Pin -> Audio Output
    candidates: List[Tuple[int, int, int]] = []  # (score, dac_nid, conn_idx)
    for idx, conn_nid in enumerate(pin.connections):
        n = nodes.get(conn_nid)
        if n and n.kind == "Audio Output":
            score = 0
            if idx == pin.active_conn_idx:
                score += 2
            if conn_nid not in used_dacs:
                score += 4
            candidates.append((score, conn_nid, idx))
    if candidates:
        candidates.sort(key=lambda x: (-x[0], x[1]))
        _, dac_nid, conn_idx = candidates[0]
        return dac_nid, conn_idx

    # 2-hop through Mixer / Selector (prefer unused DAC first, then active_conn_idx)
    hop2: List[Tuple[int, int, int]] = []
    for idx, conn_nid in enumerate(pin.connections):
        mid = nodes.get(conn_nid)
        if mid and mid.kind in ("Audio Mixer", "Audio Selector"):
            for m_conn in mid.connections:
                n = nodes.get(m_conn)
                if n and n.kind == "Audio Output":
                    score = 0
                    if idx == pin.active_conn_idx:
                        score += 2
                    if m_conn not in used_dacs:
                        score += 4
                    hop2.append((score, m_conn, idx))
    if hop2:
        hop2.sort(key=lambda x: (-x[0], x[1]))
        _, dac_nid, conn_idx = hop2[0]
        return dac_nid, conn_idx
    return 0, 0


def find_adc_for_pin(pin_nid: int, nodes: Dict[int, NodeInfo],
                     used_adcs: set) -> Tuple[int, int, int, int]:
    """Return (adcNid, mixerOrSelNid, connIndexInMixer, connIndexOnAdc) tracing
    upward from an input Pin.

    Matches HDACore::buildGenericProfile():
    - Prefer an ADC not already claimed by another mic (so dual-mic simultaneous
      capture never collides on the same ADC), breaking ties strictly by ascending
      NID order (no bias for Mixer over Selector).
    - Fall back to the lowest-NID reachable ADC on single-ADC codecs.
    """
    fallback: Optional[Tuple[int, int, int, int]] = None

    # 1-hop direct: ADC -> Pin
    for nid, n in sorted(nodes.items()):
        if n.kind == "Audio Input" and pin_nid in n.connections:
            idx = n.connections.index(pin_nid)
            hit = (nid, 0, idx, idx)
            if nid not in used_adcs:
                return hit
            if fallback is None:
                fallback = hit

    # 2-hop: ADC -> Mixer/Selector -> Pin (strict ascending NID order)
    for nid, n in sorted(nodes.items()):
        if n.kind != "Audio Input":
            continue
        for adc_idx, mid_nid in enumerate(n.connections):
            mid = nodes.get(mid_nid)
            if mid and mid.kind in ("Audio Mixer", "Audio Selector") and pin_nid in mid.connections:
                hit = (nid, mid_nid, mid.connections.index(pin_nid), adc_idx)
                if nid not in used_adcs:
                    return hit
                if fallback is None:
                    fallback = hit

    return fallback if fallback is not None else (0, 0, 0, 0)


def build_profile(meta: dict, nodes: Dict[int, NodeInfo]) -> dict:
    speaker_pin: Optional[NodeInfo] = None
    hp_pin: Optional[NodeInfo] = None
    int_mic_pin: Optional[NodeInfo] = None
    ext_mic_pin: Optional[NodeInfo] = None

    for nid, n in sorted(nodes.items()):
        if n.kind != "Pin Complex":
            continue
        conn = pin_connectivity(n.pin_default)
        if conn == 1:  # No physical connection [N/A]
            continue
        dev = pin_default_device(n.pin_default)
        loc = pin_location_gross(n.pin_default)
        if dev == 1 and speaker_pin is None:  # Speaker
            speaker_pin = n
        elif dev == 2 and hp_pin is None:     # HP Out
            hp_pin = n
        elif dev == 0 and speaker_pin is None:  # Line Out fallback
            speaker_pin = n
        elif dev == 0xA:  # Mic In
            if conn == 2 or loc == 1:  # Fixed / Internal
                if int_mic_pin is None:
                    int_mic_pin = n
            else:  # External Jack Mic
                if ext_mic_pin is None:
                    ext_mic_pin = n

    used_dacs = set()
    spk_dac_nid, spk_conn_idx = (0, 0)
    if speaker_pin:
        spk_dac_nid, spk_conn_idx = find_dac_for_pin(speaker_pin, nodes, used_dacs)
        if spk_dac_nid:
            used_dacs.add(spk_dac_nid)

    hp_dac_nid, hp_conn_idx = (0, 0)
    if hp_pin:
        hp_dac_nid, hp_conn_idx = find_dac_for_pin(hp_pin, nodes, used_dacs)
        if hp_dac_nid:
            used_dacs.add(hp_dac_nid)

    used_adcs = set()
    imic_adc, imic_mix, imic_idx, imic_adc_idx = (0, 0, 0, 0)
    if int_mic_pin:
        imic_adc, imic_mix, imic_idx, imic_adc_idx = find_adc_for_pin(int_mic_pin.nid, nodes, used_adcs)
        if imic_adc:
            used_adcs.add(imic_adc)

    emic_adc, emic_mix, emic_idx, emic_adc_idx = (0, 0, 0, 0)
    if ext_mic_pin:
        emic_adc, emic_mix, emic_idx, emic_adc_idx = find_adc_for_pin(ext_mic_pin.nid, nodes, used_adcs)
        if emic_adc:
            used_adcs.add(emic_adc)

    def dac_amp(nid: int) -> dict:
        n = nodes.get(nid)
        if not n:
            return {"offset": 0, "nsteps": 0, "stepSize": 0, "canMute": False}
        if n.has_amp_out_caps:
            return {
                "offset": n.amp_out_ofs,
                "nsteps": n.amp_out_nsteps,
                "stepSize": n.amp_out_stepsize,
                "canMute": n.amp_out_mute,
            }
        # Inherit AFG default Amp-Out caps if widget has Out-Amp (wcaps bit 2) without override
        if n.wcaps & (1 << 2):
            return dict(meta["defaultAmpOut"])
        return {"offset": 0, "nsteps": 0, "stepSize": 0, "canMute": False}

    def adc_amp(nid: int) -> dict:
        n = nodes.get(nid)
        if not n:
            return {"offset": 0, "nsteps": 0, "stepSize": 0, "canMute": False}
        if n.has_amp_in_caps:
            return {
                "offset": n.amp_in_ofs,
                "nsteps": n.amp_in_nsteps,
                "stepSize": n.amp_in_stepsize,
                "canMute": n.amp_in_mute,
            }
        # Inherit AFG default Amp-In caps if widget has In-Amp (wcaps bit 1) without override
        if n.wcaps & (1 << 1):
            return dict(meta["defaultAmpIn"])
        return {"offset": 0, "nsteps": 0, "stepSize": 0, "canMute": False}

    def node_rates(nid: int) -> int:
        n = nodes.get(nid)
        if n and n.pcm_rates:
            return n.pcm_rates
        return meta["defaultPcmRates"]

    def node_bits(nid: int) -> int:
        n = nodes.get(nid)
        if n and n.pcm_bits:
            return n.pcm_bits
        return meta["defaultPcmBits"]

    def intersect_caps(nid_a: int, nid_b: int, getter, fallback: int) -> int:
        if nid_a and nid_b:
            a, b = getter(nid_a), getter(nid_b)
            return (a & b) if (a & b) else a
        if nid_a:
            return getter(nid_a)
        if nid_b:
            return getter(nid_b)
        return fallback

    out_rates = intersect_caps(spk_dac_nid, hp_dac_nid, node_rates, meta["defaultPcmRates"])
    out_bits = intersect_caps(spk_dac_nid, hp_dac_nid, node_bits, meta["defaultPcmBits"])
    in_rates = intersect_caps(imic_adc, emic_adc, node_rates, meta["defaultPcmRates"])
    in_bits = intersect_caps(imic_adc, emic_adc, node_bits, meta["defaultPcmBits"])

    return {
        "name": meta["name"],
        "vendorId": meta["vendorId"],
        "subsystemId": meta["subsystemId"],
        "afgNid": meta["afgNid"],
        "output": {
            "speaker": {
                "dacNid": spk_dac_nid,
                "pinNid": speaker_pin.nid if speaker_pin else 0,
                "connIndex": spk_conn_idx,
                "pinCtl": 0x40,  # PIN_OUT
                "useEapd": bool(speaker_pin and speaker_pin.eapd_capable),
                "pinHasMute": bool(speaker_pin and speaker_pin.amp_out_mute),
                "amp": dac_amp(spk_dac_nid),
            },
            "headphone": {
                "dacNid": hp_dac_nid,
                "pinNid": hp_pin.nid if hp_pin else 0,
                "connIndex": hp_conn_idx,
                "pinCtl": 0xC0,  # PIN_OUT | PIN_HP
                "useEapd": bool(hp_pin and hp_pin.eapd_capable),
                "pinHasMute": bool(hp_pin and hp_pin.amp_out_mute),
                "unsolTag": (hp_pin.unsol_tag if (hp_pin and hp_pin.unsol_tag) else 0x01) if hp_pin else 0,
                "amp": dac_amp(hp_dac_nid),
            },
            "pcmRatesMask": out_rates,
            "pcmBitsMask": out_bits,
        },
        "input": {
            "internalMic": {
                "adcNid": imic_adc,
                "mixerNid": imic_mix,
                "pinNid": int_mic_pin.nid if int_mic_pin else 0,
                "connIndex": imic_idx,
                "pinCtl": 0x20,  # PIN_IN
                "amp": adc_amp(imic_adc),
                "adcConnIndex": imic_adc_idx,
            },
            "externalMic": {
                "adcNid": emic_adc,
                "mixerNid": emic_mix,
                "pinNid": ext_mic_pin.nid if ext_mic_pin else 0,
                "connIndex": emic_idx,
                "pinCtl": 0x24,  # PIN_IN | VREF_80
                "unsolTag": (ext_mic_pin.unsol_tag if (ext_mic_pin and ext_mic_pin.unsol_tag) else 0x02) if ext_mic_pin else 0,
                "amp": adc_amp(emic_adc),
                "adcConnIndex": emic_adc_idx,
            },
            "pcmRatesMask": in_rates,
            "pcmBitsMask": in_bits,
        },
        "initVerbs": [],
    }


def format_inc(profiles: List[dict]) -> str:
    lines = [
        "// Auto-generated by Tools/codec2kext.py - DO NOT EDIT BY HAND unless customizing directly.",
        "// To add your own laptop/codec: run `python3 Tools/codec2kext.py your_dump.txt`",
        "// or edit a JSON profile in Tools/profiles/ and run with `--merge`.",
        "",
    ]

    verb_var_names: List[str] = []
    for idx, p in enumerate(profiles):
        verbs = p.get("initVerbs", [])
        if verbs:
            vname = f"kProfileInitVerbs_{idx}"
            verb_var_names.append(vname)
            lines.append(f"static const HDAInitVerb {vname}[] = {{")
            for v in verbs:
                lines.append(f"    {{ 0x{int(v['nid']):02X}, 0x{int(v['verb']):03X}, 0x{int(v['param']):04X} }},")
            lines.append("};")
            lines.append("")
        else:
            verb_var_names.append("nullptr")

    lines.append("static const HDACodecProfile kBuiltinCodecProfiles[] = {")
    for idx, p in enumerate(profiles):
        out = p["output"]
        spk = out["speaker"]
        hp = out["headphone"]
        inp = p["input"]
        imic = inp["internalMic"]
        emic = inp["externalMic"]
        verbs = p.get("initVerbs", [])
        vname = verb_var_names[idx]

        def fmt_amp(a: dict) -> str:
            return (
                f"{{ 0x{a['offset']:02X}, 0x{a['nsteps']:02X}, "
                f"0x{a['stepSize']:02X}, {'true' if a['canMute'] else 'false'} }}"
            )

        lines.append(f"    // Profile #{idx}: {p['name']} (Vendor 0x{p['vendorId']:08X}, Subsys 0x{p['subsystemId']:08X})")
        lines.append("    {")
        lines.append(f'        /* name          */ "{p["name"]}",')
        lines.append(f"        /* vendorId      */ 0x{p['vendorId']:08X}u,")
        lines.append(f"        /* subsystemId   */ 0x{p['subsystemId']:08X}u,  // set 0 to match any subsystem")
        lines.append(f"        /* afgNid        */ 0x{p['afgNid']:02X}u,")
        lines.append("        /* speaker       */ {")
        lines.append(f"            0x{spk['dacNid']:02X}u, 0x{spk['pinNid']:02X}u, {spk['connIndex']}u, 0x{spk['pinCtl']:02X}u,")
        lines.append(f"            {'true' if spk['useEapd'] else 'false'}, {'true' if spk['pinHasMute'] else 'false'}, 0x00u, {fmt_amp(spk['amp'])}")
        lines.append("        },")
        lines.append("        /* headphone     */ {")
        lines.append(f"            0x{hp['dacNid']:02X}u, 0x{hp['pinNid']:02X}u, {hp['connIndex']}u, 0x{hp['pinCtl']:02X}u,")
        lines.append(f"            {'true' if hp['useEapd'] else 'false'}, {'true' if hp['pinHasMute'] else 'false'}, 0x{hp.get('unsolTag', 0):02X}u, {fmt_amp(hp['amp'])}")
        lines.append("        },")
        lines.append("        /* internalMic   */ {")
        lines.append(f"            0x{imic['adcNid']:02X}u, 0x{imic['mixerNid']:02X}u, 0x{imic['pinNid']:02X}u, {imic['connIndex']}u,")
        lines.append(f"            0x{imic['pinCtl']:02X}u, 0x00u, {fmt_amp(imic['amp'])},")
        lines.append(f"            {imic.get('adcConnIndex', 0)}u   /* adcConnIndex: ADC -> {('node 0x%02X' % imic['mixerNid']) if imic['mixerNid'] else 'pin'} */")
        lines.append("        },")
        lines.append("        /* externalMic   */ {")
        lines.append(f"            0x{emic['adcNid']:02X}u, 0x{emic['mixerNid']:02X}u, 0x{emic['pinNid']:02X}u, {emic['connIndex']}u,")
        lines.append(f"            0x{emic['pinCtl']:02X}u, 0x{emic.get('unsolTag', 0):02X}u, {fmt_amp(emic['amp'])},")
        lines.append(f"            {emic.get('adcConnIndex', 0)}u   /* adcConnIndex: ADC -> {('node 0x%02X' % emic['mixerNid']) if emic['mixerNid'] else 'pin'} */")
        lines.append("        },")
        lines.append(f"        /* outPcmRates   */ 0x{out['pcmRatesMask']:04X}u,")
        lines.append(f"        /* outPcmBits    */ 0x{out['pcmBitsMask']:04X}u,")
        lines.append(f"        /* inPcmRates    */ 0x{inp['pcmRatesMask']:04X}u,")
        lines.append(f"        /* inPcmBits     */ 0x{inp['pcmBitsMask']:04X}u,")
        lines.append(f"        /* initVerbs     */ {vname},")
        lines.append(f"        /* initVerbCount */ {len(verbs)}u,")
        lines.append("    },")
    lines.append("};")
    lines.append("")
    lines.append("static constexpr uint32_t kBuiltinCodecProfileCount =")
    lines.append("    static_cast<uint32_t>(sizeof(kBuiltinCodecProfiles) / sizeof(kBuiltinCodecProfiles[0]));")
    lines.append("")
    return "\n".join(lines)


def print_summary(p: dict) -> None:
    spk = p["output"]["speaker"]
    hp = p["output"]["headphone"]
    imic = p["input"]["internalMic"]
    emic = p["input"]["externalMic"]
    print(f"[codec2kext] {p['name']}  Vendor=0x{p['vendorId']:08X}  Subsys=0x{p['subsystemId']:08X}  AFG=0x{p['afgNid']:02X}")
    print(f"  Speaker     : DAC 0x{spk['dacNid']:02X} -> Pin 0x{spk['pinNid']:02X} (idx={spk['connIndex']}, EAPD={spk['useEapd']})")
    print(f"  Headphone   : DAC 0x{hp['dacNid']:02X} -> Pin 0x{hp['pinNid']:02X} (idx={hp['connIndex']}, EAPD={hp['useEapd']})")
    print(f"  InternalMic : Pin 0x{imic['pinNid']:02X} -> Mix/Sel 0x{imic['mixerNid']:02X}[{imic['connIndex']}] -> ADC 0x{imic['adcNid']:02X}[{imic.get('adcConnIndex', 0)}]")
    print(f"  ExternalMic : Pin 0x{emic['pinNid']:02X} -> Mix/Sel 0x{emic['mixerNid']:02X}[{emic['connIndex']}] -> ADC 0x{emic['adcNid']:02X}[{emic.get('adcConnIndex', 0)}]")


def main() -> int:
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    default_out = os.path.join(repo_root, "OpenHDA", "Generated", "CodecProfiles.inc")
    default_profiles_dir = os.path.join(repo_root, "Tools", "profiles")

    ap = argparse.ArgumentParser(
        description="One-click generator for OpenHDA/Generated/CodecProfiles.inc from ALSA codec dumps (.txt/.docx/.rtf) or JSON profiles."
    )
    ap.add_argument("inputs", nargs="+", help="Codec dump (.txt / codec#0 / .docx / .rtf) or JSON profile (.json) files")
    ap.add_argument("-o", "--output", default=default_out, help=f"Output .inc path (default: {default_out})")
    ap.add_argument("--export-json", default=None, help="Optional directory to export editable JSON profiles")
    ap.add_argument(
        "--merge",
        action="store_true",
        help="Merge with existing JSON profiles in Tools/profiles/ (deduplicating by vendorId+subsystemId)",
    )
    args = ap.parse_args()

    profiles_by_key: Dict[Tuple[int, int], dict] = {}
    order: List[Tuple[int, int]] = []

    def add_profile(p: dict) -> None:
        key = (int(p["vendorId"]), int(p["subsystemId"]))
        if key not in profiles_by_key:
            order.append(key)
        profiles_by_key[key] = p

    if args.merge and os.path.isdir(default_profiles_dir):
        for jpath in sorted(glob.glob(os.path.join(default_profiles_dir, "*.json"))):
            with open(jpath, "r", encoding="utf-8") as f:
                data = json.load(f)
            for item in (data if isinstance(data, list) else [data]):
                add_profile(item)

    for path in args.inputs:
        if path.lower().endswith(".json"):
            with open(path, "r", encoding="utf-8") as f:
                data = json.load(f)
            for item in (data if isinstance(data, list) else [data]):
                add_profile(item)
                print_summary(item)
        else:
            text = read_input_text(path)
            p = parse_codec_dump(text)
            add_profile(p)
            print_summary(p)
            if args.export_json:
                os.makedirs(args.export_json, exist_ok=True)
                slug = re.sub(r"[^a-zA-Z0-9]+", "_", p["name"]).strip("_").lower()
                jpath = os.path.join(args.export_json, f"{slug}_{p['subsystemId']:08x}.json")
                with open(jpath, "w", encoding="utf-8") as jf:
                    json.dump(p, jf, indent=2)
                print(f"[codec2kext] exported JSON: {jpath}")

    profiles = [profiles_by_key[k] for k in order]
    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    inc_text = format_inc(profiles)
    with open(args.output, "w", encoding="utf-8") as f:
        f.write(inc_text)
    print(f"[codec2kext] wrote {len(profiles)} profile(s) -> {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
