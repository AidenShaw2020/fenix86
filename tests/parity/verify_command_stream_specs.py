"""Independent GPU 3D Command-Stream & State-Object Spec Decoder + Negative Corruption Suite.

Zero shared C code with Fenix86's encoder or mock. Decodes raw hex dwords emitted by active
native/gpu_universal/gpu_3d_pipeline.c against versioned upstream hardware specifications:
  - Intel Gen 9 & Xe-HPG: Mesa gen9.xml / gen125.xml & Intel PRM Vol 2a/2b
  - AMD Polaris & RDNA 3: Linux amdgpu sid.h / gfx_8_0_d.h / Mesa radeonsi
  - NVIDIA Ada Lovelace:  open-gpu-kernel-modules cl9097.h / clC997.h & nouveau

Also runs deliberate negative corruption tests (corrupted SAMPLER_STATE DW2, illegal CUBE wrap,
constant UV in VBO, wrong AMD SPI_SHADER_PGM_LO_VS 0x00C8, wrong Intel VERTEX_ELEMENTS, wrong
NVIDIA VERTEX_STREAM stride) proving every violation is caught.

Note: Independent command-stream decoding verifies bit-level spec compliance of emitted packets
and descriptors, NOT physical silicon execution (which remains deferred to P13).
"""
import struct
import subprocess
import sys


def u32_to_f32(val: int) -> float:
    return struct.unpack("<f", struct.pack("<I", val & 0xFFFFFFFF))[0]


def verify_vbo_non_constant_uv(state: list[int], tag: str) -> None:
    vb_off = 0x200 // 4
    verts = []
    for i in range(3):
        base = vb_off + i * 10
        cx, cy, cz, cw = (u32_to_f32(state[base + k]) for k in range(4))
        if cw <= 0.0:
            raise AssertionError(f"{tag}: invalid VBO clip_w={cw}")
        x, y, z = cx / cw, cy / cw, cz / cw
        u, v = (u32_to_f32(state[base + 8 + k]) for k in range(2))
        verts.append((x, y, z, u, v, cw))
    us = [v[3] for v in verts]
    vs = [v[4] for v in verts]
    if len(set(round(u, 4) for u in us)) < 2 or len(set(round(v, 4) for v in vs)) < 2:
        raise AssertionError(f"{tag}: VBO UV coordinates are constant! u={us} v={vs}")
    # P43/P178: VBO homogeneous clip/w positions MUST project to NDC [-1.0, +1.0]x[0,1]!
    for idx, (x, y, z, _, _, _) in enumerate(verts):
        if not (-1.0001 <= x <= 1.0001 and -1.0001 <= y <= 1.0001 and 0.0 <= z <= 1.0001):
            raise AssertionError(f"{tag}: VBO vertex {idx} outside NDC [-1,+1]x[0,1]: ({x}, {y}, {z})")
    if abs(verts[0][0] - (-1.0)) > 1e-3 or abs(verts[1][0] - 1.0) > 1e-3 or abs(verts[2][1] - 1.0) > 1e-3:
        raise AssertionError(f"{tag}: VBO NDC positions mismatch expected (-1,-1),(+1,-1),(-1,+1): {verts}")


def decode_intel(cmds: list[int], state: list[int], gen: str) -> dict:
    # Mesa gen45..gen20.xml exact packet lengths & MOCS across all 13 Intel architectures
    is_gen45_5 = gen in ("gen45", "gen5")
    is_gen7_75 = gen in ("gen7", "gen75")
    is_gen8p   = gen in ("gen8", "gen9", "gen95", "gen11", "xelp", "xehpg", "xe2", "xe3")
    is_xe      = gen in ("xelp", "xehpg", "xe2", "xe3")
    is_xe_hpg_p = gen in ("xehpg", "xe2", "xe3")
    exp_sba = {
        "gen45": 8, "gen5": 8, "gen6": 10, "gen7": 10, "gen75": 10,
        "gen8": 16, "gen9": 19, "gen95": 19, "gen11": 19,
        "xelp": 22, "xehpg": 22, "xe2": 22, "xe3": 22,
    }[gen]
    exp_mocs_map = {
        "gen8": 0x78, "gen9": 0x04, "gen95": 0x04, "gen11": 0x04,
        "xelp": 0x04, "xehpg": 0x06, "xe2": 0x02, "xe3": 0x02,
    }
    exp_prim = 6 if (is_gen45_5 or gen == "gen6") else 7
    exp_pc = 4 if is_gen45_5 else (5 if (gen == "gen6" or is_gen7_75) else 6)
    pc = 0
    seen = set()
    ctx_regs = {}
    while pc < len(cmds):
        hdr = cmds[pc]
        if hdr == (0x0A << 23):  # MI_BATCH_BUFFER_END
            seen.add("MI_BATCH_BUFFER_END")
            pc += 1
            break
        client = (hdr >> 29) & 7
        if client != 3:
            raise AssertionError(f"Intel({gen}) unexpected client {client} at pc={pc}")
        subop = (hdr >> 16) & 0xFFFF
        if subop == 0x6904:  # PIPELINE_SELECT (1 DW)
            seen.add("PIPELINE_SELECT")
            pc += 1
            continue
        length = (hdr & 0xFF) + 2
        pkt = cmds[pc:pc + length]
        if len(pkt) != length:
            raise AssertionError(f"Intel({gen}) truncated packet 0x{subop:04x}")
        if subop == 0x6101:  # STATE_BASE_ADDRESS
            assert length == exp_sba, f"Intel({gen}) SBA len {length} != {exp_sba}"
            if is_gen45_5:
                assert (pkt[1] & ~0xFFF) == (pkt[2] & ~0xFFF) and (pkt[1] & 1) == 1, \
                    f"Intel({gen}) GeneralStateBase must match state_gpu: dw1={pkt[1]:#x} dw2={pkt[2]:#x}"
            elif is_gen8p:
                exp_mocs = exp_mocs_map[gen]
                mocs_dws = (1, 4, 6, 8, 10) + ((16,) if exp_sba >= 19 else ())
                for dw_idx in mocs_dws:
                    assert ((pkt[dw_idx] >> 4) & 0x7F) == exp_mocs, \
                        f"Intel({gen}) SBA DW{dw_idx} MOCS[10:4] != {exp_mocs:#x}: {pkt[dw_idx]:#x}"
                assert ((pkt[3] >> 16) & 0x7F) == exp_mocs, f"Intel({gen}) SBA DW3 StatelessMOCS != {exp_mocs:#x}: {pkt[3]:#x}"
                if is_xe_hpg_p:
                    assert ((pkt[3] >> 23) & 7) == 2, f"Intel({gen}) SBA DW3 L1CC != WB(2): {pkt[3]:#x}"
                if exp_sba >= 22:
                    assert ((pkt[19] >> 4) & 0x7F) == exp_mocs, f"Intel({gen}) SBA DW19 BindlessSamplerMOCS != {exp_mocs:#x}"
            seen.add("STATE_BASE_ADDRESS")
        elif subop == 0x7801 and (is_gen45_5 or gen == "gen6"):  # 3DSTATE_BINDING_TABLE_POINTERS
            exp_bt = 6 if is_gen45_5 else 4
            assert length == exp_bt, f"Intel({gen}) BT len {length} != {exp_bt}"
            seen.add("BT_PS")
        elif subop == 0x7800 and is_gen45_5:
            assert length == 7
            vs_off, clip_off, sf_off, wm_off, cc_off = pkt[1], pkt[3] & ~1, pkt[4], pkt[5], pkt[6]
            assert vs_off == 0x280 and (pkt[3] & 1) == 1 and clip_off == 0x2C0 and sf_off == 0x300 and wm_off == 0x340 and cc_off == 0x100, \
                f"Intel({gen}) 3DSTATE_PIPELINED_POINTERS invalid pointers: {pkt[1:7]}"
            vs_st = state[vs_off // 4: vs_off // 4 + 7]
            cl_st = state[clip_off // 4: clip_off // 4 + 11]
            sf_st = state[sf_off // 4: sf_off // 4 + 8]
            wm_st = state[wm_off // 4: wm_off // 4 + 8]
            assert (vs_st[0] & ~0x3F) == 0x800 and ((vs_st[0] >> 1) & 7) >= 1 and (vs_st[6] & 1) == 1 and ((vs_st[3] >> 11) & 0x3F) >= 2 and (vs_st[3] & 0xF) == 1, f"Gen4.5/5 VS_STATE invalid: {vs_st}"
            assert (cl_st[5] & ((1 << 30) | (1 << 28) | (1 << 27))) == ((1 << 30) | (1 << 28) | (1 << 27)) and ((cl_st[5] >> 13) & 7) == 0, f"Gen4.5/5 CLIP_STATE invalid: {cl_st[5]:#x}"
            assert ((sf_st[3] >> 11) & 0x3F) >= 2 and (sf_st[5] & ~0x1F) == 0x140 and (sf_st[5] & 2) != 0 and sf_st[6] == 0, f"Gen4.5/5 SF_STATE invalid: {sf_st}"
            assert (wm_st[4] & ~0x1F) == 0x0C0 and ((wm_st[4] >> 2) & 7) == 1 and (wm_st[5] & ((1 << 19) | (1 << 1))) == ((1 << 19) | (1 << 1)) and wm_st[6] == 0, f"Gen4.5/5 WM_STATE invalid: {wm_st}"
            seen.add("VS"); seen.add("SMP_PS"); seen.add("BLD_PTR"); seen.add("PS")
        elif subop == 0x7802 and gen == "gen6":
            assert length == 4; seen.add("SMP_PS")
        elif subop == 0x780E and gen == "gen6":
            assert length == 4 and pkt[1] == (0x100 | 1) and pkt[2] == (0x1C0 | 1) and pkt[3] == (0x180 | 1), \
                f"Intel(gen6) CC_STATE_POINTERS invalid: {pkt[1:4]}"
            seen.add("BLD_PTR"); seen.add("DS_PTR")
        elif subop == 0x7814 and gen == "gen6":
            assert length == 9 and ((pkt[4] >> 16) & 0x7F) == 6 and (pkt[5] & ((1 << 19) | (1 << 1))) == ((1 << 19) | (1 << 1)), \
                f"Intel(gen6) 3DSTATE_WM missing ThreadDispatchEnable/16-Px/GRF6: dw4={pkt[4]:#x} dw5={pkt[5]:#x}"
            seen.add("PS")
        elif subop == 0x7905 and (is_gen45_5 or gen == "gen6"):  # 3DSTATE_DEPTH_BUFFER (Gen4.5-5=6, Gen6=7)
            exp_db = 6 if is_gen45_5 else 7
            assert length == exp_db, f"Intel({gen}) DEPTH_BUF len {length} != {exp_db}"
            seen.add("DEPTH_BUF")
        elif subop == 0x7823:  # 3DSTATE_VIEWPORT_STATE_POINTERS_CC
            assert gen in ("gen9", "gen95") and length == 2 and pkt[1] == 0x1A0
            offset = pkt[1] // 4
            assert list(state[offset:offset+2]) == [0, 0x3F800000], "Gen9 CC depth range"
            seen.add("CC_VIEWPORT")
        elif subop == 0x782A:  # 3DSTATE_BINDING_TABLE_POINTERS_PS (PRM Vol 2: EXACTLY 2 DW!)
            assert length == 2, f"3DSTATE_BINDING_TABLE_POINTERS_PS len {length} != 2"
            seen.add("BT_PS")
        elif subop == 0x782F:  # 3DSTATE_SAMPLER_STATE_POINTERS_PS (2 DW)
            assert length == 2
            seen.add("SMP_PS")
        elif subop == 0x7824:  # 3DSTATE_BLEND_STATE_POINTERS (2 DW)
            assert length == 2
            seen.add("BLD_PTR")
        elif subop == 0x7825 and is_gen7_75:  # 3DSTATE_DEPTH_STENCIL_STATE_POINTERS (2 DW per gen70.xml)
            assert length == 2 and pkt[1] == (0x1C0 | 1), f"Intel({gen}) DS_STATE_POINTERS invalid: {pkt[1]:#x}"
            seen.add("DS_PTR")
        elif subop == 0x784E:  # 3DSTATE_WM_DEPTH_STENCIL
            exp_wmds = 4 if is_xe else 3
            assert length == exp_wmds, f"Intel({gen}) WM_DEPTH_STENCIL len {length} != {exp_wmds}"
            seen.add("WM_DS")
        elif subop == 0x7805:  # 3DSTATE_DEPTH_BUFFER (7 DW Gen7-7.5, 8 DW Gen8-12.0, 10 DW Gen12.5+ per gen90/120/125.xml)
            exp_db = 7 if is_gen7_75 else (10 if is_xe_hpg_p else 8)
            assert length == exp_db, f"Intel({gen}) DEPTH_BUF len {length} != {exp_db}"
            if ((pkt[1] >> 29) & 7) == 1:
                if is_xe:
                    assert ((pkt[1] >> 24) & 7) == 5 and ((pkt[1] >> 18) & 7) == 0, \
                        f"Intel({gen}) DEPTH_BUF SurfaceFormat[26:24] != D16_UNORM(5): {pkt[1]:#x}"
                    assert ((pkt[4] >> 1) & 0x3FFF) == 15 and ((pkt[4] >> 17) & 0x3FFF) == 15, \
                        f"Intel({gen}) DEPTH_BUF Width[14:1]/Height[30:17] != 15: {pkt[4]:#x}"
                else:
                    assert ((pkt[1] >> 18) & 7) == 5, f"Intel({gen}) DEPTH_BUF SurfaceFormat[20:18] != 5: {pkt[1]:#x}"
                    dw_wh = pkt[3] if is_gen7_75 else pkt[4]
                    assert ((dw_wh >> 4) & 0x3FFF) == 15 and ((dw_wh >> 18) & 0x3FFF) == 15, \
                        f"Intel({gen}) DEPTH_BUF Width[17:4]/Height[31:18] != 15: {dw_wh:#x}"
            seen.add("DEPTH_BUF")
        elif subop == 0x7810:  # 3DSTATE_VS (6 DW Gen6-7.5, 9 DW Gen8+; MUST point KSP=0x800 & Enable=1!)
            if gen == "gen6" or is_gen7_75:
                assert length == 6 and pkt[1] == 0x800 and (pkt[5] & 1) == 1 and ((pkt[4] >> 11) & 0x3F) >= 2
            else:
                assert length == 9 and pkt[1] == 0x800 and (pkt[7] & 7) == ((1 << 2) | 1) and ((pkt[6] >> 11) & 0x3F) >= 2 and ((pkt[8] >> 16) & 0x1F) >= 2 and (pkt[8] & 0xFF) == 0, \
                    f"Intel({gen}) 3DSTATE_VS DW7/DW8 invalid (SIMD8[2] / URBOutLen[20:16]): dw7={pkt[7]:#x} dw8={pkt[8]:#x}"
            seen.add("VS")
        elif subop == 0x7812:  # 3DSTATE_CLIP (4 DW: DW1 EarlyCull[18] + Gen7-7.5 CullMode=NONE[17:16]; DW2 ClipEnable|D3D|VPXY)
            assert length == 4 and (pkt[2] & ((1 << 31) | (1 << 30) | (1 << 28))) == ((1 << 31) | (1 << 30) | (1 << 28)), \
                f"Intel({gen}) 3DSTATE_CLIP DW2 missing D3D APIMode/ClipEnable: {pkt[2]:#x}"
            if is_gen7_75:
                assert (pkt[1] & (3 << 16)) == (1 << 16) and (pkt[1] & (1 << 18)) != 0, \
                    f"Intel({gen}) 3DSTATE_CLIP DW1 missing CullMode=NONE(1<<16) or EarlyCull(1<<18): {pkt[1]:#x}"
            elif is_gen8p:
                assert pkt[1] == (1 << 18), f"Intel({gen}) 3DSTATE_CLIP DW1 != EarlyCull(1<<18): {pkt[1]:#x}"
            seen.add("CLIP_D3D")
        elif subop == 0x7813 and gen == "gen6":  # Gen 6 3DSTATE_SF (20 DW, DW1 attrs/URB, DW2 VPTransform, DW3 Cull=NONE)
            assert length == 20 and pkt[1] == ((2 << 22) | (2 << 11) | (1 << 4)) and (pkt[2] & 2) != 0 and ((pkt[3] >> 29) & 3) == 1, \
                f"Intel(gen6) 3DSTATE_SF invalid: {pkt[1:4]}"
            seen.add("SF_GEN6")
        elif subop == 0x7813 and is_gen7_75:  # Gen 7-7.5 3DSTATE_SF (7 DW, DW2[30:29] CullMode=NONE=1)
            assert length == 7 and ((pkt[2] >> 29) & 3) == 1, f"Intel({gen}) 3DSTATE_SF DW2 CullMode != NONE(1): {pkt[2]:#x}"
        elif subop == 0x7814 and (is_gen7_75 or is_gen8p):  # 3DSTATE_WM (gen7-7.5: 3 DW + ThreadDispatchEn[29]|Kills[25]; gen8+: 2 DW)
            if is_gen7_75:
                assert length == 3 and (pkt[1] & ((1 << 29) | (1 << 25) | (1 << 11))) == ((1 << 29) | (1 << 25) | (1 << 11)), \
                    f"Intel({gen}) 3DSTATE_WM DW1 missing ThreadDispatchEn(29)/KillsPixel(25)/Bary(11): {pkt[1]:#x}"
            else:
                assert length == 2 and pkt[1] == (1 << 11), f"Intel({gen}) 3DSTATE_WM DW1 != Bary(11): {pkt[1]:#x}"
            seen.add("WM")
        elif subop == 0x7820:  # 3DSTATE_PS (8 DW Gen7-7.5, 12 DW Gen8+)
            if is_gen7_75:
                assert length == 8 and (pkt[4] & 2) != 0 and ((pkt[5] >> 16) & 0x7F) == 6
            else:
                assert length == 12 and (pkt[6] & 2) != 0 and ((pkt[7] >> 16) & 0x7F) == 6
            seen.add("PS")
        elif subop == 0x784D:  # 3DSTATE_PS_BLEND (2 DW, WyseDOS gen8_3d.c / Mesa gen80..gen20.xml)
            assert length == 2 and (pkt[1] & (1 << 30)) != 0 and (pkt[1] & (1 << 29)) != 0 and (pkt[1] & (1 << 8)) != 0, \
                f"Intel({gen}) 3DSTATE_PS_BLEND missing HasWriteableRT/Blend/AlphaTest: {pkt[1]:#x}"
            assert ((pkt[1] >> 14) & 0x1F) == 0x03 and ((pkt[1] >> 9) & 0x1F) == 0x13, \
                f"Intel({gen}) 3DSTATE_PS_BLEND color factors != SRC_ALPHA(3)/INV_SRC_ALPHA(0x13): {pkt[1]:#x}"
            seen.add("PS_BLEND")
        elif subop == 0x784F:  # 3DSTATE_PS_EXTRA (2 DW: bit 31 Valid, bit 28 KillsPixel, bit 8 AttributeEnable)
            assert length == 2 and (pkt[1] & ((1 << 31) | (1 << 28) | (1 << 8))) == ((1 << 31) | (1 << 28) | (1 << 8)), \
                f"Intel({gen}) 3DSTATE_PS_EXTRA missing Valid/KillsPixel/AttributeEnable: {pkt[1]:#x}"
            seen.add("PS_EXTRA")
        elif subop == 0x781F:  # 3DSTATE_SBE (gen7-7.5: ReadOff[9:4]=1; gen8+: ForceLen[29]|ForceOff[28]|ReadOff[10:5]=1)
            if is_gen7_75:
                assert ((pkt[1] >> 4) & 0x3F) == 1 and (pkt[1] & ((1 << 29) | (1 << 28))) == 0, \
                    f"Intel({gen}) SBE DW1 invalid (ReadOff[9:4]=1, no Gen8+ Force bits): {pkt[1]:#x}"
            else:
                assert (pkt[1] & ((1 << 29) | (1 << 28))) == ((1 << 29) | (1 << 28)), f"Intel({gen}) SBE missing ForceLen/Off: {pkt[1]:#x}"
                assert ((pkt[1] >> 5) & 0x3F) == 1, f"Intel({gen}) SBE ReadOffset[10:5] != 1: {pkt[1]:#x}"
            seen.add("SBE")
        elif subop == 0x780D:  # Gen 6: 3DSTATE_VIEWPORT_STATE_POINTERS (4 DW); Gen 8+: 3DSTATE_MULTISAMPLE (2 DW)
            if gen == "gen6":
                assert length == 4 and (pkt[0] & ((1 << 11) | (1 << 10))) == ((1 << 11) | (1 << 10)) and pkt[1] == 0x160 and pkt[2] == 0x140, \
                    f"Intel(gen6) 3DSTATE_VIEWPORT_STATE_POINTERS invalid: {pkt}"
                seen.add("VP_GEN6")
            else:
                assert length == 2
                seen.add("MULTISAMPLE")
        elif subop == 0x7818:  # 3DSTATE_SAMPLE_MASK (2 DW Gen7+, SampleMask=1)
            assert length == 2 and pkt[1] == 1, f"Intel({gen}) SAMPLE_MASK != 1: {pkt[1]:#x}"
            seen.add("SAMPLE_MASK")
        elif subop == 0x784A and is_gen8p:  # 3DSTATE_VF_SGVS (2 DW, VertexID/InstanceID disabled)
            assert length == 2 and pkt[1] == 0, f"Intel({gen}) 3DSTATE_VF_SGVS non-zero (corrupts VUE): {pkt[1]:#x}"
            seen.add("VF_SGVS")
        elif subop == 0x7849 and is_gen8p:  # 3DSTATE_VF_INSTANCING (3 DW, InstancingEnable=0)
            assert length == 3 and (pkt[1] & (1 << 8)) == 0 and pkt[2] == 0, \
                f"Intel({gen}) 3DSTATE_VF_INSTANCING enabled or non-zero step: {pkt}"
            seen.add(f"VF_INST_{pkt[1] & 0x3F}")
        elif subop == 0x7850:  # 3DSTATE_RASTER (5 DW Gen8+, CullMode=NONE)
            assert length == 5 and (pkt[1] & (3 << 16)) == (1 << 16), f"Intel({gen}) RASTER CullMode != NONE: {pkt[1]:#x}"
            seen.add("RASTER")
        elif subop == 0x7900:  # 3DSTATE_DRAWING_RECTANGLE (4 DW, all Intel gens)
            assert length == 4 and pkt[1] == 0 and pkt[2] == ((15 << 16) | 15), f"Intel({gen}) DRAWING_RECT mismatch: {pkt[1:4]}"
            seen.add("DRAW_RECT")
        elif subop == 0x7808:  # 3DSTATE_VERTEX_BUFFERS (5 DW; Gen8+ requires MOCS[22:16] & AddressModifyEnable bit 14!)
            assert length == 5
            if is_gen8p:
                exp_vb_mocs = exp_mocs_map[gen]
                assert (pkt[1] & (1 << 14)) != 0 and ((pkt[1] >> 16) & 0x7F) == exp_vb_mocs, \
                    f"Intel({gen}) VERTEX_BUFFERS missing AddressModifyEnable(14) or MOCS({exp_vb_mocs}): {pkt[1]:#x}"
            seen.add("VB")
        elif subop == 0x7809:  # 3DSTATE_VERTEX_ELEMENTS (4 elements = 9 DW; Gen4.5-5 requires DestOffset 0/4/8/12 in DW1[7:0]!)
            assert length == 9, f"Intel VE must be 9 DW (VUE Header + 3 attrs), got {length}"
            d_off = (0, 4, 8, 12) if is_gen45_5 else (0, 0, 0, 0)
            valid = 1 << (26 if is_gen45_5 else 25)
            assert list(pkt[1:9:2]) == [valid, valid, valid | 16, valid | 0x850020], "Intel VE valid, VB index, format or offset"
            assert pkt[2] == (0x22220000 | d_off[0]), f"Slot 0 VUE Header mismatch: {pkt[2]:#x}"
            assert pkt[4] == (0x11110000 | d_off[1]), f"Slot 1 clip.xyzw mismatch: {pkt[4]:#x}"
            assert pkt[6] == (0x11110000 | d_off[2]), f"Slot 2 color.rgba mismatch: {pkt[6]:#x}"
            assert pkt[8] == (0x11230000 | d_off[3]), f"Slot 3 uv mismatch: {pkt[8]:#x}"
            seen.add("VE")
        elif subop == 0x7B00:  # 3DPRIMITIVE (6 DW Gen4.5-6, 7 DW Gen7+, zero inline vertices)
            assert length == exp_prim
            assert (pkt[1] if exp_prim == 6 else pkt[2]) == 3
            seen.add("3DPRIMITIVE")
        elif subop == 0x7A00:  # PIPE_CONTROL (4 DW Gen4.5-5, 5 DW Gen6-7.5, 6 DW Gen8+ per gen45..gen20.xml)
            assert length == exp_pc, f"Intel({gen}) PIPE_CONTROL len {length} != {exp_pc}"
            if is_gen45_5:
                assert (pkt[0] & ((1 << 14) | (1 << 12))) == ((1 << 14) | (1 << 12)), \
                    f"Intel({gen}) PIPE_CONTROL DW0 missing WriteImm(14)/WriteCacheFlush(12): {pkt[0]:#x}"
                assert (pkt[1] & (1 << 2)) != 0, f"Intel({gen}) PIPE_CONTROL DW1 missing DAT_GGTT(bit 2): {pkt[1]:#x}"
            elif gen == "gen6":
                assert (pkt[2] & (1 << 2)) != 0, f"Intel(gen6) PIPE_CONTROL DW2 missing DAT_GGTT(bit 2): {pkt[2]:#x}"
            else:
                assert (pkt[1] & (1 << 24)) != 0, f"Intel({gen}) PIPE_CONTROL DW1 missing DAT_GGTT(bit 24): {pkt[1]:#x}"
            seen.add("PIPE_CONTROL")
        pc += length

    req = {"PIPELINE_SELECT", "STATE_BASE_ADDRESS", "BT_PS", "SMP_PS", "BLD_PTR",
           "DEPTH_BUF", "PS", "DRAW_RECT", "VB", "VE", "3DPRIMITIVE", "PIPE_CONTROL", "MI_BATCH_BUFFER_END"}
    if gen == "gen6":
        req |= {"DS_PTR", "SF_GEN6", "VP_GEN6"}
    elif is_gen7_75:
        req |= {"DS_PTR"}
    if gen == "gen6" or is_gen7_75 or is_gen8p:
        req |= {"VS", "CLIP_D3D"}
    if is_gen7_75 or is_gen8p:
        req |= {"SBE", "SAMPLE_MASK", "WM"}
    if is_gen8p:
        req |= {"WM_DS", "PS_BLEND", "PS_EXTRA", "MULTISAMPLE", "RASTER", "VF_SGVS",
                "VF_INST_0", "VF_INST_1", "VF_INST_2", "VF_INST_3"}
    if gen in ("gen9", "gen95"):
        req.add("CC_VIEWPORT")
    assert req.issubset(seen), f"Intel({gen}) missing commands: {req - seen}"

    # Verify SAMPLER_STATE (0x0C0) per WyseDOS v9x_intel_gen8_sampler / Mesa gen5..gen20.xml
    smp = state[0x0C0 // 4: 0x0C0 // 4 + 4]
    assert smp[2] == 0, f"Intel SAMPLER_STATE DW2 (BorderColorPtr) polluted: {smp[2]:#x}"
    if is_gen45_5 or gen == "gen6":
        assert ((smp[0] >> 27) & 7) == 1 and ((smp[0] >> 24) & 7) == 1, f"Intel({gen}) SAMPLER filter != LINEAR: {smp[0]:#x}"
    else:
        assert ((smp[0] >> 17) & 7) == 1 and ((smp[0] >> 14) & 7) == 1, f"Intel({gen}) SAMPLER filter [19:17]/[16:14] != LINEAR: {smp[0]:#x}"
        assert (smp[0] & (7 << 27)) == 0, f"Intel({gen}) SAMPLER DW0 [29:27] must not be polluted: {smp[0]:#x}"
        assert ((smp[3] >> 13) & 0x3F) == 0x3F, f"Intel({gen}) SAMPLER LINEAR missing rounding enables [18:13]: {smp[3]:#x}"
    tcx, tcy = (smp[3] >> 6) & 7, (smp[3] >> 3) & 7
    assert tcx == 1 and tcy == 1, f"Intel SAMPLER TCX/TCY must be MIRROR=1 (got {tcx}, {tcy})"
    if is_gen7_75:
        ss_rt  = state[0x040 // 4: 0x040 // 4 + 8]
        ss_tex = state[0x080 // 4: 0x080 // 4 + 8]
        if gen == "gen7":
            assert ss_rt[7] == 0 and ss_tex[7] == 0, f"Intel(gen7) Ivy Bridge RENDER_SURFACE_STATE DW7 must be MBZ(0): rt={ss_rt[7]:#x} tex={ss_tex[7]:#x}"
        else:
            assert ss_rt[7] != 0 and ss_tex[7] != 0, f"Intel(gen75) Haswell RENDER_SURFACE_STATE DW7 missing ShaderChannelSelect: rt={ss_rt[7]:#x}"
    if is_gen8p:
        exp_mocs = exp_mocs_map[gen]
        ss_rt  = state[0x040 // 4: 0x040 // 4 + 16]
        ss_tex = state[0x080 // 4: 0x080 // 4 + 16]
        assert ss_rt[1] == (exp_mocs << 24) and (ss_rt[0] & (1 << 8)) != 0, f"Intel({gen}) RT surface state MOCS/RW invalid: {ss_rt[0]:#x}, {ss_rt[1]:#x}"
        assert ss_tex[1] == (exp_mocs << 24) and (ss_tex[0] & (1 << 8)) == 0, f"Intel({gen}) TEX surface state MOCS/RW invalid: {ss_tex[0]:#x}, {ss_tex[1]:#x}"
        vp = state[0x140 // 4: 0x140 // 4 + 16]
        assert vp[8] == 0xBF800000 and vp[9] == 0x3F800000 and vp[10] == 0xBF800000 and vp[11] == 0x3F800000, \
            f"Intel({gen}) SF_CLIP_VIEWPORT guardband != [-1,+1]: {vp[8:12]}"
        assert vp[12] == 0 and abs(u32_to_f32(vp[13]) - 15.0) < 1e-3 and vp[14] == 0 and abs(u32_to_f32(vp[15]) - 15.0) < 1e-3, \
            f"Intel({gen}) SF_CLIP_VIEWPORT X/Y Max ViewPort != (15.0, 15.0): {vp[12:16]}"

    # Verify BLEND_STATE / COLOR_CALC_STATE (0x100) per Mesa gen45/gen5.xml, gen60.xml (Gen6-7.5) & gen80..gen20.xml (Gen8+)
    bld = state[0x100 // 4: 0x100 // 4 + 8]
    cc  = state[0x180 // 4: 0x180 // 4 + 2]
    if is_gen45_5:
        assert (bld[2] & ((1 << 15) | (1 << 11))) == ((1 << 15) | (1 << 11)), \
            f"Intel({gen}) COLOR_CALC_STATE DW2 missing DepthTestEn/DepthWriteEn: {bld[2]:#x}"
        assert (bld[3] & ((1 << 12) | (1 << 11))) == ((1 << 12) | (1 << 11)), \
            f"Intel({gen}) COLOR_CALC_STATE DW3 missing BlendEn/AlphaTestEn: {bld[3]:#x}"
        assert ((bld[5] >> 7) & 0x1F) == 0x03 and ((bld[5] >> 2) & 0x1F) == 0x13, \
            f"Intel({gen}) COLOR_CALC_STATE DW5 alpha blend factors invalid: {bld[5]:#x}"
        assert ((bld[6] >> 24) & 0x1F) == 0x03 and ((bld[6] >> 19) & 0x1F) == 0x13 and (bld[6] & (1 << 1)) != 0, \
            f"Intel({gen}) COLOR_CALC_STATE DW6 color blend/clamp invalid: {bld[6]:#x}"
        assert bld[7] <= 255, f"Intel({gen}) COLOR_CALC_STATE DW7 UNORM8 AlphaRef invalid: {bld[7]:#x}"
        wm = state[0x340 // 4: 0x340 // 4 + 8]
        assert (wm[3] & 0xF) == 6 and ((wm[4] >> 2) & 7) == 1 and (wm[4] & ~0x1F) == 0x0C0 and wm[6] == 0, \
            f"Intel({gen}) WM_STATE invalid: DW3={wm[3]:#x} DW4={wm[4]:#x} DW6={wm[6]:#x}"
    elif gen == "gen6" or is_gen7_75:
        assert (bld[0] & (1 << 31)) != 0 and ((bld[0] >> 5) & 0x1F) == 0x03 and (bld[0] & 0x1F) == 0x13, \
            f"Intel({gen}) Gen6-7.5 BLEND_STATE_ENTRY DW0 invalid: {bld[0]:#x}"
        assert (bld[1] & (1 << 1)) != 0 and (bld[1] & (1 << 16)) != 0 and bld[2] == 0, \
            f"Intel({gen}) Gen6-7.5 BLEND_STATE_ENTRY DW1/DW2 invalid: {bld[1]:#x}, {bld[2]:#x}"
        ds = state[0x1C0 // 4: 0x1C0 // 4 + 3]
        assert (ds[2] & ((1 << 31) | (1 << 26))) == ((1 << 31) | (1 << 26)), \
            f"Intel({gen}) DEPTH_STENCIL_STATE DW2 missing DepthTestEn/DepthWriteEn: {ds[2]:#x}"
    else:
        assert bld[2] == (1 << 1), f"Intel BLEND_STATE DW2 must have Pre-Blend Clamp=1 (got {bld[2]:#x})"
        assert (bld[0] & (1 << 31)) == 0, f"Intel BLEND_STATE DW0 bit 31 (AlphaToCoverage) must be 0 (got {bld[0]:#x})"
        assert (bld[0] & (1 << 27)) != 0 and (bld[1] & (1 << 31)) != 0, f"Intel BLEND_STATE alpha_test/blend missing: {bld[0]:#x}, {bld[1]:#x}"
        assert ((bld[1] >> 26) & 0x1F) == 0x03 and ((bld[1] >> 21) & 0x1F) == 0x13, f"Intel BLEND_STATE factors != SRC_ALPHA(3)/INV_SRC_ALPHA(0x13): {bld[1]:#x}"
    assert (cc[0] & 1) == 0 and cc[1] <= 255, f"Intel COLOR_CALC_STATE UNORM8 AlphaRef invalid: {cc[0]:#x}, {cc[1]:#x}"

    # Verify SF_CLIP_VIEWPORT float32 X/Y Min/Max ViewPort DW12..15 (0x140) per official Mesa gen80.xml (NOT integers!)
    vp = state[0x140 // 4: 0x140 // 4 + 16]
    assert vp[12] == 0 and abs(u32_to_f32(vp[13]) - 15.0) < 1e-3 and vp[14] == 0 and abs(u32_to_f32(vp[15]) - 15.0) < 1e-3, \
        f"Intel({gen}) SF_CLIP_VIEWPORT float32 X/Y Max ViewPort != (15.0, 15.0): {vp[12:16]}"

    verify_vbo_non_constant_uv(state, f"intel_{gen}")
    spec_map = {
        "gen45": "Mesa gen45.xml", "gen5": "Mesa gen5.xml", "gen6": "Mesa gen6.xml",
        "gen7": "Mesa gen7.xml", "gen75": "Mesa gen75.xml", "gen8": "Mesa gen8.xml",
        "gen9": "Mesa gen9.xml", "gen95": "Mesa gen9.xml", "gen11": "Mesa gen11.xml",
        "xelp": "Mesa gen12.xml", "xehpg": "Mesa gen125.xml", "xe2": "Mesa gen20.xml", "xe3": "Mesa gen30.xml",
    }
    return {"packets_decoded": len(seen), "spec": spec_map[gen]}


def check_gfx7_fence(cmds: list[int]) -> None:
    assert len(cmds) >= 12
    first, last = cmds[-12:-6], cmds[-6:]
    assert first[:4] == last[:4] and first[:2] == [0xc0044700, 0x30514]
    assert first[2] % 4 == 0 and first[3] >> 16 == 0x2000
    assert first[5] == last[5] == 0 and last[4] != 0 and first[4] == last[4] - 1


def decode_amd(cmds: list[int], state: list[int], tag: str) -> dict:
    if tag == "amd_gcn2":
        check_gfx7_fence(cmds)
    is_terascale = tag.startswith("amd_terascale")
    is_gcn1      = (tag == "amd_gcn1")
    is_gfx9p     = tag in ("amd_vega", "amd_rdna1", "amd_rdna2", "amd_rdna3", "amd_rdna4")
    is_rdna      = "rdna" in tag
    is_gfx12     = (tag == "amd_rdna4")
    pc = 0
    seen = set()
    ctx_regs = {}
    sh_regs = {}
    vs_addr = None
    ps_addr = None
    while pc < len(cmds):
        hdr = cmds[pc]
        assert (hdr >> 30) == 3, f"{tag}: expected PM4 Type-3 at pc={pc}"
        cnt = ((hdr >> 16) & 0x3FFF) + 2
        op = (hdr >> 8) & 0xFF
        pkt = cmds[pc:pc + cnt]
        assert len(pkt) == cnt
        if tag == "amd_gcn2" and op in (0x43, 0x28, 0x2F, 0x2A):
            assert pkt[1:] == {0x43: [0x28C40000, 0xFFFFFFFF, 0, 10],
                               0x28: [0x80000000, 0x80000000],
                               0x2F: [1], 0x2A: [0]}[op]
        elif op == 0x68:  # SET_CONFIG_REG (TeraScale VGT_PRIMITIVE_TYPE = 0x0256)
            assert is_terascale, f"{tag}: unexpected TeraScale SET_CONFIG_REG 0x68 on GCN/RDNA"
            if pkt[1] == 0x0256 and pkt[2] == 4:
                seen.add("VGT_PRIMITIVE_TYPE_TRILIST")
        elif op == 0x69:  # SET_CONTEXT_REG
            reg = pkt[1]
            for k, val in enumerate(pkt[2:]):
                ctx_regs[reg + k] = val
            if reg == (0x0060 if is_gfx12 else 0x000C): seen.add("SCISSOR")
            elif reg == 0x010F: seen.add("VPORT")
            elif reg == (0x0214 if is_gfx12 else 0x008E): seen.add("CB_MASK")
            elif reg == (0x001B if is_gfx12 else 0x0200): seen.add("DB_DEPTH_CONTROL")
            elif reg == (0x0197 if is_gfx12 else 0x01B3): seen.add("SPI_PS_INPUT")
            elif reg == (0x02A6 if is_gfx12 else 0x02D5): seen.add("VGT_SHADER_STAGES_EN")
            elif reg == 0x02D5 and is_gfx12:
                raise AssertionError(f"{tag}: GFX12 RDNA4 must use VGT_SHADER_STAGES_EN 0x02A6, not GFX11 0x02D5!")
            elif reg == 0x0210 and is_terascale:
                ps_addr = pkt[2]; seen.add("SQ_PGM_PS")
            elif reg == 0x0104:
                assert is_terascale, f"{tag}: SX_ALPHA_TEST_CONTROL (0x0104/0x0105) does not exist on GCN/RDNA (0xa105 is mmCB_BLEND_RED)!"
                seen.add("SX_ALPHA_TEST")
            elif reg == 0x0217 and is_terascale:
                vs_addr = pkt[2]; seen.add("SQ_PGM_VS")
            elif reg == 0x0220:
                raise AssertionError(f"{tag}: fake SET_CONTEXT_REG 0x0220 is illegal (TeraScale uses PACKET3_SET_RESOURCE 0x6D / SET_SAMPLER 0x6E)!")
            elif reg == 0x0005 and is_gfx12:
                assert cnt == 9 and pkt[3] in (0, 1) and pkt[4] == 0 and pkt[5] == pkt[7] and pkt[6] == pkt[8], \
                    f"{tag}: GFX12 DB_DEPTH_SIZE_XY..DB_Z_WRITE_BASE_HI malformed: {pkt}"
                seen.add("DB_Z_BASES")
            elif reg == 0x0010 and not is_gfx12:
                assert cnt == 9 and pkt[2] in (0, 1) and pkt[3] == 0 and pkt[5] == 0 and pkt[7] == 0 and pkt[4] == pkt[6], \
                    f"{tag}: DB_Z_INFO..DB_DEPTH_SIZE malformed (bad NUM_SAMPLES, DB_STENCIL_INFO clobbered, or Z_READ!=Z_WRITE): {pkt}"
                seen.add("DB_Z_BASES")
            elif reg == 0x0318 and is_gfx12:
                assert cnt == 7 and pkt[3] == 0 and pkt[4] == 0 and pkt[5] == 0 and pkt[6] == 0, \
                    f"{tag}: GFX12 CB_COLOR0_BASE..FDCC_CONTROL polluted: {pkt}"
                seen.add("CB_COLOR0")
            elif reg == 0x0318 and not is_gfx12:
                assert cnt == 8 and pkt[5] == 0 and pkt[7] == 0, f"{tag}: CB_COLOR0_VIEW/ATTRIB polluted: {pkt[5:8]}"
                is_gfx11p = (tag == "amd_rdna3")
                fmt = (pkt[6] & 0x1F) if is_gfx11p else ((pkt[6] >> 2) & (0x3F if is_terascale else 0x1F))
                if is_terascale:
                    assert fmt in (0x08, 0x1A) and ((pkt[6] >> 15) & 3) == 1, f"{tag}: TeraScale CB_COLOR0_INFO invalid: {pkt[6]:#x}"
                else:
                    assert (not is_gfx11p or (pkt[6] & 0x60) == 0), f"{tag}: RDNA3 CB_COLOR0_INFO legacy shift<<2 bits[6:5] non-zero: {pkt[6]:#x}"
                    assert fmt in (4, 10) and ((pkt[6] >> 11) & 3) == 1, f"{tag}: CB_COLOR0_INFO invalid: {pkt[6]:#x}"
                seen.add("CB_COLOR0")
        elif op == 0x6D:  # PACKET3_SET_RESOURCE (TeraScale 1-3 evergreend.h ONLY!)
            assert is_terascale and cnt == 10, f"{tag}: unexpected PACKET3_SET_RESOURCE(0x6D) cnt={cnt}"
            if pkt[1] == 0:
                assert (pkt[2] & 7) == 1 and (pkt[9] >> 30) == 2 and (pkt[9] & 0x3F) in (0x1A, 0x08, 0x0B, 0x0A), \
                    f"{tag}: TeraScale SQ_TEX_RESOURCE invalid: {pkt[2:10]}"
                seen.add("TS_TEX_RSRC")
            elif pkt[1] == 8:
                assert (pkt[9] >> 30) == 3 and ((pkt[4] >> 8) & 0x7FF) == 40, \
                    f"{tag}: TeraScale SQ_VTX_CONSTANT VBO invalid: {pkt[2:10]}"
                seen.add("TS_VBO_RSRC")
        elif op == 0x6E:  # PACKET3_SET_SAMPLER (TeraScale 1-3 evergreend.h ONLY!)
            assert is_terascale and cnt == 5 and pkt[1] == 0 and (pkt[4] >> 31) == 1, \
                f"{tag}: TeraScale SQ_TEX_SAMPLER invalid: {pkt}"
            seen.add("TS_SAMPLER")
        elif op == 0x76:  # SET_SH_REG (GCN/RDNA ONLY — illegal on TeraScale!)
            assert not is_terascale, f"{tag}: SET_SH_REG (0x76) does not exist on TeraScale 1-3!"
            reg = pkt[1]
            for k, val in enumerate(pkt[2:]):
                sh_regs[reg + k] = val
            if reg == 0x00C8:
                raise AssertionError(f"{tag}: wrong AMD VS SH offset 0x00C8 (must be 0x0048 GFX6-10 / 0x0088 GFX11 / 0x0084 GFX12!)")
            if is_gfx12:
                if reg in (0x0048, 0x0088):
                    raise AssertionError(f"{tag}: GFX12 RDNA4 must use SPI_SHADER_PGM_LO_GS 0x0084, not {reg:#x}!")
                if reg == 0x0084:
                    vs_addr = pkt[2]; seen.add("SPI_PGM_VS_0x48")
                elif reg == 0x008A:
                    assert cnt == 6 and (pkt[4] | pkt[5]) != 0, f"{tag}: GFX12 RSRC1/2 + USER_DATA_GS_0..1 malformed: {pkt}"
                    seen.add("SPI_USER_DATA_VS")
            elif tag == "amd_rdna3":
                if reg == 0x0048:
                    raise AssertionError(f"{tag}: legacy VS 0x0048 removed in GFX11/RDNA3 (must use NGG GS 0x0088!)")
                if reg == 0x0088:
                    vs_addr = pkt[2]; seen.add("SPI_PGM_VS_0x48")
                elif reg == 0x008C:
                    assert cnt == 4 and (pkt[2] | pkt[3]) != 0, f"{tag}: SPI_SHADER_USER_DATA_GS_0..1 zero/malformed: {pkt}"
                    seen.add("SPI_USER_DATA_VS")
            else:
                if reg == 0x0048:
                    vs_addr = pkt[2]; seen.add("SPI_PGM_VS_0x48")
                    if tag == "amd_gcn2":
                        assert cnt == 6 and (pkt[4] & 63) >= 2, "GFX7 VS needs v0..v9"
                        assert ((pkt[5] >> 1) & 31) == 2, "GFX7 VS needs descriptor pointer in s[0:1]"
                elif reg == 0x004C:
                    assert cnt == 4 and (pkt[2] | pkt[3]) != 0, f"{tag}: SPI_SHADER_USER_DATA_VS_0..1 zero/malformed: {pkt}"
                    seen.add("SPI_USER_DATA_VS")
            if reg == 0x0008:
                ps_addr = pkt[2]; seen.add("SPI_PGM_PS_0x08")
            elif reg == 0x000C:
                assert cnt == 10, f"{tag}: SPI_SHADER_USER_DATA_PS_0..7 must carry 8 SGPRs (ptrs + alpha-test ctrl/ref), got cnt={cnt}"
                seen.add("SPI_USER_DATA_PS")
        elif op == 0x79:  # SET_UCONFIG_REG (GCN/RDNA ONLY — illegal on TeraScale!)
            assert not is_terascale, f"{tag}: SET_UCONFIG_REG (0x79) does not exist on TeraScale 1-3!"
            if pkt[1] == (0x10000242 if tag == "amd_gcn2" else 0x0242) and pkt[2] == 4:
                seen.add("VGT_PRIMITIVE_TYPE_TRILIST")
        elif op == 0x2D:  # PACKET3_DRAW_INDEX_AUTO (EXACTLY 3 DW)
            assert cnt == 3 and pkt[1] == 3 and pkt[2] == 2, f"{tag}: expected AUTO_INDEX without inline indices"
            seen.add("DRAW_INDEX_AUTO")
        elif op == 0x47:
            assert (is_terascale or is_gcn1 or (tag == "amd_gcn2" and pc in (len(cmds)-12, len(cmds)-6))) and cnt == 6, f"{tag}: unexpected EVENT_WRITE_EOP(0x47) cnt={cnt}"
            seen.add("EOP_FENCE")
        elif op == 0x49:
            exp_rel = 8 if is_gfx9p else 7  # GFX7-8: 6-DW body (7 total); GFX9+: 7-DW body (8 total)
            assert tag != "amd_gcn2" and (not is_terascale) and (not is_gcn1) and cnt == exp_rel, f"{tag}: RELEASE_MEM(0x49) cnt={cnt} != {exp_rel}"
            seen.add("EOP_FENCE")
        pc += cnt

    assert vs_addr is not None and ps_addr is not None and vs_addr == ps_addr + (0x800 >> 8), \
        f"{tag}: AMD VS ({vs_addr}) must be at PS ({ps_addr}) + 0x800>>8 (separate VS/PS binaries)!"
    req = {"SCISSOR", "VPORT", "CB_MASK", "DB_DEPTH_CONTROL", "DB_Z_BASES", "SPI_PS_INPUT",
           "VGT_SHADER_STAGES_EN", "CB_COLOR0", "VGT_PRIMITIVE_TYPE_TRILIST", "DRAW_INDEX_AUTO", "EOP_FENCE"}
    req |= {"SQ_PGM_PS", "SQ_PGM_VS", "TS_TEX_RSRC", "TS_VBO_RSRC", "TS_SAMPLER"} if is_terascale else {"SPI_PGM_VS_0x48", "SPI_USER_DATA_VS", "SPI_PGM_PS_0x08", "SPI_USER_DATA_PS"}
    assert req.issubset(seen), f"{tag}: missing PM4 packets {req - seen}"

    if tag == "amd_gcn2":
        assert cmds[:5] == [0xC0034300, 0x28C40000, 0xFFFFFFFF, 0, 10], "GFX7: missing cache sync"
        assert ctx_regs.get(0x8C) == 0xAA99AAAA, "GFX7: wrong clip rule"
        for rect in range(4):
            assert ctx_regs.get(0x84 + 2 * rect) == 0 and ctx_regs.get(0x85 + 2 * rect) == 0x40004000
        assert sh_regs.get(0x46) == sh_regs.get(0x07) == 0xFFFF, "GFX7: VS/PS CU masks"

    assert ctx_regs.get(0x0204) == 0x00080000, f"{tag}: PA_CL_CLIP_CNTL(0x0204) != DX_CLIP_SPACE_DEF(0x80000): {ctx_regs.get(0x0204)}"
    if is_gfx12:
        assert ctx_regs.get(0x0207) == 0, f"{tag}: GFX12 PA_SU_SC_MODE_CNTL(0x0207) != 0: {ctx_regs.get(0x0207)}"
        assert sh_regs.get(0x0031) == (1 | (2 << 11)), f"{tag}: GFX12 SPI_SHADER_GS_OUT_CONFIG_PS(0x0031) invalid: {sh_regs.get(0x0031)}"
        assert ctx_regs.get(0x02A6) == (1 << 5), f"{tag}: GFX12 VGT_SHADER_STAGES_EN(0x02A6) != GS_EN(0x20): {ctx_regs.get(0x02A6)}"
    else:
        assert ctx_regs.get(0x0205) == 0, f"{tag}: PA_SU_SC_MODE_CNTL(0x0205) != 0 (cull disabled): {ctx_regs.get(0x0205)}"
        assert ctx_regs.get(0x01B1) == (1 << 1), f"{tag}: SPI_VS_OUT_CONFIG(0x01B1) != VS_EXPORT_COUNT=1 (0x2): {ctx_regs.get(0x01B1)}"
        if tag == "amd_rdna3":
            assert ctx_regs.get(0x02D5) == 0x00002030, f"{tag}: RDNA3 VGT_SHADER_STAGES_EN(0x02D5) != NGG PRIMGEN_EN|GS_EN|ES_REAL(0x2030): {ctx_regs.get(0x02D5)}"
        else:
            assert ctx_regs.get(0x02D5) == 0, f"{tag}: pre-RDNA3 VGT_SHADER_STAGES_EN(0x02D5) != 0: {ctx_regs.get(0x02D5)}"
    if (ctx_regs.get(0x01E0, 0) & (1 << 30)) != 0:
        assert (ctx_regs[0x01E0] & (1 << 31)) != 0, f"{tag}: CB_BLEND0_CONTROL(0x01E0) missing DISABLE_ROP3(1<<31): {ctx_regs[0x01E0]:#x}"

    # Verify texture/sampler/VBO descriptors per evergreend.h (TeraScale) or sid.h / gfx10_format_table.h (GCN/RDNA)
    img = state[0:8]
    smp = state[0x040 // 4: 0x040 // 4 + 4]
    vbr = state[0x080 // 4: 0x080 // 4 + 8]
    if is_terascale:
        assert (img[0] & 7) == 1 and (img[7] >> 30) == 2 and (img[7] & 0x3F) in (0x1A, 0x08, 0x0B, 0x0A), \
            f"{tag}: TeraScale SQ_TEX_RESOURCE invalid: {img}"
        assert (smp[0] & 7) == 1 and ((smp[0] >> 3) & 7) == 1 and ((smp[0] >> 9) & 3) == 1 and (smp[2] >> 31) == 1, \
            f"{tag}: TeraScale SQ_TEX_SAMPLER invalid: {smp}"
        assert (vbr[7] >> 30) == 3 and ((vbr[2] >> 8) & 0x7FF) == 40, f"{tag}: TeraScale SQ_VTX_CONSTANT invalid: {vbr}"
        verify_vbo_non_constant_uv(state, tag)
        return {"packets_decoded": len(seen), "spec": "Linux/Mesa r600 evergreend.h"}
    dfmt = (img[1] >> 20) & (0x1FF if is_rdna else 0x3F)
    valid_fmts = (0x39, 0x16, 0x18, 0x15) if is_rdna else (10, 19, 17, 16) if tag == "amd_gcn2" else (10, 3, 4, 2)
    assert dfmt in valid_fmts, f"{tag}: SQ_IMG_RSRC DW1 DATA_FORMAT/FORMAT invalid: {dfmt:#x} (img[1]={img[1]:#x})"
    if is_gfx12:
        assert (0x0390 in ctx_regs) and (0x031E in ctx_regs) and (0x031F in ctx_regs) and (0x03B0 in ctx_regs), \
            f"{tag}: GFX12 missing CB_COLOR0_BASE_EXT/ATTRIB2/ATTRIB3/INFO"
        assert ctx_regs[0x031E] == (15 | (15 << 14)), f"{tag}: GFX12 CB_COLOR0_ATTRIB2 != (15 | 15<<14): {ctx_regs[0x031E]:#x}"
        assert (ctx_regs[0x03B0] & 0x1F) in (4, 10) and (ctx_regs[0x03B0] & 0x60) == 0 and ((ctx_regs[0x03B0] >> 7) & 1) == 1, \
            f"{tag}: GFX12 CB_COLOR0_INFO(0x03B0) invalid: {ctx_regs[0x03B0]:#x}"
        assert ctx_regs.get(0x0005) == (15 | (15 << 16)), f"{tag}: GFX12 DB_DEPTH_SIZE_XY(0x0005) invalid: {ctx_regs.get(0x0005)}"
    elif is_gfx9p:
        assert (0x0390 in ctx_regs) and (0x03B0 in ctx_regs) and (0x03B8 in ctx_regs), \
            f"{tag}: GFX9+ missing CB_COLOR0_BASE_EXT/ATTRIB2/ATTRIB3"
        assert ctx_regs[0x03B0] == (15 | (15 << 14)), f"{tag}: GFX9+ CB_COLOR0_ATTRIB2 != (15 | 15<<14): {ctx_regs[0x03B0]:#x}"
        assert ((ctx_regs[0x031C] >> 7) & 1) == 1, f"{tag}: GFX9+ CB_COLOR0_INFO missing LINEAR_GENERAL(1<<7)"
        assert (0x0007 in ctx_regs) and (0x001A in ctx_regs) and (0x001C in ctx_regs), \
            f"{tag}: GFX9+ missing DB_DEPTH_SIZE_XY(0x0007) or DB_Z_READ/WRITE_BASE_HI(0x001A/0x001C)"
        assert ctx_regs[0x0007] == (15 | (15 << 16)), f"{tag}: GFX9+ DB_DEPTH_SIZE_XY != (15 | 15<<16): {ctx_regs[0x0007]:#x}"
    else:
        assert 0x03B0 not in ctx_regs and 0x0007 not in ctx_regs, f"{tag}: pre-Vega AMD emitted GFX9+ 0x03B0/0x0007"
    assert (img[3] >> 28) == 9, f"{tag}: SQ_IMG_RSRC DW3 TYPE != SQ_RSRC_IMG_2D(9): {img[3]:#x}"
    assert (img[3] & 0xFFF) == 0xF2E, f"{tag}: SQ_IMG_RSRC DW3 DST_SEL_XYZW != BGRA(0xF2E): {img[3]:#x}"
    if is_rdna:
        w_rdna = (((img[2] & 0xFFF) << 2) | ((img[1] >> 30) & 3)) + 1
        assert w_rdna == 4 and ((img[2] >> 31) & 1) == 1, \
            f"{tag}: RDNA SQ_IMG_RSRC WIDTH != 4 or RESOURCE_LEVEL != 1: DW1={img[1]:#x} DW2={img[2]:#x}"
        assert (img[4] & 0x3FFF) == 3 and ((img[4] >> 16) & 0x1FFF) == 0, \
            f"{tag}: RDNA SQ_IMG_RSRC DW4 must have PITCH[13:0]=3 and BASE_ARRAY[28:16]=0: {img[4]:#x}"
    else:
        assert (img[2] & 0x3FFF) == 3, f"{tag}: GCN SQ_IMG_RSRC DW2 WIDTH != 4: {img[2]:#x}"
        assert (img[4] & 0x1FFF) == 0 and ((img[4] >> 13) & 0x3FFF) == 3, \
            f"{tag}: GCN SQ_IMG_RSRC DW4 must have DEPTH[12:0]=0 and PITCH[26:13]=(4-1)=3: {img[4]:#x}"
    assert smp[3] == 0, f"{tag}: SQ_IMG_SAMP DW3 polluted: {smp[3]:#x}"
    assert (smp[0] & 7) == 1 and ((smp[0] >> 3) & 7) == 1, f"{tag}: SQ_IMG_SAMP CLAMP_X/Y != MIRROR(1): {smp[0]:#x}"
    assert ((smp[2] >> 20) & 3) == 1 and ((smp[2] >> 22) & 3) == 1, f"{tag}: SQ_IMG_SAMP filter != BILINEAR(1)"
    vbr = state[0x080 // 4: 0x080 // 4 + 4]
    assert (vbr[3] & 0xFFF) == 0xFAC and ((vbr[3] >> 12) & 0x7F) != 0, f"{tag}: SQ_BUF_RSRC DW3 missing XYZW swizzle or FLOAT format: {vbr[3]:#x}"

    verify_vbo_non_constant_uv(state, tag)
    amd_spec = "Linux amdgpu gc_12_0_0" if is_gfx12 else ("Linux amdgpu gc_11_0_0" if tag == "amd_rdna3" else ("Linux amdgpu gc_10_x" if is_rdna else "Linux amdgpu sid.h + gfx_8_0_d.h"))
    return {"packets_decoded": len(seen), "spec": amd_spec}


def decode_nvidia(cmds: list[int], state: list[int], tag: str) -> dict:
    is_tesla = (tag == "nv_tesla")
    pc = 0
    seen = set()
    while pc < len(cmds):
        hdr = cmds[pc]
        if is_tesla:
            cnt = (hdr >> 18) & 0x7FF
            sub = (hdr >> 13) & 7
            mth = hdr & 0x1FFC
        else:
            cnt = (hdr >> 16) & 0x1FFF
            sub = (hdr >> 13) & 7
            mth = (hdr & 0x1FFF) * 4
        assert sub == 0 and 1 <= cnt <= 16
        data = cmds[pc + 1: pc + 1 + cnt]
        assert len(data) == cnt
        if mth == 0x0000: seen.add("SET_OBJECT")
        elif mth == 0x0200 and is_tesla:
            assert cnt == 4 and data[2] in (0xCF, 0xE8) and data[3] == 0, f"{tag}: NV50 RT_ADDRESS invalid: {data}"
            seen.add("SET_COLOR_TARGET")
        elif mth == 0x1240 and is_tesla:
            assert cnt == 2 and (data[0] & (1 << 31)) != 0 and data[1] > 0, f"{tag}: NV50 RT_HORIZ/VERT invalid: {data}"
            seen.add("NV50_RT_SIZE")
        elif mth == 0x0800 and not is_tesla:
            assert data[4] in (0xCF, 0xE8), f"{tag}: SET_COLOR_TARGET_FORMAT invalid: {data[4]:#x}"
            assert data[5] == (1 << 12), f"{tag}: SET_COLOR_TARGET_MEMORY polluted (must be LAYOUT_PITCH 0x1000): {data[5]:#x}"
            seen.add("SET_COLOR_TARGET")
        elif mth == 0x121C: assert (data[0] & 0xF) == 1; seen.add("SET_RT_CONTROL")
        elif mth == 0x1A00:
            assert cnt == 1 and data[0] == 0x1111, f"{tag}: SET_CT_WRITE(0) != RGBA(0x1111): {data}"
            seen.add("SET_CT_WRITE")
        elif mth == 0x0A00: seen.add("SET_VIEWPORT_SCALE")
        elif mth == 0x0C00:
            assert cnt == 2 and (data[0] >> 16) > 0 and (data[1] >> 16) > 0, f"{tag}: SET_VIEWPORT_CLIP_H/V zeroed: {data}"
            seen.add("SET_VP_CLIP_HV")
        elif mth == 0x0DF8:
            assert cnt == 2 and data[0] == 0 and data[1] == 0, f"{tag}: SET_WINDOW_OFFSET_X/Y non-zero: {data}"
            seen.add("SET_WIN_OFF")
        elif mth == 0x0C08 and not is_tesla:
            assert cnt == 2 and data[0] == 0 and data[1] == 0x3F800000, f"{tag}: SET_VIEWPORT_CLIP_MIN/MAX_Z != [0.0f, 1.0f]: {data}"
            seen.add("SET_Z_RANGE")
        elif mth == 0x037C and not is_tesla:
            assert cnt == 1 and data[0] == 1, f"{tag}: SET_RASTER_ENABLE != 1: {data}"
            seen.add("SET_RASTER_EN")
        elif mth == 0x1918:
            assert cnt == 1 and data[0] == 0, f"{tag}: CULL_FACE_ENABLE != 0: {data}"
            seen.add("SET_CULL_OFF")
        elif mth == 0x193C and not is_tesla:
            assert cnt == 1 and data[0] == 1, f"{tag}: SET_VIEWPORT_CLIP_CONTROL != MIN_Z_ZERO_MAX_Z_ONE_TRUE(1): {data}"
            seen.add("SET_Z_CLIP_CTRL")
        elif mth == 0x0FF4:
            assert cnt == 2 and (data[0] >> 16) > 0 and (data[1] >> 16) > 0
            seen.add("SET_SURFACE_CLIP")
        elif mth == 0x1AC0 and is_tesla:
            assert cnt == 3 and all((w & 0x7E000000) == 0x7E000000 for w in data), f"{tag}: NV50 VERTEX_ARRAY_ATTRIB missing FLOAT: {data}"
            seen.add("SET_VERTEX_ATTR_A")
        elif mth == 0x1160 and not is_tesla:
            assert cnt == 3 and all(((w >> 27) & 7) == 7 for w in data), f"{tag}: SET_VERTEX_ATTRIBUTE_A missing NUM_FLOAT(7): {data}"
            seen.add("SET_VERTEX_ATTR_A")
        elif mth == 0x12CC: seen.add("SET_DEPTH_TEST")
        elif mth == 0x12E4: seen.add("SET_DEPTH_WRITE_ALPHA_TEST")
        elif mth == 0x130C: seen.add("SET_DEPTH_ALPHA_FUNC")
        elif mth == 0x1340:
            assert cnt == 5 and data[0] == 0x8006 and data[3] == 0x8006, f"{tag}: SET_BLEND_OP != OGL_FUNC_ADD(0x8006): {data}"
            seen.add("SET_BLEND_COEFFS")
        elif mth == 0x1360:
            assert cnt == 1 and data[0] in (0, 1), f"{tag}: SET_BLEND(0) must be strictly 0 or 1, got {data[0]:#x}"
            seen.add("SET_BLEND_EN")
        elif mth == 0x133C or mth == 0x1140 or mth == 0x161C:
            raise AssertionError(f"{tag}: Legacy/invalid cl9097 method {mth:#x} emitted!")
        elif mth == 0x1538:
            assert cnt == 1 and data[0] in (0, 1), f"{tag}: SET_ZT_SELECT(0x1538) TARGET_COUNT[0:0] invalid: {data[0]:#x}"
            seen.add("SET_ZT_SELECT")
        elif mth == 0x155C: seen.add("SET_TSC_POOL")
        elif mth == 0x1574: seen.add("SET_TIC_POOL")
        elif mth == 0x140C and is_tesla:
            assert cnt == 1 and data[0] == 0x800, f"{tag}: NV50 VP_START_ID != 0x800: {data}"
            seen.add("SET_VS")
        elif mth == 0x1414 and is_tesla:
            assert cnt == 1 and data[0] == 0, f"{tag}: NV50 FP_START_ID != 0: {data}"
            seen.add("SET_PS")
        elif mth == 0x0900 and is_tesla:
            assert cnt == 3 and (data[0] & (1 << 29)) != 0 and (data[0] & 0xFFF) == 40, f"{tag}: NV50 VERTEX_ARRAY_FETCH invalid: {data}"
            seen.add("SET_VERTEX_STREAM_40B")
        elif mth == 0x1080 and is_tesla:
            assert cnt == 2
            lim = (data[0] << 32) | data[1]
            assert lim != 0 and (lim & 0xFFF) == (0x200 + 3 * 40 - 1), f"{tag}: NV50 VERTEX_ARRAY_LIMIT invalid: {lim:#x}"
            seen.add("SET_VERTEX_STREAM_LIMIT")
        elif mth == 0x15E0 and is_tesla:
            seen.add("NV9097_END")
        elif mth == 0x1608:
            assert any(g in tag for g in ("fermi", "kepler", "maxwell", "pascal")), \
                f"{tag}: removed SET_PROGRAM_REGION_A(0x1608) emitted on Volta+ (must use 0x2054/0x2154)!"
        elif mth == 0x1614: seen.add("NV9097_END")
        elif mth == 0x2040:
            if not any(g in tag for g in ("fermi", "kepler", "maxwell", "pascal")):
                assert cnt == 1 and (data[0] & 1) and ((data[0] >> 4) & 0xF) == 1, f"{tag}: Volta+ SET_PIPELINE_SHADER(VS) invalid: {data}"
            else:
                assert (data[0] & 1) and ((data[0] >> 4) & 0xF) == 1 and data[1] == 0x800, \
                    f"{tag}: SET_PIPELINE_SHADER(VS) must have offset 0x800 (distinct from PS @ 0), got {data[1]:#x}"
                seen.add("SET_VS")
        elif mth == 0x2054:
            assert cnt == 2 and (data[1] & 0xFFF) == 0x800, f"{tag}: SET_PIPELINE_PROGRAM_ADDRESS(VS) must be at +0x800: {data}"
            seen.add("SET_VS")
        elif mth == 0x2140:
            if not any(g in tag for g in ("fermi", "kepler", "maxwell", "pascal")):
                assert cnt == 1 and (data[0] & 1) and ((data[0] >> 4) & 0xF) == 5, f"{tag}: Volta+ SET_PIPELINE_SHADER(PS) invalid: {data}"
            else:
                assert (data[0] & 1) and ((data[0] >> 4) & 0xF) == 5 and data[1] == 0, \
                    f"{tag}: SET_PIPELINE_SHADER(PS) must have offset 0, got {data[1]:#x}"
                seen.add("SET_PS")
        elif mth == 0x2154:
            assert cnt == 2 and (data[1] & 0xFFF) == 0, f"{tag}: SET_PIPELINE_PROGRAM_ADDRESS(PS) must be at +0: {data}"
            seen.add("SET_PS")
        elif mth == 0x1C00:
            assert (data[0] & (1 << 12)) != 0 and (data[0] & 0xFFF) == 40, f"NV stride != 40: {data[0]:#x}"
            seen.add("SET_VERTEX_STREAM_40B")
        elif mth == 0x1F00:
            assert cnt == 2, f"{tag}: SET_VERTEX_STREAM_LIMIT_A_A/B(0) must be 2 DW: {data}"
            lim = (data[0] << 32) | data[1]
            assert lim != 0 and (lim & 0xFFF) == (0x200 + 3 * 40 - 1), \
                f"{tag}: SET_VERTEX_STREAM_LIMIT(0) must end at VBO+119 (0x277), got {lim:#x}"
            seen.add("SET_VERTEX_STREAM_LIMIT")
        elif mth == 0x0D74: assert data[1] == 3; seen.add("DRAW_VERTEX_ARRAY")
        elif mth == 0x1B00:
            assert cnt == 4 and data[3] == 0x1000F010, \
                f"{tag}: SET_REPORT_SEMAPHORE_D != 0x1000F010 (RELEASE|AFTER_WRITES|ALL|ONE_WORD): {data[3]:#x}"
            seen.add("SEMAPHORE")
        pc += 1 + cnt

    req = {"SET_OBJECT", "SET_COLOR_TARGET", "SET_RT_CONTROL", "SET_CT_WRITE", "SET_VIEWPORT_SCALE",
           "SET_VP_CLIP_HV", "SET_WIN_OFF", "SET_CULL_OFF",
           "SET_SURFACE_CLIP", "SET_VERTEX_ATTR_A", "SET_DEPTH_TEST", "SET_DEPTH_WRITE_ALPHA_TEST",
           "SET_DEPTH_ALPHA_FUNC", "SET_BLEND_COEFFS", "SET_BLEND_EN", "SET_ZT_SELECT",
           "SET_TIC_POOL", "SET_TSC_POOL", "SET_VS", "SET_PS", "SET_VERTEX_STREAM_40B",
           "SET_VERTEX_STREAM_LIMIT", "DRAW_VERTEX_ARRAY", "NV9097_END", "SEMAPHORE"}
    if is_tesla:
        req |= {"NV50_RT_SIZE"}
    else:
        req |= {"SET_Z_RANGE", "SET_Z_CLIP_CTRL", "SET_RASTER_EN"}
    assert req.issubset(seen), f"{tag}: missing NV methods {req - seen}"

    # Verify TIC (+0x000) & TSC (+0x040) against NVIDIA open-gpu-doc cl9097tex.h (Tesla..Kepler TIC v1) & clb097tex.h (Maxwell+ TIC v2)
    tic = state[0:8]
    tsc = state[0x040 // 4: 0x040 // 4 + 4]
    if any(g in tag for g in ("tesla", "fermi", "kepler")):
        assert (tic[0] & 0x3F) in (0x08, 0x12, 0x14, 0x15), f"{tag}: TIC v1 DW0 COMPONENT_SIZES invalid: {tic[0]:#x}"
        assert (tic[0] & 0x3FFC0) == ((2 << 6) | (2 << 9) | (2 << 12) | (2 << 15)), f"{tag}: TIC v1 DW0 NUM_UNORM invalid: {tic[0]:#x}"
        assert ((tic[2] >> 14) & 0xF) == 1, f"{tag}: TIC v1 DW2 TEXTURE_TYPE != TWO_D(1): {tic[2]:#x}"
        assert (tic[2] & (1 << 18)) != 0 and (tic[2] & (1 << 31)) != 0, f"{tag}: TIC v1 DW2 missing PITCH(18)/NORM(31): {tic[2]:#x}"
        assert (tic[4] & 0x3FFFFFFF) == 3 and (tic[4] & (1 << 31)) == 0, f"{tag}: TIC v1 DW4 WIDTH/V2 invalid: {tic[4]:#x}"
    else:
        assert (tic[0] & 0x7F) in (0x08, 0x12, 0x14, 0x15), f"{tag}: TIC v2 DW0 COMPONENTS invalid: {tic[0]:#x}"
        assert (tic[0] & 0x7FF80) == ((2 << 7) | (2 << 10) | (2 << 13) | (2 << 16)), f"{tag}: TIC v2 DW0 NUM_UNORM invalid: {tic[0]:#x}"
        assert ((tic[2] >> 21) & 7) == 2, f"{tag}: TIC v2 DW2 HEADER_VERSION != SELECT_PITCH(2): {tic[2]:#x}"
        assert (tic[3] & 0xFFFF) == 1, f"{tag}: TIC v2 DW3 PITCH_BITS20TO5 != 32>>5(1): {tic[3]:#x}"
        assert (tic[4] & 0xFFFF) == 3 and ((tic[4] >> 23) & 0xF) == 1, f"{tag}: TIC v2 DW4 WIDTH=3 / TWO_D(1) invalid: {tic[4]:#x}"
        assert (tic[5] & 0xFFFF) == 3 and (tic[5] & (1 << 31)) != 0, f"{tag}: TIC v2 DW5 HEIGHT=3 / NORM(31) invalid: {tic[5]:#x}"
    assert tic[6] == 0, f"{tag}: TIC DW6 polluted: {tic[6]:#x}"
    assert tsc[2] == 0, f"{tag}: TSC DW2 polluted: {tsc[2]:#x}"
    assert (tsc[0] & 7) == 1 and ((tsc[0] >> 3) & 7) == 1, f"{tag}: TSC ADDRESS_U/V != MIRROR(1): {tsc[0]:#x}"
    assert (tsc[1] & 3) == 2 and ((tsc[1] >> 4) & 3) == 2 and ((tsc[1] >> 6) & 3) == 1, f"{tag}: TSC filter != LINEAR(2) or MIP_FILTER != MIP_NONE(1)"

    verify_vbo_non_constant_uv(state, tag)
    nv_spec = "nouveau nv50_3d.xml.h" if is_tesla else "NVIDIA open-gpu-kernel-modules cl9097/clC997"
    return {"packets_decoded": len(seen), "spec": nv_spec}


_NEG_COUNT = 0


def expect_fail(fn, label: str) -> None:
    global _NEG_COUNT
    try:
        fn()
    except AssertionError:
        _NEG_COUNT += 1
        return
    raise RuntimeError(f"NEGATIVE SPEC TEST FAILED TO REJECT: {label}")


def decode_2d_intel(copy_cmds: list[int], fill_cmds: list[int], gen: str) -> None:
    is_gen8p = gen in ("gen8", "gen9", "gen95", "gen11", "xelp", "xehpg", "xe2", "xe3")
    is_xe = gen in ("xelp", "xehpg", "xe2", "xe3")
    is_fast18 = gen in ("xehpg", "xe2", "xe3")
    # COPY: XY_SRC_COPY_BLT (0x53 Gen4.5..11) or XY_FAST_COPY_BLT (0x42 Xe-LP..Xe3), dst_pitch & src_pitch == 64
    exp_copy_op = 0x42 if is_xe else 0x53
    assert len(copy_cmds) >= (10 if is_gen8p else 8) and ((copy_cmds[0] >> 22) & 0x7F) == exp_copy_op, f"Intel2D({gen}) copy op"
    assert (copy_cmds[1] & 0xFFFF) == 64, f"Intel2D({gen}) copy dst_pitch != 64: {copy_cmds[1]:#x}"
    src_pitch_idx = 7 if is_gen8p else 6
    assert (copy_cmds[src_pitch_idx] & 0xFFFF) == 64, f"Intel2D({gen}) copy src_pitch != 64: {copy_cmds[src_pitch_idx]:#x}"
    # FILL16: color 0xF800 packed to 0xF800F800 (DW4 Gen4.5-7.5, DW5 Gen8-XeLP, DW7..10 XeHPG+)
    if is_fast18:
        assert ((fill_cmds[0] >> 22) & 0x7F) == 0x44, f"Intel2D({gen}) expected XY_FAST_COLOR_BLT(0x44)"
        assert (fill_cmds[1] & 0x3FFFF) == 3, f"Intel2D({gen}) XY_FAST_COLOR_BLT pitch-1 != 3: {fill_cmds[1]:#x}"
        assert all(fill_cmds[k] == 0xF800F800 for k in (7, 8, 9, 10)), f"Intel2D({gen}) DW7..10 color != 0xF800F800: {fill_cmds[7:11]}"
    else:
        assert ((fill_cmds[0] >> 22) & 0x7F) == 0x50, f"Intel2D({gen}) expected XY_COLOR_BLT(0x50)"
        assert (fill_cmds[1] & 0xFFFF) == 4, f"Intel2D({gen}) XY_COLOR_BLT pitch != 4: {fill_cmds[1]:#x}"
        col_idx = 6 if is_gen8p else 5
        assert fill_cmds[col_idx] == 0xF800F800, f"Intel2D({gen}) RGB565 fill != 0xF800F800: {fill_cmds[col_idx]:#x}"


def decode_2d_amd(copy_cmds: list[int], fill_cmds: list[int], tag: str) -> None:
    if tag == "amd_gcn2":
        check_gfx7_fence(copy_cmds)
        check_gfx7_fence(fill_cmds)
    is_cp_dma = tag in ("amd_terascale1", "amd_terascale2", "amd_terascale3", "amd_gcn1")
    is_21bit = tag in ("amd_gcn2", "amd_gcn3", "amd_polaris")
    # COPY 1024x512x4 = 2,097,152 B (0x200000): CP_DMA & GFX7/8 MUST split (<= 0x1FFFFC, DIS_WC bit 21 == 0)!
    total = 0
    pkts = 0
    pc = 0
    while pc < len(copy_cmds):
        hdr = copy_cmds[pc]
        assert (hdr >> 30) == 3
        op = (hdr >> 8) & 0xFF
        cnt = ((hdr >> 16) & 0x3FFF) + 2
        if is_cp_dma and op == 0x41:
            dw5 = copy_cmds[pc + 5]
            assert (dw5 & (1 << 21)) == 0, f"AMD2D({tag}) CP_DMA DIS_WC bit 21 set!"
            bc = dw5 & 0x1FFFFF
            assert 0 < bc <= 0x1FFFFC
            total += bc; pkts += 1
        elif (not is_cp_dma) and op == 0x50:
            dw6 = copy_cmds[pc + 6]
            if is_21bit:
                assert (dw6 & (1 << 21)) == 0, f"AMD2D({tag}) DMA_DATA DIS_WC bit 21 set: {dw6:#x}"
                bc = dw6 & 0x1FFFFF
                assert 0 < bc <= 0x1FFFFC
            else:
                assert (dw6 & (1 << 26)) == 0, f"AMD2D({tag}) DMA_DATA bit 26 set: {dw6:#x}"
                bc = dw6 & 0x3FFFFFF
                assert 0 < bc <= 0x3FFFFFC
            total += bc; pkts += 1
        pc += cnt
    assert total == 2097152, f"AMD2D({tag}) copy total {total} != 2097152"
    assert (pkts >= 2) if (is_cp_dma or is_21bit) else (pkts == 1), f"AMD2D({tag}) split count {pkts}"
    # FILL16 (2x1x2, color=0xF800): MUST pack 0xF800F800 into SRC_DATA DWORD!
    src_dw = fill_cmds[1] if is_cp_dma else fill_cmds[2]
    assert src_dw == 0xF800F800, f"AMD2D({tag}) 16-bit fill_dw != 0xF800F800: {src_dw:#x}"


def decode_2d_nvidia(copy_cmds: list[int], fill_cmds: list[int] | None, tag: str) -> None:
    is_tesla = (tag == "nv_tesla")
    if is_tesla:
        assert fill_cmds is not None, "NV Tesla FILL16 must emit NV502D (0x502D) solid rect stream"
        assert (copy_cmds[0] >> 29) == 0 and (copy_cmds[0] & 0x1FFC) == 0x0000 and copy_cmds[1] == 0x5039, \
            f"NV2D(tesla) expected NV5039 (0x5039) SET_OBJECT, got {copy_cmds[0]:#x} {copy_cmds[1]:#x}"
        # Walk NV5039 methods (cl5039.h): require DMA objects 0xFEED0000/1 & LINE_LENGTH/COUNT (0x030C)
        seen_mth = set()
        pc = 0
        while pc < len(copy_cmds):
            h = copy_cmds[pc]
            assert (h >> 29) == 0
            cnt = (h >> 18) & 0x7FF
            mth = h & 0x1FFC
            seen_mth.add(mth)
            pc += 1 + cnt
        assert {0x0000, 0x0060, 0x0180, 0x0200, 0x021C, 0x0238, 0x030C, 0x0010}.issubset(seen_mth), \
            f"NV2D(tesla) missing NV5039 methods: {seen_mth}"
        # Walk NV502D (0x502D, cl502d.h) solid rect fill methods & exact values
        assert (fill_cmds[0] >> 29) == 0 and (fill_cmds[0] & 0x1FFC) == 0x0000 and fill_cmds[1] == 0x502D, \
            f"NV2D(tesla) expected NV502D (0x502D) SET_OBJECT, got {fill_cmds[0]:#x} {fill_cmds[1]:#x}"
        f_vals = {}
        pc = 0
        while pc < len(fill_cmds):
            h = fill_cmds[pc]
            assert (h >> 29) == 0 and ((h >> 13) & 7) == 4, f"NV2D(tesla fill) bad NV506F hdr {h:#x}"
            cnt = (h >> 18) & 0x7FF
            mth = h & 0x1FFC
            assert cnt > 0 and pc + 1 + cnt <= len(fill_cmds)
            for j in range(cnt):
                f_vals[mth + 4 * j] = fill_cmds[pc + 1 + j]
            pc += 1 + cnt
        assert f_vals.get(0x0000) == 0x502D, f"NV502D bad class {f_vals.get(0x0000)}"
        assert f_vals.get(0x0060) == 0xFEED0000 and f_vals.get(0x0180) == 0xFEED0001 and f_vals.get(0x0184) == 0xFEED0000
        assert f_vals.get(0x0200) == 0xE8 and f_vals.get(0x0204) == 1, f"NV502D bad dst fmt/layout {f_vals.get(0x0200)}/{f_vals.get(0x0204)}"
        assert f_vals.get(0x0290) == 0 and f_vals.get(0x029C) == 0 and f_vals.get(0x02AC) == 3, "NV502D bad clip/ck/op"
        assert f_vals.get(0x0580) == 4 and f_vals.get(0x0584) == 0xE8 and f_vals.get(0x0588) == 0xF800, "NV502D bad solid prim state"
        assert f_vals.get(0x0600) == 0 and f_vals.get(0x0604) == 0 and f_vals.get(0x0608) == 2 and f_vals.get(0x060C) == 1
        assert f_vals.get(0x001C) == 2, "NV502D missing NV506F semaphore release"
    else:
        assert fill_cmds is not None
        for is_f, seq in ((False, copy_cmds), (True, fill_cmds)):
            seen_mth = set()
            launch = 0
            remap_a = 0
            pc = 0
            while pc < len(seq):
                h = seq[pc]
                assert (h >> 29) == 1 and ((h >> 13) & 7) == 4, f"NV2D({tag}) bad NV906F hdr {h:#x}"
                cnt = (h >> 16) & 0x1FFF
                mth = (h & 0x1FFF) * 4
                seen_mth.add(mth)
                if mth == 0x300: launch = seq[pc + 1]
                if mth == 0x700: remap_a = seq[pc + 1]
                pc += 1 + cnt
            assert 0x300 in seen_mth and (launch & 2) != 0, f"NV2D({tag}) missing LAUNCH_DMA(0x300)"
            if is_f:
                assert (launch & (1 << 10)) != 0 and remap_a == 0xF800, f"NV2D({tag}) FILL16 REMAP mismatch: {launch:#x} {remap_a:#x}"
            else:
                assert (launch & (1 << 10)) == 0, f"NV2D({tag}) COPY unexpectedly set REMAP_ENABLE"


def run_spec_verification(dump_exe: str) -> dict:
    global _NEG_COUNT
    _NEG_COUNT = 0
    raw = subprocess.check_output([dump_exe, "--dump-cmdstreams"], text=True, timeout=15)
    streams = {}
    states = {}
    copy2d = {}
    fill2d = {}
    for line in raw.strip().splitlines():
        parts = line.split()
        if parts[0] == "CMDSTREAM":
            streams[parts[1]] = [int(x, 16) for x in parts[3:]]
        elif parts[0] == "STATEPAGE":
            states[parts[1]] = [int(x, 16) for x in parts[3:]]
        elif parts[0] == "CMD2D_COPY":
            copy2d[parts[1]] = [int(x, 16) for x in parts[3:]]
        elif parts[0] == "CMD2D_FILL16":
            fill2d[parts[1]] = [int(x, 16) for x in parts[3:]]

    intel_gens = ("gen45", "gen5", "gen6", "gen7", "gen75", "gen8", "gen9", "gen95", "gen11", "xelp", "xehpg", "xe2", "xe3")
    amd_tags   = ("amd_terascale1", "amd_terascale2", "amd_terascale3", "amd_gcn1", "amd_gcn2", "amd_gcn3",
                  "amd_polaris", "amd_vega", "amd_rdna1", "amd_rdna2", "amd_rdna3", "amd_rdna4")
    nv_tags    = ("nv_tesla", "nv_fermi", "nv_kepler", "nv_maxwell", "nv_pascal",
                  "nv_volta", "nv_turing", "nv_ampere", "nv_ada", "nv_blackwell")

    res = {}
    for g in intel_gens:
        tag = f"intel_{g}"
        res[tag] = decode_intel(streams[tag], states[tag], g)
        decode_2d_intel(copy2d[tag], fill2d[tag], g)
    for tag in amd_tags:
        res[tag] = decode_amd(streams[tag], states[tag], tag)
        decode_2d_amd(copy2d[tag], fill2d[tag], tag)
    for tag in nv_tags:
        res[tag] = decode_nvidia(streams[tag], states[tag], tag)
        decode_2d_nvidia(copy2d[tag], fill2d.get(tag), tag)
    assert len(res) == 35, f"Expected all 35 GPU architectures decoded, got {len(res)}"
    res["architectures_decoded"] = len(res)
    res["architectures_2d_decoded"] = 35

    for value, label in ((0x28C40000, "cache sync"), (0xAA99AAAA, "clip rule"),
                         (0x10000242, "primitive index")):
        bad = list(streams["amd_gcn2"])
        bad[bad.index(value)] ^= 1
        expect_fail(lambda: decode_amd(bad, states["amd_gcn2"], "amd_gcn2"), "GFX7 " + label)

    # Deliberate negative corruption tests (9 spec violations that MUST be rejected!)
    st_bad = list(states["intel_gen75"]); st_bad[0x1C0 // 4 + 2] = 0
    expect_fail(lambda: decode_intel(streams["intel_gen75"], st_bad, "gen75"), "Intel Gen7.5 zeroed DEPTH_STENCIL_STATE DW2")

    st_bad = list(states["intel_gen75"]); st_bad[0x100 // 4 + 2] = (1 << 1)
    expect_fail(lambda: decode_intel(streams["intel_gen75"], st_bad, "gen75"), "Intel Gen7.5 Gen8-style BLEND_STATE header shift in DW2")

    for gen in ("gen9", "gen95"):
        st_bad = list(states["intel_" + gen])
        st_bad[0x1A0 // 4 + 1] = 0
        expect_fail(lambda: decode_intel(streams["intel_" + gen], st_bad, gen), f"Intel {gen} collapsed depth range")
    st_bad = list(states["intel_gen9"]); st_bad[0x140 // 4 + 13] = 15
    expect_fail(lambda: decode_intel(streams["intel_gen9"], st_bad, "gen9"), "Intel Gen9 raw integer 15 in float32 SF_CLIP_VIEWPORT X Max ViewPort")

    st_bad = list(states["intel_gen9"]); st_bad[0x140 // 4 + 13] = 0
    expect_fail(lambda: decode_intel(streams["intel_gen9"], st_bad, "gen9"), "Intel Gen9 zeroed SF_CLIP_VIEWPORT X Max ViewPort (clips all pixels)")

    st_bad = list(states["intel_gen9"]); st_bad[0x0C0 // 4 + 2] = 0x1234
    expect_fail(lambda: decode_intel(streams["intel_gen9"], st_bad, "gen9"), "Intel SAMPLER DW2 polluted")

    st_bad = list(states["intel_gen9"]); st_bad[0x0C0 // 4 + 3] = (3 << 6) | (3 << 3) | 2
    expect_fail(lambda: decode_intel(streams["intel_gen9"], st_bad, "gen9"), "Intel SAMPLER CUBE wrap")

    st_bad = list(states["intel_gen9"])
    for i in range(3): st_bad[0x200 // 4 + i * 10 + 8] = 0; st_bad[0x200 // 4 + i * 10 + 9] = 0
    expect_fail(lambda: decode_intel(streams["intel_gen9"], st_bad, "gen9"), "Constant zero UV in VBO")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x02D5: cmd_bad[idx + 1] = 0; break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "AMD RDNA3 VGT_SHADER_STAGES_EN=0 (NGG PRIMGEN_EN disabled)")

    for tag in amd_tags:
        cmd_bad = list(streams[tag])
        pos = cmd_bad.index(0xC0012D00)
        cmd_bad[pos + 2] = 1
        expect_fail(lambda: decode_amd(cmd_bad, states[tag], tag), f"{tag}: missing inline indices")

    cmd_bad = list(streams["amd_gcn2"])
    pos = next(i for i in range(len(cmd_bad)-5) if cmd_bad[i:i+2] == [0xc0047600, 0x48])
    cmd_bad[pos+4] = (cmd_bad[pos+4] & ~63) | 1
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_gcn2"], "amd_gcn2"), "GFX7 VS register underallocation")

    cmd_bad = list(streams["amd_gcn2"])
    cmd_bad[-8] = cmd_bad[-2]
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_gcn2"], "amd_gcn2"), "GFX7 premature fence completion")

    cmd_bad = list(streams["amd_polaris"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x00080000: cmd_bad[idx] = 0x00800000; break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_polaris"], "amd_polaris"), "AMD Polaris PA_CL_CLIP_CNTL bit 23 instead of DX_CLIP_SPACE_DEF bit 19")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x01E0: cmd_bad[idx + 1] &= ~(1 << 31); break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "AMD RDNA3 CB_BLEND0_CONTROL missing DISABLE_ROP3(1<<31)")

    cmd_bad = list(streams["amd_polaris"])
    for idx, x in enumerate(cmd_bad):
        if ((x >> 8) & 0xFF) == 0x49: cmd_bad[idx] = (3 << 30) | (6 << 16) | (0x49 << 8); cmd_bad.append(0); break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_polaris"], "amd_polaris"), "AMD Polaris(GFX8) wrong 7-DW RELEASE_MEM (must be 6-DW body)")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if ((x >> 8) & 0xFF) == 0x49: cmd_bad[idx] = (3 << 30) | (5 << 16) | (0x49 << 8); cmd_bad.pop(); break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "AMD RDNA3(GFX11) wrong 6-DW RELEASE_MEM (must be 7-DW body)")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x0088: cmd_bad[idx] = 0x0048; break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "RDNA3 legacy VS 0x0048 (must use NGG 0x0088)")

    st_bad = list(states["amd_rdna3"]); st_bad[1] ^= (1 << 30)
    expect_fail(lambda: decode_amd(streams["amd_rdna3"], st_bad, "amd_rdna3"), "RDNA3 SQ_IMG_RSRC DW1 WIDTH_LO corrupted")

    st_bad = list(states["amd_rdna3"]); st_bad[4] = (3 << 13)
    expect_fail(lambda: decode_amd(streams["amd_rdna3"], st_bad, "amd_rdna3"), "RDNA3 SQ_IMG_RSRC DW4 using legacy GCN <<13 pitch shift")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x03B0: cmd_bad[idx + 1] = 0; break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "RDNA3 zeroed CB_COLOR0_ATTRIB2 (0x03B0)")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x0007: cmd_bad[idx + 1] = 0; break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "RDNA3 zeroed DB_DEPTH_SIZE_XY (0x0007)")

    cmd_bad = list(streams["amd_polaris"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x0318: cmd_bad[idx + 4] = 0x0000001F; break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_polaris"], "amd_bad_cb_view"), "AMD CB_COLOR0_VIEW polluted with SW flags")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x11230000: cmd_bad[idx] = 0x11110000; break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel VE Component2/3 STORE_SRC on R32G32_FLOAT")

    cmd_bad = list(streams["intel_xehpg"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7805: cmd_bad[idx] = (x & ~0xFF) | (8 - 2); break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_xehpg"], "xehpg"), "Intel Xe-HPG wrong 3DSTATE_DEPTH_BUFFER len=8 (must be 10)")

    cmd_bad = list(streams["intel_xehpg"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7805: cmd_bad[idx + 1] = (cmd_bad[idx + 1] & ~(7 << 24)) | (5 << 18); break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_xehpg"], "xehpg"), "Intel Xe-HPG legacy Gen9 SurfaceFormat<<18 in 3DSTATE_DEPTH_BUFFER")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x6101: cmd_bad[idx] = (x & ~0xFF) | (16 - 2); break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel Gen9 wrong STATE_BASE_ADDRESS len=16 (must be 19 per gen90.xml)")

    cmd_bad = list(streams["intel_xehpg"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x6101: cmd_bad[idx + 4] &= ~(0x7F << 4); break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_xehpg"], "xehpg"), "Intel Xe-HPG zeroed STATE_BASE_ADDRESS DW4 SurfaceStateMOCS")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7A00: cmd_bad[idx + 1] &= ~(1 << 24); break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel Gen9 PIPE_CONTROL missing DAT_GGTT(bit 24) -> PPGTT stall")

    cmd_bad = list(streams["intel_gen45"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7A00: cmd_bad[idx] &= ~(1 << 14); break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen45"], "gen45"), "Intel Gen4.5 PIPE_CONTROL DW0 missing PostSync=WriteImm(bit 14)")

    cmd_bad = list(streams["intel_gen75"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7820: cmd_bad[idx] = (x & ~0xFF) | (12 - 2); break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen75"], "gen75"), "Intel Gen7.5 wrong 3DSTATE_PS len=12 (must be 8)")

    cmd_bad = list(streams["nv_ada"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x1000F010: cmd_bad[idx] = 1; break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_ada"), "NVIDIA SET_REPORT_SEMAPHORE_D=1 (OPERATION_ACQUIRE stall)")

    cmd_bad = list(streams["nv_fermi"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0x1FFF) == (0x1538 // 4): cmd_bad[idx + 1] = 2; break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_fermi"], "nv_fermi"), "NVIDIA SET_ZT_SELECT TARGET_COUNT=2 out of [0:0]")

    cmd_bad = list(streams["nv_ada"])
    for idx, x in enumerate(cmd_bad):
        if x == ((1 << 12) | 40): cmd_bad[idx] = (1 << 12) | 32; break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_bad_stride"), "NVIDIA wrong VBO stride 32 != 40")

    cmd_bad = list(streams["nv_fermi"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x00001000 and idx > 0 and cmd_bad[idx - 1] == 0xCF: cmd_bad[idx] = 0x0000001F; break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_fermi"], "nv_bad_mem"), "NVIDIA SET_COLOR_TARGET_MEMORY polluted with SW flags")

    cmd_bad = list(streams["amd_terascale2"])
    cmd_bad.insert(0, (3 << 30) | (1 << 16) | (0x76 << 8))
    cmd_bad.insert(1, 0x0008); cmd_bad.insert(2, 0)
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_terascale2"], "amd_terascale2"), "TeraScale illegal SET_SH_REG 0x76")

    cmd_bad = list(streams["amd_polaris"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x0048: cmd_bad[idx + 1] -= (0x800 >> 8); break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_polaris"], "amd_polaris"), "AMD VS address colliding with PS")

    cmd_bad = list(streams["nv_ada"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0xFFF) == (0x2054 >> 2) and idx + 2 < len(cmd_bad):
            cmd_bad[idx + 2] &= ~0xFFF  # Collide VS 64-bit address with PS (+0x000)!
            break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_ada"), "NVIDIA Ada VS 64-bit address colliding with PS")

    cmd_bad = list(streams["nv_ada"])
    cmd_bad.insert(0, (1 << 29) | (2 << 16) | (0x1608 >> 2))
    cmd_bad.insert(1, 0); cmd_bad.insert(2, 0x06004000)
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_ada"), "NVIDIA Ada removed SET_PROGRAM_REGION_A(0x1608)")

    st_bad = list(states["intel_gen9"])
    st_bad[0x200 // 4 + 10 + 0] = 0x41800000  # Screen-space 16.0f instead of NDC +1.0f -> clipped!
    expect_fail(lambda: decode_intel(streams["intel_gen9"], st_bad, "gen9"), "Screen-space 16.0f in VBO outside NDC [-1,+1]")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x22220000: cmd_bad[idx] = 0x11110000; break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel VE Slot 0 VUE Header corrupted")

    cmd_bad = list(streams["amd_polaris"])
    for idx, x in enumerate(cmd_bad):
        if x == 0x0010 and idx > 0 and ((cmd_bad[idx - 1] >> 8) & 0xFF) == 0x69:
            cmd_bad[idx + 2] = 0x00001234  # Clobber DB_STENCIL_INFO (0x0011) with depth_gpu!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_polaris"], "amd_polaris"), "AMD DB_STENCIL_INFO clobbered by depth_gpu")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7812:
            cmd_bad[idx + 2] &= ~(1 << 30)  # Clear APIMode=D3D -> OGL [-1,+1] Z mismatch!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel 3DSTATE_CLIP missing D3D APIMode")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7810:
            cmd_bad[idx + 7] &= ~1  # Disable 3DSTATE_VS Enable bit!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel 3DSTATE_VS disabled (Enable=0)")

    cmd_bad = list(streams["intel_gen6"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7814:
            cmd_bad[idx + 5] = 0  # Zero Gen 6 3DSTATE_WM DW5 (ThreadDispatchEnable=0)!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen6"], "gen6"), "Intel Gen6 3DSTATE_WM disabled (all-zero DW5)")

    cmd_bad = list(streams["intel_gen45"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7800:
            cmd_bad[idx + 5] = 0  # Zero Gen 4.5 3DSTATE_PIPELINED_POINTERS WM_STATE pointer!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen45"], "gen45"), "Intel Gen4.5 3DSTATE_PIPELINED_POINTERS missing WM_STATE")

    st_bad = list(states["amd_polaris"])
    st_bad[3] &= 0x0FFFFFFF  # Clear SQ_IMG_RSRC DW3 TYPE=9 (SQ_RSRC_IMG_2D -> INVALID 0)!
    expect_fail(lambda: decode_amd(streams["amd_polaris"], st_bad, "polaris"), "AMD SQ_IMG_RSRC DW3 missing TYPE=9 (2D)")

    st_bad = list(states["amd_rdna3"])
    st_bad[1] &= ~(0x1FF << 20)  # Clear SQ_IMG_RSRC DW1 FORMAT=0 (INVALID)!
    expect_fail(lambda: decode_amd(streams["amd_rdna3"], st_bad, "rdna3"), "AMD RDNA3 SQ_IMG_RSRC DW1 FORMAT=0 (INVALID)")

    st_bad = list(states["nv_fermi"])
    st_bad[2] &= ~(0xF << 14)  # Clear NVIDIA Fermi TIC v1 DW2 TEXTURE_TYPE=1 (TWO_D -> ONE_D 0)!
    expect_fail(lambda: decode_nvidia(streams["nv_fermi"], st_bad, "nv_fermi"), "NVIDIA Fermi TIC v1 DW2 TEXTURE_TYPE != TWO_D(1)")

    st_bad = list(states["nv_ada"])
    st_bad[2] &= ~(7 << 21)  # Clear NVIDIA Ada TIC v2 DW2 HEADER_VERSION=2 (SELECT_PITCH -> ONE_D_BUFFER 0)!
    expect_fail(lambda: decode_nvidia(streams["nv_ada"], st_bad, "nv_ada"), "NVIDIA Ada TIC v2 DW2 HEADER_VERSION != SELECT_PITCH(2)")

    st_bad = list(states["nv_ada"])
    st_bad[4] &= ~(0xF << 23)  # Clear NVIDIA Ada TIC v2 DW4 TEXTURE_TYPE=1 (TWO_D -> ONE_D 0)!
    expect_fail(lambda: decode_nvidia(streams["nv_ada"], st_bad, "nv_ada"), "NVIDIA Ada TIC v2 DW4 TEXTURE_TYPE != TWO_D(1)")

    st_bad = list(states["amd_polaris"])
    st_bad[0x080 // 4 + 3] &= ~0xFFF  # Clear SQ_BUF_RSRC DW3 DST_SEL_XYZW -> SQ_SEL_0 (reads all zeros)!
    expect_fail(lambda: decode_amd(streams["amd_polaris"], st_bad, "polaris"), "AMD SQ_BUF_RSRC DW3 zero DST_SEL_XYZW")

    cmd_bad = list(streams["amd_polaris"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x69 and idx + 2 < len(cmd_bad) and cmd_bad[idx + 1] == 0x0010:
            cmd_bad[idx + 2] |= (2 << 4)  # Corrupt DB_Z_INFO NUM_SAMPLES != 0 (4x MSAA on 1x Z16 buffer)!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_polaris"], "polaris"), "AMD DB_Z_INFO non-zero NUM_SAMPLES")

    st_bad = list(states["amd_polaris"])
    st_bad[4] = 3  # Legacy unshifted PITCH in DEPTH[12:0] (PITCH[26:13]=0)!
    expect_fail(lambda: decode_amd(streams["amd_polaris"], st_bad, "polaris"), "AMD SQ_IMG_RSRC DW4 unshifted PITCH in DEPTH[12:0]")

    st_bad = list(states["intel_gen45"])
    st_bad[0x100 // 4 + 2] = 0  # Missing DepthTestEn in Gen4.5 COLOR_CALC_STATE DW2!
    expect_fail(lambda: decode_intel(streams["intel_gen45"], st_bad, "gen45"), "Intel Gen4.5 COLOR_CALC_STATE DW2 missing DepthTestEn")

    st_bad = list(states["intel_gen45"])
    st_bad[0x340 // 4 + 4] = 0x0C0 | (1 << 27)  # Legacy SamplerCount<<27 corrupts SamplerStatePointer[31:5]!
    expect_fail(lambda: decode_intel(streams["intel_gen45"], st_bad, "gen45"), "Intel Gen4.5 WM_STATE DW4 corrupted by SamplerCount<<27")

    cmd_bad = list(streams["amd_terascale2"])
    cmd_bad.insert(0, (3 << 30) | (1 << 16) | (0x69 << 8))
    cmd_bad.insert(1, 0x0220); cmd_bad.insert(2, 0)
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_terascale2"], "amd_terascale2"), "TeraScale fake SET_CONTEXT_REG 0x0220")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7810:
            cmd_bad[idx + 8] = 2  # Legacy unshifted DW8=2 (sets UserClipDistanceCullTest instead of URBOutputLen[20:16]!)
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel Gen9 3DSTATE_VS DW8 unshifted URBOutputLen=2")

    cmd_bad = list(streams["intel_gen75"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7813:
            cmd_bad[idx + 2] &= ~(3 << 29)  # Zero Gen 7.5 3DSTATE_SF DW2 CullMode -> CULLMODE_BOTH (culls all triangles!)
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen75"], "gen75"), "Intel Gen7.5 3DSTATE_SF CullMode=BOTH (0)")

    cmd_bad = list(streams["intel_gen6"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7813:
            cmd_bad[idx + 3] &= ~(3 << 29)  # Zero Gen 6 3DSTATE_SF DW3 CullMode -> CULLMODE_BOTH!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen6"], "gen6"), "Intel Gen6 3DSTATE_SF CullMode=BOTH (0)")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x69 and idx + 2 < len(cmd_bad) and cmd_bad[idx + 1] == 0x01B1:
            cmd_bad[idx + 2] = 0  # Zero SPI_VS_OUT_CONFIG VS_EXPORT_COUNT -> drops UV param1!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "AMD RDNA3 SPI_VS_OUT_CONFIG VS_EXPORT_COUNT=0")

    cmd_bad = list(streams["intel_gen45"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7809:
            cmd_bad[idx + 4] &= ~0xFF  # Zero Gen 4.5 Slot 1 Destination Element Offset (collides with Slot 0!)
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen45"], "gen45"), "Intel Gen4.5 VE Slot 1 DestOffset=0")

    cmd_bad = list(streams["nv_ada"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0xFFF) == (0x193C >> 2) and idx + 1 < len(cmd_bad):
            cmd_bad[idx + 1] = 0  # Clear MIN_Z_ZERO_MAX_Z_ONE_TRUE -> OGL [-1,+1] Z mismatch!
            break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_ada"), "NVIDIA Ada SET_VIEWPORT_CLIP_CONTROL=0 (OGL Z)")

    cmd_bad = list(streams["amd_polaris"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x69 and idx + 7 < len(cmd_bad) and cmd_bad[idx + 1] == 0x0318:
            cmd_bad[idx + 7] = 1  # Non-zero CB_COLOR0_ATTRIB TILE_MODE_INDEX -> scrambles linear RT!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_polaris"], "amd_polaris"), "AMD Polaris CB_COLOR0_ATTRIB non-zero TILE_MODE")

    cmd_bad = list(streams["nv_ada"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0xFFF) == (0x037C >> 2) and idx + 1 < len(cmd_bad):
            cmd_bad[idx + 1] = 0  # Disable SET_RASTER_ENABLE -> zero pixels rasterized!
            break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_ada"), "NVIDIA Ada SET_RASTER_ENABLE=0")

    cmd_bad = list(streams["intel_gen75"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7814:
            cmd_bad[idx + 1] &= ~(1 << 29)  # Clear Gen 7.5 3DSTATE_WM ThreadDispatchEnable -> 0 PS threads!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen75"], "gen75"), "Intel Gen7.5 3DSTATE_WM missing ThreadDispatchEnable(29)")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x76 and idx + 3 < len(cmd_bad) and cmd_bad[idx + 1] == 0x008C:
            cmd_bad[idx + 2] = 0; cmd_bad[idx + 3] = 0  # Zero RDNA3 SPI_SHADER_USER_DATA_GS_0..1 VBO ptr!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "AMD RDNA3 SPI_SHADER_USER_DATA_GS_0..1 zeroed")

    cmd_bad = list(streams["amd_rdna3"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x69 and idx + 6 < len(cmd_bad) and cmd_bad[idx + 1] == 0x0318:
            cmd_bad[idx + 6] = (10 << 2) | (1 << 7) | (1 << 11)  # Legacy pre-GFX11 FORMAT<<2 on RDNA3!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna3"], "amd_rdna3"), "AMD RDNA3 CB_COLOR0_INFO legacy FORMAT<<2 instead of [4:0]")

    cmd_bad = list(streams["amd_rdna4"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x76 and idx + 1 < len(cmd_bad) and cmd_bad[idx + 1] == 0x0084:
            cmd_bad[idx + 1] = 0x0088  # Legacy GFX11 SPI_SHADER_PGM_LO_GS=0x0088 on GFX12 RDNA4!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna4"], "amd_rdna4"), "AMD RDNA4 legacy GFX11 SPI_SHADER_PGM_LO_GS=0x0088")

    cmd_bad = list(streams["amd_rdna4"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x69 and idx + 1 < len(cmd_bad) and cmd_bad[idx + 1] == 0x02A6:
            cmd_bad[idx + 1] = 0x02D5  # Legacy GFX11 VGT_SHADER_STAGES_EN=0x02D5 on GFX12 RDNA4!
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_rdna4"], "amd_rdna4"), "AMD RDNA4 legacy GFX11 VGT_SHADER_STAGES_EN=0x02D5")

    cmd_bad = list(streams["nv_ada"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0xFFF) == (0x1A00 >> 2) and idx + 1 < len(cmd_bad):
            cmd_bad[idx + 1] = 0  # Zero SET_CT_WRITE(0) -> all RGBA color channels masked off!
            break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_ada"), "NVIDIA Ada SET_CT_WRITE(0)=0 (RGBA masked off)")

    cmd_bad = list(streams["nv_fermi"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0xFFF) == (0x0C00 >> 2) and idx + 2 < len(cmd_bad):
            cmd_bad[idx + 1] = 0  # Zero SET_VIEWPORT_CLIP_HORIZONTAL width -> all pixels clipped!
            break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_fermi"], "nv_fermi"), "NVIDIA Fermi SET_VIEWPORT_CLIP_HORIZONTAL=0")

    cmd_bad = list(streams["intel_gen9"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x784A:
            cmd_bad[idx + 1] = (1 << 15)  # Enable VertexID SGVS injection -> corrupts VUE slots!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_gen9"], "gen9"), "Intel Gen9 3DSTATE_VF_SGVS VertexIDEnable=1")

    cmd_bad = list(streams["intel_xehpg"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 16) == 0x7849:
            cmd_bad[idx + 1] |= (1 << 8)  # Enable InstancingEnable on vertex element 0!
            break
    expect_fail(lambda: decode_intel(cmd_bad, states["intel_xehpg"], "xehpg"), "Intel Xe-HPG 3DSTATE_VF_INSTANCING InstancingEnable=1")

    cmd_bad = list(streams["nv_ada"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0xFFF) == (0x1F00 >> 2) and idx + 2 < len(cmd_bad):
            cmd_bad[idx + 1] = 0; cmd_bad[idx + 2] = 0  # Zero SET_VERTEX_STREAM_LIMIT(0) -> all vertices clamped to 0!
            break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_ada"], "nv_ada"), "NVIDIA Ada SET_VERTEX_STREAM_LIMIT(0)=0")

    # P192: Additional negative spec corruptions for newly decoded generations (Gen7, NV Tesla, AMD GCN1/Vega, Intel Xe2)
    st_bad = list(states["intel_gen7"]); st_bad[0x040 // 4 + 7] = (4 << 25)
    expect_fail(lambda: decode_intel(streams["intel_gen7"], st_bad, "gen7"), "Intel Gen7 Ivy Bridge non-zero MBZ RENDER_SURFACE_STATE DW7")

    cmd_bad = list(streams["nv_tesla"])
    for idx, x in enumerate(cmd_bad):
        if (x & 0x1FFC) == 0x1080 and idx + 2 < len(cmd_bad):
            cmd_bad[idx + 1] = 0; cmd_bad[idx + 2] = 0
            break
    expect_fail(lambda: decode_nvidia(cmd_bad, states["nv_tesla"], "nv_tesla"), "NVIDIA Tesla NV50_3D_VERTEX_ARRAY_LIMIT(0)=0")

    cmd_bad = list(streams["amd_gcn1"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x47:
            cmd_bad[idx] = (cmd_bad[idx] & ~0xFF00) | (0x49 << 8)
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_gcn1"], "amd_gcn1"), "AMD GCN1 GFX6 illegal RELEASE_MEM(0x49) instead of EVENT_WRITE_EOP(0x47)")

    cmd_bad = list(streams["amd_vega"])
    for idx, x in enumerate(cmd_bad):
        if (x >> 30) == 3 and ((x >> 8) & 0xFF) == 0x49:
            cmd_bad[idx] = (cmd_bad[idx] & ~(0x3FFF << 16)) | (5 << 16)  # 7-DW GFX8 RELEASE_MEM on GFX9 Vega!
            del cmd_bad[idx + 7]
            break
    expect_fail(lambda: decode_amd(cmd_bad, states["amd_vega"], "amd_vega"), "AMD Vega GFX9 truncated 7-DW RELEASE_MEM(0x49)")

    st_bad = list(states["intel_xe2"]); st_bad[0x040 // 4 + 1] = (6 << 24)
    expect_fail(lambda: decode_intel(streams["intel_xe2"], st_bad, "xe2"), "Intel Xe2 wrong DG2 MOCS(6) instead of Xe2 MOCS(2)")

    # P224/P225/P225c: Negative 2D command-stream corruptions (must all be rejected!)
    f_bad = list(fill2d["amd_polaris"]); f_bad[2] = 0x0000F800
    expect_fail(lambda: decode_2d_amd(copy2d["amd_polaris"], f_bad, "amd_polaris"), "AMD Polaris unpacked 16-bit RGB565 fill 0x0000F800")

    c_bad = list(copy2d["amd_polaris"]); c_bad[6] = 0x00200000
    expect_fail(lambda: decode_2d_amd(c_bad, fill2d["amd_polaris"], "amd_polaris"), "AMD Polaris DMA_DATA 21-bit overflow / DIS_WC=1 (0x00200000)")

    c_bad = list(copy2d["nv_tesla"]); c_bad[1] = 0x50B5
    expect_fail(lambda: decode_2d_nvidia(c_bad, fill2d["nv_tesla"], "nv_tesla"), "NVIDIA Tesla nonexistent 0x50B5 class instead of NV5039 (0x5039)")

    f_bad = list(fill2d["nv_tesla"]); f_bad[1] = 0x50B5
    expect_fail(lambda: decode_2d_nvidia(copy2d["nv_tesla"], f_bad, "nv_tesla"), "NVIDIA Tesla nonexistent 0x50B5 class instead of NV502D (0x502D)")

    f_bad = list(fill2d["nv_tesla"]); f_bad[9] = 0  # BLOCKLINEAR instead of PITCH
    expect_fail(lambda: decode_2d_nvidia(copy2d["nv_tesla"], f_bad, "nv_tesla"), "NVIDIA Tesla NV502D BLOCKLINEAR instead of PITCH layout")

    f_bad = list(fill2d["nv_tesla"]); f_bad[21] = 0  # SRCCOPY_AND instead of SRCCOPY(3)
    expect_fail(lambda: decode_2d_nvidia(copy2d["nv_tesla"], f_bad, "nv_tesla"), "NVIDIA Tesla NV502D wrong SET_OPERATION (!= SRCCOPY)")

    f_bad = list(fill2d["intel_gen9"]); f_bad[6] = 0x0000F800
    expect_fail(lambda: decode_2d_intel(copy2d["intel_gen9"], f_bad, "gen9"), "Intel Gen9 unpacked 16-bit RGB565 fill")

    f_bad = list(fill2d["intel_xe2"]); f_bad[10] = 0x00000000
    expect_fail(lambda: decode_2d_intel(copy2d["intel_xe2"], f_bad, "xe2"), "Intel Xe2 XY_FAST_COLOR_BLT missing DW10 replication")

    res["negative_spec_corruptions_rejected"] = _NEG_COUNT
    return res


if __name__ == "__main__":
    out = run_spec_verification(sys.argv[1])
    print("PASS INDEPENDENT COMMAND-STREAM SPEC DECODER:", out)
