/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gpu_fw_loader.h"
#include "gpu_arch.h"
#include "gpu_fw_manifest_sha256.h"

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4u) << 32);
}

static uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

uint32_t bare_gpu_fw_crc32(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8u; ++b)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void sha256_compress(uint32_t state[8], const uint8_t block[64])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i) {
        w[i] = ((uint32_t)block[i * 4u] << 24) | ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) | (uint32_t)block[i * 4u + 3u];
    }
    for (unsigned i = 16u; i < 64u; ++i) {
        const uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        const uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + k[i] + w[i];
        const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void bare_gpu_fw_sha256(const uint8_t *data, size_t size, uint8_t out[32])
{
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    size_t pos = 0;
    while (size - pos >= 64u) {
        sha256_compress(state, data + pos);
        pos += 64u;
    }
    uint8_t tail[128];
    for (unsigned i = 0; i < 128u; ++i) tail[i] = 0u;
    const size_t rem = size - pos;
    for (size_t i = 0; i < rem; ++i) tail[i] = data[pos + i];
    tail[rem] = 0x80u;
    const size_t total_blocks = (rem >= 56u) ? 2u : 1u;
    const uint64_t bit_len = (uint64_t)size * 8ull;
    const size_t len_off = total_blocks * 64u - 8u;
    for (unsigned i = 0; i < 8u; ++i)
        tail[len_off + i] = (uint8_t)(bit_len >> (56u - i * 8u));
    sha256_compress(state, tail);
    if (total_blocks == 2u) sha256_compress(state, tail + 64u);
    for (unsigned i = 0; i < 8u; ++i) {
        out[i * 4u + 0u] = (uint8_t)(state[i] >> 24);
        out[i * 4u + 1u] = (uint8_t)(state[i] >> 16);
        out[i * 4u + 2u] = (uint8_t)(state[i] >> 8);
        out[i * 4u + 3u] = (uint8_t)(state[i]);
    }
}

bool bare_gpu_fw_parse_amd(BareGpuFwKind kind, const uint8_t *data, size_t size, BareGpuFwParsed *out)
{
    if (out)
        out->valid = false;
    if (!data || !out || size < 64u)
        return false;
    if (kind != BARE_GPU_FW_AMD_PFP && kind != BARE_GPU_FW_AMD_ME &&
        kind != BARE_GPU_FW_AMD_CE && kind != BARE_GPU_FW_AMD_SDMA &&
        kind != BARE_GPU_FW_AMD_PSP_SOS && kind != BARE_GPU_FW_AMD_MES &&
        kind != BARE_GPU_FW_AMD_RLC && kind != BARE_GPU_FW_AMD_IMU)
        return false;

    const uint32_t hdr_total = rd_le32(data + 0x00u);
    const uint32_t hdr_size  = rd_le32(data + 0x04u);
    const uint32_t hdr_ver   = rd_le32(data + 0x08u);
    const uint32_t ip_ver    = rd_le32(data + 0x0Cu);
    const uint32_t uc_ver    = rd_le32(data + 0x10u);
    const uint32_t uc_bytes  = rd_le32(data + 0x14u);
    const uint32_t uc_off    = rd_le32(data + 0x18u);
    const uint32_t exp_crc   = rd_le32(data + 0x1Cu);

    /* P232: Raw headerless big-endian Radeon TeraScale 1-3 (RV7xx/Evergreen/NI) PFP/ME blobs
     * per Linux v6.14 drivers/gpu/drm/radeon/radeon_ucode.h (exact word counts only).
     * Never misclassify a headered GCN/RDNA blob (hdr_total == size) as raw Radeon! */
    if (hdr_total != (uint32_t)size) {
        const bool is_raw_pfp = (kind == BARE_GPU_FW_AMD_PFP) &&
            (size == 2304u || size == 3392u || size == 4480u || size == 8704u);
        const bool is_raw_me = (kind == BARE_GPU_FW_AMD_ME) &&
            (size == 5440u || size == 5504u || size == 8704u || size == 21504u);
        if (!is_raw_pfp && !is_raw_me)
            return false;
        out->kind              = kind;
        out->image             = data;
        out->image_bytes       = size;
        out->payload_offset    = 0u;
        out->payload_bytes     = (uint32_t)size;
        out->rsa_offset        = 0u;
        out->rsa_bytes         = 0u;
        out->mes_code_offset   = 0u;
        out->mes_code_bytes    = 0u;
        out->mes_data_offset   = 0u;
        out->mes_data_bytes    = 0u;
        out->mes_uc_start_addr = 0ull;
        out->hdr_version_major = 0u;
        out->hdr_version_minor = 0u;
        out->cp_code_offset    = 0u;
        out->cp_code_bytes     = 0u;
        out->cp_data_offset    = 0u;
        out->cp_data_bytes     = 0u;
        out->cp_uc_start_addr  = 0ull;
        for (unsigned c = 0u; c < 13u; ++c) {
            out->psp_comp_offset[c] = 0u;
            out->psp_comp_bytes[c]  = 0u;
        }
        out->imu_iram_offset = 0u;
        out->imu_iram_bytes  = 0u;
        out->imu_dram_offset = 0u;
        out->imu_dram_bytes  = 0u;
        for (unsigned s = 0u; s < 8u; ++s) {
            out->rlc_slice_offset[s] = 0u;
            out->rlc_slice_bytes[s]  = 0u;
        }
        out->ucode_version     = 0u;
        out->ip_version        = 0x52414445u; /* "RADE" tag distinguishing raw BE32 TeraScale microcode */
        out->crc32             = bare_gpu_fw_crc32(data, size);
        bare_gpu_fw_sha256(data, size, out->sha256);
        out->valid             = true;
        return true;
    }

    const uint16_t hdr_maj = (uint16_t)(hdr_ver & 0xFFFFu);
    const uint16_t hdr_min = (uint16_t)(hdr_ver >> 16);
    if (hdr_size < 32u || hdr_size > uc_off)
        return false;
    if (hdr_maj != 1u && hdr_maj != 2u)
        return false;
    if (uc_off < 0x100u || (uc_off & 3u) != 0u || uc_bytes == 0u || (uc_bytes & 3u) != 0u)
        return false;
    if (kind != BARE_GPU_FW_AMD_RLC) {
        if ((uint64_t)uc_off + (uint64_t)uc_bytes != (uint64_t)size)
            return false;
    } else {
        if ((uint64_t)uc_off + (uint64_t)uc_bytes > (uint64_t)size)
            return false;
    }

    /* P236a: Strict gfx_firmware_header_v1_0 / v2_0 validation for AMD CP PFP & ME
     * (Linux v6.14 amdgpu_ucode.h:158-190, amdgpu_ucode.c:990-1019, 1065-1075):
     *   - v1.0: header_size_bytes >= 44, single flat payload [uc_off .. size)
     *   - v2.0 (RS64): header_size_bytes >= 60, separate code (+0x24/+0x28) & stack data (+0x2C/+0x30)
     *     spans strictly inside [uc_off .. size), non-zero, 4B-aligned, non-overlapping,
     *     code+data == uc_bytes, ucode_offset_bytes == uc_off, non-zero 4B-aligned ucode_start_addr (+0x34/+0x38). */
    uint32_t cp_code_off = 0u, cp_code_sz = 0u, cp_data_off = 0u, cp_data_sz = 0u;
    uint64_t cp_start = 0ull;
    if (kind == BARE_GPU_FW_AMD_PFP || kind == BARE_GPU_FW_AMD_ME) {
        if (hdr_maj == 1u) {
            if (hdr_size < 44u)
                return false;
            cp_code_off = uc_off;
            cp_code_sz  = uc_bytes;
        } else {
            if (hdr_size < 60u || size < 0x100u)
                return false;
            cp_code_sz  = rd_le32(data + 0x24u);
            cp_code_off = rd_le32(data + 0x28u);
            cp_data_sz  = rd_le32(data + 0x2Cu);
            cp_data_off = rd_le32(data + 0x30u);
            cp_start    = (uint64_t)rd_le32(data + 0x34u) | ((uint64_t)rd_le32(data + 0x38u) << 32);
            if (cp_code_sz == 0u || (cp_code_sz & 3u) != 0u ||
                cp_data_sz == 0u || (cp_data_sz & 3u) != 0u ||
                cp_code_off != uc_off ||
                cp_data_off < hdr_size || cp_data_off < uc_off || (cp_data_off & 3u) != 0u ||
                cp_start == 0ull || (cp_start & 3ull) != 0ull)
                return false;
            const uint64_t c_end = (uint64_t)cp_code_off + (uint64_t)cp_code_sz;
            const uint64_t d_end = (uint64_t)cp_data_off + (uint64_t)cp_data_sz;
            if (c_end > (uint64_t)size || d_end > (uint64_t)size)
                return false;
            if ((uint64_t)cp_code_off < d_end && (uint64_t)cp_data_off < c_end)
                return false;
            if ((uint64_t)cp_code_sz + (uint64_t)cp_data_sz != (uint64_t)uc_bytes)
                return false;
        }
    }

    /* P233b: Strict mes_firmware_header_v1_0 validation (Linux v6.14 amdgpu_ucode.h):
     *   +0x04 header_size_bytes >= 72
     *   +0x08 header_version_major == 1
     *   +0x24 mes_ucode_size_bytes (> 0, 4B-aligned)
     *   +0x28 mes_ucode_offset_bytes (>= uc_off, >= header_size, 4B-aligned)
     *   +0x30 mes_ucode_data_size_bytes (> 0, 4B-aligned)
     *   +0x34 mes_ucode_data_offset_bytes (>= uc_off, >= header_size, 4B-aligned)
     *   +0x38/+0x3C 64-bit mes_uc_start_addr (4B-aligned)
     *   Code & data spans MUST fit within [uc_off .. size) in 64-bit arithmetic and MUST NOT overlap! */
    uint32_t mes_code_off = 0u, mes_code_sz = 0u, mes_data_off = 0u, mes_data_sz = 0u;
    uint64_t mes_start = 0ull;
    if (kind == BARE_GPU_FW_AMD_MES) {
        if (hdr_size < 72u || (hdr_ver & 0xFFFFu) != 1u || size < 0x100u)
            return false;
        mes_code_sz  = rd_le32(data + 0x24u);
        mes_code_off = rd_le32(data + 0x28u);
        mes_data_sz  = rd_le32(data + 0x30u);
        mes_data_off = rd_le32(data + 0x34u);
        mes_start    = (uint64_t)rd_le32(data + 0x38u) | ((uint64_t)rd_le32(data + 0x3Cu) << 32);
        if (mes_code_sz == 0u || (mes_code_sz & 3u) != 0u ||
            mes_data_sz == 0u || (mes_data_sz & 3u) != 0u ||
            mes_code_off < hdr_size || mes_code_off < uc_off || (mes_code_off & 3u) != 0u ||
            mes_data_off < hdr_size || mes_data_off < uc_off || (mes_data_off & 3u) != 0u ||
            (mes_start & 3ull) != 0ull)
            return false;
        const uint64_t c_end = (uint64_t)mes_code_off + (uint64_t)mes_code_sz;
        const uint64_t d_end = (uint64_t)mes_data_off + (uint64_t)mes_data_sz;
        if (c_end > (uint64_t)size || d_end > (uint64_t)size)
            return false;
        if ((uint64_t)mes_code_off < d_end && (uint64_t)mes_data_off < c_end)
            return false; /* Code and data spans overlap! */
    }

    uint32_t psp_off[13];
    uint32_t psp_sz[13];
    for (unsigned c = 0u; c < 13u; ++c) {
        psp_off[c] = 0u;
        psp_sz[c]  = 0u;
    }
    if (kind == BARE_GPU_FW_AMD_PSP_SOS) {
        /* P233d: Strict psp_firmware_header_v2_0 / v2_1 validation (Linux v6.14 amdgpu_ucode.h:109-146,
         * amdgpu_psp.c:3346-3575): validate psp_fw_bin_count, every 16B psp_fw_bin_desc bounds inside
         * [uc_off .. size) with 64-bit arithmetic, reject duplicates/invalid types, require SOS(1) & SYS_DRV(2). */
        const uint16_t h_maj = (uint16_t)(hdr_ver & 0xFFFFu);
        const uint16_t h_min = (uint16_t)(hdr_ver >> 16);
        if (h_maj != 2u || (h_min != 0u && h_min != 1u) || hdr_size < 36u || size < 0x100u)
            return false;
        const uint32_t bin_count = rd_le32(data + 0x20u);
        if (bin_count == 0u || bin_count > 16u) /* UCODE_MAX_PSP_PACKAGING */
            return false;
        uint32_t desc_base = 36u;
        uint32_t active_end = bin_count;
        if (h_min == 1u) {
            if (hdr_size < 40u)
                return false;
            const uint32_t aux_idx = rd_le32(data + 0x24u);
            if (aux_idx > bin_count)
                return false;
            desc_base = 40u;
            active_end = bin_count - aux_idx;
        }
        if ((uint64_t)desc_base + (uint64_t)bin_count * 16ull > (uint64_t)uc_off)
            return false;
        for (uint32_t i = 0u; i < active_end; ++i) {
            const uint8_t *ent = data + desc_base + (size_t)i * 16u;
            const uint32_t ftype = rd_le32(ent + 0u);
            const uint32_t roff  = rd_le32(ent + 8u);
            const uint32_t csz   = rd_le32(ent + 12u);
            if (ftype < 1u || ftype >= 13u || csz == 0u || psp_sz[ftype] != 0u)
                return false;
            const uint64_t abs_off = (uint64_t)uc_off + (uint64_t)roff;
            const uint64_t abs_end = abs_off + (uint64_t)csz;
            if (abs_off > (uint64_t)size || abs_end < abs_off || abs_end > (uint64_t)size)
                return false;
            psp_off[ftype] = (uint32_t)abs_off;
            psp_sz[ftype]  = csz;
        }
        if (psp_sz[1] == 0u || psp_sz[2] == 0u) /* PSP_FW_TYPE_PSP_SOS & PSP_FW_TYPE_PSP_SYS_DRV required */
            return false;
    }

    uint32_t imu_iram_off = 0u, imu_iram_sz = 0u, imu_dram_off = 0u, imu_dram_sz = 0u;
    if (kind == BARE_GPU_FW_AMD_IMU) {
        /* P237c: Strict imu_firmware_header_v1_0 validation (Linux v6.14 amdgpu_ucode.h & imu_v11/12_0.c) */
        if (hdr_maj != 1u || hdr_min != 0u || hdr_size < 48u || size < 0x100u)
            return false;
        const uint32_t ir_sz  = rd_le32(data + 0x20u);
        const uint32_t ir_rel = rd_le32(data + 0x24u);
        const uint32_t dr_sz  = rd_le32(data + 0x28u);
        const uint32_t dr_rel = rd_le32(data + 0x2Cu);
        if (ir_sz == 0u || dr_sz == 0u || (ir_sz & 3u) != 0u || (dr_sz & 3u) != 0u ||
            ir_rel != 0u || dr_rel != ir_sz ||
            (uint64_t)ir_sz + (uint64_t)dr_sz != (uint64_t)uc_bytes)
            return false;
        imu_iram_off = uc_off;
        imu_iram_sz  = ir_sz;
        imu_dram_off = uc_off + ir_sz;
        imu_dram_sz  = dr_sz;
    }

    uint32_t rlc_off[8], rlc_sz[8];
    for (unsigned s = 0u; s < 8u; ++s) {
        rlc_off[s] = 0u;
        rlc_sz[s]  = 0u;
    }
    if (kind == BARE_GPU_FW_AMD_RLC) {
        /* P237c: Strict rlc_firmware_header_v2_2 / v2_3 validation (Linux v6.14 amdgpu_ucode.h & amdgpu_rlc.c):
         *   [0]=CNTL(0x74/0x78), [1]=GPM(0x84/0x88), [2]=SRM(0x94/0x98),
         *   [3]=IRAM(0x9C/0xA0), [4]=DRAM(0xA4/0xA8), [5]=RLCP(0xB4/0xB8), [6]=RLCV(0xC4/0xC8), [7]=RLC_G(uc_off/uc_bytes).
         * Validate 4B-aligned non-overlapping 64-bit bounds whose exact max end == size! */
        const uint32_t min_hsz = (hdr_min >= 3u) ? 204u : 172u;
        if (hdr_maj != 2u || (hdr_min != 2u && hdr_min != 3u) || hdr_size < min_hsz || size < 0x100u)
            return false;
        static const uint32_t hdr_pairs[7][2] = {
            { 0x74u, 0x78u }, /* CNTL */
            { 0x84u, 0x88u }, /* GPM */
            { 0x94u, 0x98u }, /* SRM */
            { 0x9Cu, 0xA0u }, /* IRAM */
            { 0xA4u, 0xA8u }, /* DRAM */
            { 0xB4u, 0xB8u }, /* RLCP (v2.3) */
            { 0xC4u, 0xC8u }, /* RLCV (v2.3) */
        };
        const unsigned n_pairs = (hdr_min >= 3u) ? 7u : 5u;
        for (unsigned s = 0u; s < n_pairs; ++s) {
            const uint32_t ssz = rd_le32(data + hdr_pairs[s][0]);
            const uint32_t sof = rd_le32(data + hdr_pairs[s][1]);
            if (ssz == 0u)
                continue;
            if ((ssz & 3u) != 0u || (sof & 3u) != 0u || sof < uc_off ||
                (uint64_t)sof + (uint64_t)ssz > (uint64_t)size)
                return false;
            rlc_off[s] = sof;
            rlc_sz[s]  = ssz;
        }
        rlc_off[7] = uc_off;
        rlc_sz[7]  = uc_bytes;
        uint64_t max_end = 0ull;
        uint64_t total_slice_bytes = 0ull;
        for (unsigned a = 0u; a < 8u; ++a) {
            if (rlc_sz[a] == 0u)
                continue;
            const uint64_t a_end = (uint64_t)rlc_off[a] + (uint64_t)rlc_sz[a];
            if (a_end > max_end)
                max_end = a_end;
            total_slice_bytes += (uint64_t)rlc_sz[a];
            for (unsigned b = a + 1u; b < 8u; ++b) {
                if (rlc_sz[b] == 0u)
                    continue;
                const uint64_t b_end = (uint64_t)rlc_off[b] + (uint64_t)rlc_sz[b];
                if ((uint64_t)rlc_off[a] < b_end && (uint64_t)rlc_off[b] < a_end)
                    return false; /* Overlapping RLC sections */
            }
        }
        if (max_end != (uint64_t)size || total_slice_bytes != (uint64_t)size - (uint64_t)uc_off)
            return false;
    }

    const uint32_t actual_crc = bare_gpu_fw_crc32(data + 32u, size - 32u);
    if (kind != BARE_GPU_FW_AMD_RLC && actual_crc != exp_crc)
        return false;

    out->kind              = kind;
    out->image             = data;
    out->image_bytes       = size;
    out->payload_offset    = uc_off;
    out->payload_bytes     = uc_bytes;
    out->rsa_offset        = 0u;
    out->rsa_bytes         = 0u;
    out->mes_code_offset   = mes_code_off;
    out->mes_code_bytes    = mes_code_sz;
    out->mes_data_offset   = mes_data_off;
    out->mes_data_bytes    = mes_data_sz;
    out->mes_uc_start_addr = mes_start;
    out->hdr_version_major = hdr_maj;
    out->hdr_version_minor = hdr_min;
    out->cp_code_offset    = cp_code_off;
    out->cp_code_bytes     = cp_code_sz;
    out->cp_data_offset    = cp_data_off;
    out->cp_data_bytes     = cp_data_sz;
    out->cp_uc_start_addr  = cp_start;
    for (unsigned c = 0u; c < 13u; ++c) {
        out->psp_comp_offset[c] = psp_off[c];
        out->psp_comp_bytes[c]  = psp_sz[c];
    }
    out->imu_iram_offset   = imu_iram_off;
    out->imu_iram_bytes    = imu_iram_sz;
    out->imu_dram_offset   = imu_dram_off;
    out->imu_dram_bytes    = imu_dram_sz;
    for (unsigned s = 0u; s < 8u; ++s) {
        out->rlc_slice_offset[s] = rlc_off[s];
        out->rlc_slice_bytes[s]  = rlc_sz[s];
    }
    out->ucode_version     = uc_ver;
    out->ip_version        = ip_ver;
    out->crc32             = actual_crc;
    bare_gpu_fw_sha256(data, size, out->sha256);
    out->valid             = true;
    return true;
}

static bool span_overlaps(uint64_t a_off, uint64_t a_sz, uint64_t b_off, uint64_t b_sz)
{
    return a_off < b_off + b_sz && b_off < a_off + a_sz;
}

static bool sec_name_eq(const uint8_t *strtab, size_t str_sz, size_t idx, const char *target)
{
    if (!target || idx >= str_sz)
        return false;
    size_t i = 0u;
    while (idx + i < str_sz) {
        const uint8_t c = strtab[idx + i];
        if ((char)c != target[i])
            return false;
        if (c == 0u)
            return true;
        i++;
    }
    return false;
}

bool bare_gpu_fw_find_elf64_section(const uint8_t *data, size_t size, const char *sec_name,
                                    uint32_t *out_offset, uint32_t *out_bytes)
{
    if (!data || !sec_name || !out_offset || !out_bytes || size < 64u)
        return false;
    if (rd_le32(data) != 0x464C457Fu || data[4u] != 2u || data[5u] != 1u || data[6u] != 1u)
        return false;
    if (rd_le16(data + 52u) != 64u || rd_le16(data + 58u) != 64u)
        return false;
    const uint64_t shoff = rd_le64(data + 40u);
    const uint16_t shnum = rd_le16(data + 60u);
    const uint16_t shstr = rd_le16(data + 62u);
    if (shoff < 64ull || shoff > (uint64_t)size || shstr == 0u || shstr >= shnum)
        return false;
    if ((uint64_t)shnum > ((uint64_t)size - shoff) / 64ull)
        return false;
    const uint64_t sht_bytes = (uint64_t)shnum * 64ull;
    const uint8_t *sht = data + (size_t)shoff;
    const uint8_t *str_sh = sht + (size_t)shstr * 64u;
    if (rd_le32(str_sh + 4u) != 3u) /* SHT_STRTAB */
        return false;
    const uint64_t str_off = rd_le64(str_sh + 24u);
    const uint64_t str_sz  = rd_le64(str_sh + 32u);
    if (str_sz == 0ull || str_off > (uint64_t)size || str_sz > (uint64_t)size - str_off)
        return false;
    if (span_overlaps(str_off, str_sz, 0ull, 64ull) || span_overlaps(str_off, str_sz, shoff, sht_bytes))
        return false;
    if (data[(size_t)str_off] != 0u)
        return false;

    bool found = false;
    uint64_t found_off = 0ull, found_sz = 0ull;
    for (uint16_t i = 1u; i < shnum; ++i) {
        const uint8_t *ent = sht + (size_t)i * 64u;
        const uint32_t name_i = rd_le32(ent + 0u);
        if (!sec_name_eq(data + (size_t)str_off, (size_t)str_sz, (size_t)name_i, sec_name))
            continue;
        if (found || rd_le32(ent + 4u) != 1u) /* Duplicate or non-SHT_PROGBITS */
            return false;
        const uint64_t o = rd_le64(ent + 24u);
        const uint64_t s = rd_le64(ent + 32u);
        if (s == 0ull || o > (uint64_t)size || s > (uint64_t)size - o || o > 0xFFFFFFFFull || s > 0xFFFFFFFFull)
            return false;
        if (span_overlaps(o, s, 0ull, 64ull) || span_overlaps(o, s, shoff, sht_bytes) ||
            span_overlaps(o, s, str_off, str_sz))
            return false;
        found = true;
        found_off = o;
        found_sz = s;
    }
    if (!found)
        return false;
    *out_offset = (uint32_t)found_off;
    *out_bytes  = (uint32_t)found_sz;
    return true;
}

bool bare_gpu_fw_find_elf32_section(const uint8_t *data, size_t size, const char *sec_name,
                                    uint32_t *out_offset, uint32_t *out_bytes)
{
    if (!data || !sec_name || !out_offset || !out_bytes || size < 52u)
        return false;
    if (rd_le32(data) != 0x464C457Fu || data[4u] != 1u || data[5u] != 1u || data[6u] != 1u)
        return false;
    if (rd_le16(data + 40u) != 52u || rd_le16(data + 46u) != 40u)
        return false;
    const uint32_t shoff = rd_le32(data + 32u);
    const uint16_t shnum = rd_le16(data + 48u);
    const uint16_t shstr = rd_le16(data + 50u);
    if (shoff < 52u || (uint64_t)shoff > (uint64_t)size || shstr == 0u || shstr >= shnum)
        return false;
    if ((uint64_t)shnum > ((uint64_t)size - (uint64_t)shoff) / 40ull)
        return false;
    const uint64_t sht_bytes = (uint64_t)shnum * 40ull;
    const uint8_t *sht = data + shoff;
    const uint8_t *str_sh = sht + (size_t)shstr * 40u;
    if (rd_le32(str_sh + 4u) != 3u) /* SHT_STRTAB */
        return false;
    const uint32_t str_off = rd_le32(str_sh + 16u);
    const uint32_t str_sz  = rd_le32(str_sh + 20u);
    if (str_sz == 0u || (uint64_t)str_off > (uint64_t)size || (uint64_t)str_sz > (uint64_t)size - str_off)
        return false;
    if (span_overlaps(str_off, str_sz, 0ull, 52ull) || span_overlaps(str_off, str_sz, shoff, sht_bytes))
        return false;
    if (data[str_off] != 0u)
        return false;

    bool found = false;
    uint32_t found_off = 0u, found_sz = 0u;
    for (uint16_t i = 1u; i < shnum; ++i) {
        const uint8_t *ent = sht + (size_t)i * 40u;
        const uint32_t name_i = rd_le32(ent + 0u);
        if (!sec_name_eq(data + str_off, (size_t)str_sz, (size_t)name_i, sec_name))
            continue;
        if (found || rd_le32(ent + 4u) != 1u)
            return false;
        const uint32_t o = rd_le32(ent + 16u);
        const uint32_t s = rd_le32(ent + 20u);
        if (s == 0u || (uint64_t)o > (uint64_t)size || (uint64_t)s > (uint64_t)size - o)
            return false;
        if (span_overlaps(o, s, 0ull, 52ull) || span_overlaps(o, s, shoff, sht_bytes) ||
            span_overlaps(o, s, str_off, str_sz))
            return false;
        found = true;
        found_off = o;
        found_sz = s;
    }
    if (!found)
        return false;
    *out_offset = found_off;
    *out_bytes  = found_sz;
    return true;
}

typedef struct { uint16_t lo; uint16_t hi; uint8_t fam; } NvGspSigRun;
static const NvGspSigRun NV_GSP_SIG_RUNS[] = {
    {0x1e02u,0x1e04u,1u}, {0x1e07u,0x1e07u,1u}, {0x1e09u,0x1e09u,1u}, {0x1e2du,0x1e2eu,1u},
    {0x1e30u,0x1e30u,1u}, {0x1e35u,0x1e38u,1u}, {0x1e3cu,0x1e3eu,1u}, {0x1e78u,0x1e78u,1u},
    {0x1e81u,0x1e82u,1u}, {0x1e84u,0x1e84u,1u}, {0x1e87u,0x1e87u,1u}, {0x1e89u,0x1e89u,1u},
    {0x1e90u,0x1e91u,1u}, {0x1e93u,0x1e93u,1u}, {0x1eabu,0x1eabu,1u}, {0x1eaeu,0x1eaeu,1u},
    {0x1eb0u,0x1eb1u,1u}, {0x1eb4u,0x1eb6u,1u}, {0x1eb8u,0x1ebau,1u}, {0x1ebeu,0x1ebeu,1u},
    {0x1ec2u,0x1ec2u,1u}, {0x1ec7u,0x1ec7u,1u}, {0x1ed0u,0x1ed1u,1u}, {0x1ed3u,0x1ed3u,1u},
    {0x1ef5u,0x1ef5u,1u}, {0x1f02u,0x1f04u,1u}, {0x1f06u,0x1f0bu,1u}, {0x1f10u,0x1f12u,1u},
    {0x1f14u,0x1f15u,1u}, {0x1f2eu,0x1f2eu,1u}, {0x1f36u,0x1f36u,1u}, {0x1f42u,0x1f42u,1u},
    {0x1f47u,0x1f47u,1u}, {0x1f50u,0x1f51u,1u}, {0x1f54u,0x1f55u,1u}, {0x1f76u,0x1f76u,1u},
    {0x1f81u,0x1f83u,2u}, {0x1f91u,0x1f92u,2u}, {0x1f94u,0x1f99u,2u}, {0x1f9cu,0x1f9du,2u},
    {0x1f9fu,0x1fa1u,2u}, {0x1faeu,0x1faeu,2u}, {0x1fb0u,0x1fb2u,2u}, {0x1fb6u,0x1fbcu,2u},
    {0x1fbfu,0x1fbfu,2u}, {0x1fd9u,0x1fd9u,2u}, {0x1fddu,0x1fddu,2u}, {0x1ff0u,0x1ff0u,2u},
    {0x1ff2u,0x1ff2u,2u}, {0x1ff9u,0x1ff9u,2u}, {0x2080u,0x2082u,3u}, {0x20b0u,0x20b9u,3u},
    {0x20bbu,0x20bbu,3u}, {0x20bdu,0x20c0u,3u}, {0x20c2u,0x20c2u,3u}, {0x20f0u,0x20f3u,3u},
    {0x20f5u,0x20f6u,3u}, {0x20fdu,0x20ffu,3u}, {0x2182u,0x2184u,2u}, {0x2186u,0x2189u,2u},
    {0x2191u,0x2192u,2u}, {0x21aeu,0x21aeu,2u}, {0x21bfu,0x21bfu,2u}, {0x21c2u,0x21c4u,2u},
    {0x21d1u,0x21d1u,2u}, {0x2200u,0x2200u,4u}, {0x2203u,0x2208u,4u}, {0x220au,0x220au,4u},
    {0x220du,0x220du,4u}, {0x2216u,0x2216u,4u}, {0x222bu,0x222bu,4u}, {0x222fu,0x2233u,4u},
    {0x2235u,0x2238u,4u}, {0x223fu,0x223fu,4u}, {0x2414u,0x2414u,4u}, {0x2420u,0x2420u,4u},
    {0x2438u,0x2438u,4u}, {0x2460u,0x2460u,4u}, {0x2480u,0x2480u,4u}, {0x2482u,0x2484u,4u},
    {0x2486u,0x248au,4u}, {0x248cu,0x248eu,4u}, {0x249cu,0x249du,4u}, {0x249fu,0x24a0u,4u},
    {0x24a4u,0x24a4u,4u}, {0x24acu,0x24adu,4u}, {0x24afu,0x24b1u,4u}, {0x24b6u,0x24bbu,4u},
    {0x24bfu,0x24c0u,4u}, {0x24c7u,0x24c9u,4u}, {0x24dcu,0x24ddu,4u}, {0x24dfu,0x24e0u,4u},
    {0x24fau,0x24fau,4u}, {0x2501u,0x2501u,4u}, {0x2503u,0x2505u,4u}, {0x2507u,0x2509u,4u},
    {0x2520u,0x2521u,4u}, {0x2523u,0x2523u,4u}, {0x252fu,0x252fu,4u}, {0x2531u,0x2531u,4u},
    {0x2544u,0x2544u,4u}, {0x2560u,0x2561u,4u}, {0x2563u,0x2563u,4u}, {0x2571u,0x2571u,4u},
    {0x2582u,0x2584u,4u}, {0x25a0u,0x25a0u,4u}, {0x25a2u,0x25a7u,4u}, {0x25a9u,0x25adu,4u},
    {0x25afu,0x25b0u,4u}, {0x25b2u,0x25b2u,4u}, {0x25b5u,0x25b6u,4u}, {0x25b8u,0x25bdu,4u},
    {0x25e0u,0x25e0u,4u}, {0x25e2u,0x25e2u,4u}, {0x25e5u,0x25e5u,4u}, {0x25ecu,0x25edu,4u},
    {0x25f9u,0x25fbu,4u}, {0x2681u,0x2682u,5u}, {0x2684u,0x2685u,5u}, {0x2687u,0x2687u,5u},
    {0x2689u,0x2689u,5u}, {0x26afu,0x26afu,5u}, {0x26b1u,0x26b3u,5u}, {0x26b5u,0x26b5u,5u},
    {0x26b7u,0x26bbu,5u}, {0x26f5u,0x26f5u,5u}, {0x2702u,0x2705u,5u}, {0x2709u,0x2709u,5u},
    {0x2717u,0x2717u,5u}, {0x2730u,0x2730u,5u}, {0x2757u,0x2757u,5u}, {0x2770u,0x2770u,5u},
    {0x2782u,0x2783u,5u}, {0x2785u,0x2786u,5u}, {0x2788u,0x2788u,5u}, {0x27a0u,0x27a0u,5u},
    {0x27b0u,0x27b2u,5u}, {0x27b6u,0x27b8u,5u}, {0x27bau,0x27bbu,5u}, {0x27e0u,0x27e0u,5u},
    {0x27fau,0x27fbu,5u}, {0x2803u,0x2803u,5u}, {0x2805u,0x2805u,5u}, {0x2808u,0x2808u,5u},
    {0x2820u,0x2820u,5u}, {0x2822u,0x2822u,5u}, {0x2838u,0x2838u,5u}, {0x2860u,0x2860u,5u},
    {0x2878u,0x2878u,5u}, {0x2882u,0x2882u,5u}, {0x28a0u,0x28a1u,5u}, {0x28a3u,0x28a3u,5u},
    {0x28b0u,0x28b0u,5u}, {0x28b8u,0x28bbu,5u}, {0x28e0u,0x28e1u,5u}, {0x28e3u,0x28e3u,5u},
    {0x28f8u,0x28f8u,5u}, {0x2900u,0x2901u,6u}, {0x2909u,0x290au,6u}, {0x2920u,0x2920u,6u},
    {0x2924u,0x2925u,6u}, {0x293du,0x293du,6u}, {0x2940u,0x2941u,6u}, {0x297eu,0x297eu,6u},
    {0x2980u,0x2980u,6u}, {0x29bbu,0x29bcu,6u}, {0x29c0u,0x29c0u,6u}, {0x29f1u,0x29f1u,6u},
    {0x2b85u,0x2b85u,7u}, {0x2b87u,0x2b87u,7u}, {0x2b8cu,0x2b8cu,7u}, {0x2bb1u,0x2bb5u,7u},
    {0x2bb9u,0x2bb9u,7u}, {0x2bbcu,0x2bbdu,7u}, {0x2c02u,0x2c02u,7u}, {0x2c05u,0x2c05u,7u},
    {0x2c09u,0x2c09u,7u}, {0x2c18u,0x2c19u,7u}, {0x2c31u,0x2c31u,7u}, {0x2c33u,0x2c34u,7u},
    {0x2c38u,0x2c3bu,7u}, {0x2c58u,0x2c59u,7u}, {0x2c77u,0x2c77u,7u}, {0x2c79u,0x2c79u,7u},
    {0x2d04u,0x2d05u,7u}, {0x2d18u,0x2d19u,7u}, {0x2d30u,0x2d30u,7u}, {0x2d39u,0x2d39u,7u},
    {0x2d58u,0x2d59u,7u}, {0x2d79u,0x2d79u,7u}, {0x2d83u,0x2d83u,7u}, {0x2d98u,0x2d98u,7u},
    {0x2db8u,0x2db9u,7u}, {0x2dd8u,0x2dd8u,7u}, {0x2df9u,0x2df9u,7u}, {0x2e02u,0x2e03u,7u},
    {0x2e06u,0x2e06u,7u}, {0x2e12u,0x2e13u,7u}, {0x2e2au,0x2e2au,7u}, {0x2f02u,0x2f02u,7u},
    {0x2f04u,0x2f04u,7u}, {0x2f06u,0x2f06u,7u}, {0x2f18u,0x2f18u,7u}, {0x2f38u,0x2f38u,7u},
    {0x2f58u,0x2f58u,7u}, {0x3180u,0x3180u,6u}, {0x3182u,0x3184u,6u}, {0x31a1u,0x31a1u,6u},
    {0x31c0u,0x31c0u,6u}, {0x31c2u,0x31c3u,6u}, {0x31feu,0x31feu,6u}, {0x3200u,0x3200u,6u},
    {0x3224u,0x3224u,6u}, {0x323eu,0x323eu,6u},
};

const char *bare_gpu_fw_nv_gsp_sig_section(uint16_t pci_device)
{
    /* Exact zero-gap R570+ GSP ELF signature family lookup (rejects Hopper, Audio/USB & gaps). */
    static const char *const SIG_NAMES[8] = {
        NULL,
        ".fwsignature_tu10x",
        ".fwsignature_tu11x",
        ".fwsignature_ga100",
        ".fwsignature_ga10x",
        ".fwsignature_ad10x",
        ".fwsignature_gb10x",
        ".fwsignature_gb20x",
    };
    size_t lo = 0u, hi = sizeof(NV_GSP_SIG_RUNS) / sizeof(NV_GSP_SIG_RUNS[0]);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        if (pci_device < NV_GSP_SIG_RUNS[mid].lo)
            hi = mid;
        else if (pci_device > NV_GSP_SIG_RUNS[mid].hi)
            lo = mid + 1u;
        else {
            const uint8_t fam = NV_GSP_SIG_RUNS[mid].fam;
            return (fam < 8u) ? SIG_NAMES[fam] : NULL;
        }
    }
    return NULL;
}

bool bare_gpu_fw_parse_nv_hs(const uint8_t *data, size_t size, BareGpuNvHsInfo *out)
{
    /* Linux drivers/gpu/drm/nouveau/include/nvfw/hs.h: nvfw_bin_hdr + nvfw_hs_header_v2 + nvfw_hs_load_header_v2 */
    if (!data || !out || size < 136u)
        return false;
    if (rd_le32(data + 0u) != 0x000010DEu || rd_le32(data + 4u) != 1u)
        return false;
    const uint32_t hdr_off   = rd_le32(data + 12u);
    const uint32_t data_off  = rd_le32(data + 16u);
    const uint32_t data_size = rd_le32(data + 20u);
    if (hdr_off < 24u || hdr_off + 36u > data_off || (uint64_t)data_off + (uint64_t)data_size != (uint64_t)size)
        return false;

    const uint32_t sig_prod_off = rd_le32(data + hdr_off + 0u);
    const uint32_t sig_prod_sz  = rd_le32(data + hdr_off + 4u);
    const uint32_t patch_loc    = rd_le32(data + hdr_off + 8u);
    const uint32_t num_sig_off  = rd_le32(data + hdr_off + 24u);
    const uint32_t lhdr_off     = rd_le32(data + hdr_off + 28u);
    const uint32_t lhdr_sz      = rd_le32(data + hdr_off + 32u);
    if (sig_prod_sz == 0u || (sig_prod_sz & 3u) != 0u || (uint64_t)sig_prod_off + sig_prod_sz > data_off)
        return false;
    if ((uint64_t)patch_loc + 4ull > data_off || (uint64_t)num_sig_off + 4ull > data_off)
        return false;
    if (lhdr_sz < 36u || (uint64_t)lhdr_off + lhdr_sz > data_off)
        return false;

    const uint32_t num_sig = rd_le32(data + num_sig_off);
    if (num_sig == 0u || (sig_prod_sz % num_sig) != 0u)
        return false;
    const uint32_t single_sig = sig_prod_sz / num_sig;
    if (single_sig == 0u || (single_sig & 3u) != 0u)
        return false;

    const uint32_t nonsec_off = rd_le32(data + lhdr_off + 0u);
    const uint32_t nonsec_sz  = rd_le32(data + lhdr_off + 4u);
    const uint32_t dmem_off   = rd_le32(data + lhdr_off + 8u);
    const uint32_t dmem_sz    = rd_le32(data + lhdr_off + 12u);
    const uint32_t num_apps   = rd_le32(data + lhdr_off + 16u);
    const uint32_t sec_off    = rd_le32(data + lhdr_off + 20u);
    const uint32_t sec_sz     = rd_le32(data + lhdr_off + 24u);
    if (num_apps == 0u || nonsec_sz == 0u || (nonsec_sz & 255u) != 0u || (nonsec_off & 255u) != 0u)
        return false;
    if (sec_sz == 0u || (sec_sz & 255u) != 0u || (sec_off & 255u) != 0u)
        return false;
    if (dmem_sz == 0u || (dmem_sz & 3u) != 0u)
        return false;
    if ((uint64_t)nonsec_off + nonsec_sz > data_size ||
        (uint64_t)sec_off + sec_sz > data_size ||
        (uint64_t)dmem_off + dmem_sz > data_size)
        return false;
    if ((uint64_t)nonsec_off + nonsec_sz > dmem_off || (uint64_t)sec_off + sec_sz > dmem_off)
        return false;

    const uint32_t patch_loc_val = rd_le32(data + patch_loc);
    if (patch_loc_val < dmem_off)
        return false;
    const uint32_t patch_dmem_off = patch_loc_val - dmem_off;
    if ((patch_dmem_off & 3u) != 0u || (uint64_t)patch_dmem_off + single_sig > dmem_sz)
        return false;

    out->payload_offset  = data_off;
    out->payload_bytes   = data_size;
    out->nonsec_off      = nonsec_off;
    out->nonsec_bytes    = nonsec_sz;
    out->sec_off         = sec_off;
    out->sec_bytes       = sec_sz;
    out->dmem_off        = dmem_off;
    out->dmem_bytes      = dmem_sz;
    out->sig_prod_offset = sig_prod_off;
    out->sig_prod_bytes  = single_sig;
    out->patch_dmem_off  = patch_dmem_off;
    out->sig_count       = num_sig;
    return true;
}

bool bare_gpu_fw_parse_nv_bl(const uint8_t *data, size_t size, BareGpuNvBlInfo *out)
{
    /* Exact R570.144 RM_RISCV_UCODE_DESC (src/nvidia/arch/nvalloc/common/inc/rmRiscvUcode.h):
     *   +0  version (4 = Turing, 5 = Ampere/Ada/Blackwell)
     *   +28 appVersion
     *   +32 manifestOffset,   +36 manifestSize
     *   +40 monitorDataOffset,+44 monitorDataSize
     *   +48 monitorCodeOffset,+52 monitorCodeSize
     *   +56 bIsMonitorEnabled */
    if (!data || !out || size < 84u)
        return false;
    if (rd_le32(data + 0u) != 0x000010DEu || rd_le32(data + 4u) != 1u)
        return false;
    const uint32_t hdr_off   = rd_le32(data + 12u);
    const uint32_t data_off  = rd_le32(data + 16u);
    const uint32_t data_size = rd_le32(data + 20u);
    if (hdr_off < 24u || hdr_off + 60u > data_off || data_size == 0u || (data_size & 3u) != 0u ||
        (uint64_t)data_off + (uint64_t)data_size != (uint64_t)size)
        return false;

    const uint32_t desc_ver     = rd_le32(data + hdr_off + 0u);
    const uint32_t app_ver      = rd_le32(data + hdr_off + 28u);
    const uint32_t manifest_off = rd_le32(data + hdr_off + 32u);
    const uint32_t manifest_sz  = rd_le32(data + hdr_off + 36u);
    const uint32_t data_m_off   = rd_le32(data + hdr_off + 40u);
    const uint32_t data_m_sz    = rd_le32(data + hdr_off + 44u);
    const uint32_t code_m_off   = rd_le32(data + hdr_off + 48u);
    const uint32_t code_m_sz    = rd_le32(data + hdr_off + 52u);
    const uint32_t has_monitor  = rd_le32(data + hdr_off + 56u);

    if (desc_ver != 4u && desc_ver != 5u)
        return false;
    if (desc_ver == 4u && has_monitor != 0u)
        return false;
    if ((uint64_t)manifest_off + manifest_sz > data_size ||
        (uint64_t)data_m_off   + data_m_sz   > data_size ||
        (uint64_t)code_m_off   + code_m_sz   > data_size)
        return false;

    out->payload_offset  = data_off;
    out->payload_bytes   = data_size;
    out->desc_version    = desc_ver;
    out->app_version     = app_ver;
    out->code_offset     = code_m_off;
    out->data_offset     = data_m_off;
    out->manifest_offset = manifest_off;
    return true;
}

bool bare_gpu_fw_parse_nv_flcn_bl(const uint8_t *data, size_t size, BareGpuNvFlcnBlInfo *out)
{
    /* Linux Nouveau nvfw_bin_hdr (0x10de or legacy 0x3b1d14f0) + nvfw_bl_desc (acr/bl.bin, fecs_bl.bin, gpccs_bl.bin). */
    if (!data || !out || size < 64u)
        return false;
    const uint32_t magic     = rd_le32(data + 0u);
    const uint32_t ver       = rd_le32(data + 4u);
    const uint32_t hdr_off   = rd_le32(data + 12u);
    const uint32_t data_off  = rd_le32(data + 16u);
    const uint32_t data_size = rd_le32(data + 20u);
    if ((magic != 0x000010DEu && magic != 0x3B1D14F0u) || ver != 1u)
        return false;
    if (hdr_off < 24u || (uint64_t)hdr_off + 24ull > data_off || data_size == 0u ||
        (data_size & 3u) != 0u || (uint64_t)data_off + (uint64_t)data_size != (uint64_t)size)
        return false;
    const uint32_t start_tag     = rd_le32(data + hdr_off + 0u);
    const uint32_t dmem_load_off = rd_le32(data + hdr_off + 4u);
    const uint32_t code_off      = rd_le32(data + hdr_off + 8u);
    const uint32_t code_size     = rd_le32(data + hdr_off + 12u);
    const uint32_t bl_data_off   = rd_le32(data + hdr_off + 16u);
    const uint32_t bl_data_size  = rd_le32(data + hdr_off + 20u);
    if (code_size == 0u || (code_size & 255u) != 0u || (uint64_t)code_off + code_size > data_size ||
        (uint64_t)bl_data_off + bl_data_size > data_size)
        return false;
    out->start_tag      = start_tag;
    out->dmem_load_off  = dmem_load_off;
    out->code_off       = code_off;
    out->code_size      = code_size;
    out->data_off       = bl_data_off;
    out->data_size      = bl_data_size;
    out->payload_offset = data_off;
    out->payload_bytes  = data_size;
    return true;
}

bool bare_gpu_fw_parse_nv_acr_hs(const uint8_t *data, size_t size, BareGpuNvHsInfo *out)
{
    /* Linux Nouveau nvkm/falcon/fw.c:nvkm_falcon_fw_ctor_hs (nvfw_hs_header v1):
     *   - gm200/gm206/gp100: magic=0x3b1d14f0, patch_loc is direct image offset
     *   - gp102/gp104/gp106/gp107/gp108/gv100: magic=0x000010de, patch_loc points to u32 image offset */
    if (!data || !out || size < 160u)
        return false;
    const uint32_t magic     = rd_le32(data + 0u);
    const uint32_t ver       = rd_le32(data + 4u);
    const uint32_t hdr_off   = rd_le32(data + 12u);
    const uint32_t data_off  = rd_le32(data + 16u);
    const uint32_t data_size = rd_le32(data + 20u);
    if ((magic != 0x000010DEu && magic != 0x3B1D14F0u) || ver != 1u)
        return false;
    if (hdr_off < 24u || (uint64_t)hdr_off + 32ull > data_off || data_size == 0u ||
        (data_size & 3u) != 0u || (uint64_t)data_off + (uint64_t)data_size != (uint64_t)size)
        return false;

    const uint32_t sig_prod_off = rd_le32(data + hdr_off + 8u);
    const uint32_t sig_prod_sz  = rd_le32(data + hdr_off + 12u);
    const uint32_t patch_field  = rd_le32(data + hdr_off + 16u);
    const uint32_t lhdr_off     = rd_le32(data + hdr_off + 24u);
    const uint32_t lhdr_sz      = rd_le32(data + hdr_off + 28u);
    if (sig_prod_sz != 16u || (uint64_t)sig_prod_off + sig_prod_sz > data_off)
        return false;
    if (lhdr_sz < 36u || (uint64_t)lhdr_off + lhdr_sz > data_off)
        return false;

    const uint32_t nonsec_off = rd_le32(data + lhdr_off + 0u);
    const uint32_t nonsec_sz  = rd_le32(data + lhdr_off + 4u);
    const uint32_t dmem_off   = rd_le32(data + lhdr_off + 8u);
    const uint32_t dmem_sz    = rd_le32(data + lhdr_off + 12u);
    const uint32_t num_apps   = rd_le32(data + lhdr_off + 16u);
    const uint32_t sec_off    = rd_le32(data + lhdr_off + 20u);
    const uint32_t sec_sz     = rd_le32(data + lhdr_off + 24u);
    if (num_apps == 0u || nonsec_sz == 0u || (nonsec_sz & 255u) != 0u || (nonsec_off & 255u) != 0u ||
        sec_sz == 0u || (sec_sz & 255u) != 0u || (sec_off & 255u) != 0u ||
        dmem_sz == 0u || (dmem_sz & 3u) != 0u ||
        (uint64_t)nonsec_off + nonsec_sz > data_size ||
        (uint64_t)sec_off + sec_sz > data_size ||
        (uint64_t)dmem_off + dmem_sz > data_size ||
        (uint64_t)nonsec_off + nonsec_sz > dmem_off ||
        (uint64_t)sec_off + sec_sz > dmem_off)
        return false;

    uint32_t patch_loc_val = 0u;
    if (magic == 0x3B1D14F0u) {
        patch_loc_val = patch_field;
    } else {
        if ((uint64_t)patch_field + 4ull > data_off)
            return false;
        patch_loc_val = rd_le32(data + patch_field);
    }
    if (patch_loc_val < dmem_off)
        return false;
    const uint32_t patch_dmem_off = patch_loc_val - dmem_off;
    if ((patch_dmem_off & 3u) != 0u || (uint64_t)patch_dmem_off + sig_prod_sz > dmem_sz)
        return false;

    out->payload_offset  = data_off;
    out->payload_bytes   = data_size;
    out->nonsec_off      = nonsec_off;
    out->nonsec_bytes    = nonsec_sz;
    out->sec_off         = sec_off;
    out->sec_bytes       = sec_sz;
    out->dmem_off        = dmem_off;
    out->dmem_bytes      = dmem_sz;
    out->sig_prod_offset = sig_prod_off;
    out->sig_prod_bytes  = sig_prod_sz;
    out->patch_dmem_off  = patch_dmem_off;
    out->sig_count       = 1u;
    return true;
}

bool bare_gpu_fw_parse_nv_ls_desc(const uint8_t *data, size_t size, BareGpuNvLsDescInfo *out)
{
    /* Linux v6.14 drivers/gpu/drm/nouveau/include/nvfw/ls.h struct nvfw_ls_desc_v1 (656 B) */
    if (!data || !out || size < 132u || size > 4096u)
        return false;
    const uint32_t dsz = rd_le32(data + 0x00u);
    const uint32_t isz = rd_le32(data + 0x04u);
    if (dsz != (uint32_t)size || isz < 1024u || isz > 524288u)
        return false;
    const uint32_t bl_sz   = rd_le32(data + 0x54u);
    const uint32_t bl_imem = rd_le32(data + 0x58u);
    const uint32_t app_off = rd_le32(data + 0x60u);
    const uint32_t app_sz  = rd_le32(data + 0x64u);
    const uint32_t rc_off  = rd_le32(data + 0x74u);
    const uint32_t rc_sz   = rd_le32(data + 0x78u);
    const uint32_t rd_off  = rd_le32(data + 0x7Cu);
    const uint32_t rd_sz   = rd_le32(data + 0x80u);
    const uint32_t bl_al = (bl_sz + 255u) & ~255u;
    if (bl_sz == 0u || app_sz == 0u || rc_sz == 0u || rd_sz == 0u ||
        app_off < bl_al || (uint64_t)app_off + (uint64_t)app_sz > 524288ull ||
        (uint64_t)rc_off + (uint64_t)rc_sz > (uint64_t)app_sz ||
        (uint64_t)rd_off + (uint64_t)rd_sz > (uint64_t)app_sz)
        return false;
    out->descriptor_size          = dsz;
    out->image_size               = isz;
    out->bootloader_start_offset  = rd_le32(data + 0x50u);
    out->bootloader_size          = bl_sz;
    out->bootloader_imem_offset   = bl_imem;
    out->bootloader_entry_point   = rd_le32(data + 0x5Cu);
    out->app_start_offset         = app_off;
    out->app_size                 = app_sz;
    out->app_imem_offset          = rd_le32(data + 0x68u);
    out->app_imem_entry           = rd_le32(data + 0x6Cu);
    out->app_dmem_offset          = rd_le32(data + 0x70u);
    out->app_resident_code_offset = rc_off;
    out->app_resident_code_size   = rc_sz;
    out->app_resident_data_offset = rd_off;
    out->app_resident_data_size   = rd_sz;
    return true;
}

bool bare_gpu_fw_parse_nvidia(BareGpuFwKind kind, const uint8_t *data, size_t size, BareGpuFwParsed *out)
{
    if (!data || !out || size < 24u)
        return false;
    const bool gr_table = kind >= BARE_GPU_FW_NV_GR_NONCTX && kind <= BARE_GPU_FW_NV_GR_METHOD_INIT;
    if (gr_table || (kind >= BARE_GPU_FW_NV_FECS_BL && kind <= BARE_GPU_FW_NV_ACR_UNLOAD)) {
        /* Official linux-firmware / MIT Nouveau Kepler..Volta GR, SEC2 RTOS & ACR Falcon blobs */
        bool sz_ok = false;
        uint32_t pay_off = 0u, pay_sz = (uint32_t)size, tag = 0x46454353u;
        if (gr_table) {
            static const uint32_t lengths[] = {2496, 6000, 7680, 12288};
            if (size != lengths[kind - BARE_GPU_FW_NV_GR_NONCTX])
                return false;
            uint8_t digest[32];
            bare_gpu_fw_sha256(data, size, digest);
            if (!bare_gpu_fw_verify_chip_digest(kind, BARE_GPU_NV_PASCAL, BARE_GPU_FW_CHIP_NV_GP107, digest, true))
                return false;
            sz_ok = true;
            tag = 0x47525442u; /* GR table */
        } else if (kind == BARE_GPU_FW_NV_FECS_BL || kind == BARE_GPU_FW_NV_GPCCS_BL) {
            sz_ok = (size >= 256u && size <= 4096u && (size & 3u) == 0u);
        } else if (kind == BARE_GPU_FW_NV_FECS_INST || kind == BARE_GPU_FW_NV_GPCCS_INST) {
            sz_ok = (size >= 1024u && size <= 131072u);
        } else if (kind == BARE_GPU_FW_NV_FECS_DATA) {
            sz_ok = (size >= 256u && size <= 65536u && (size & 3u) == 0u);
        } else if (kind == BARE_GPU_FW_NV_GPCCS_DATA) {
            sz_ok = (size >= 64u && size <= 65536u && (size & 3u) == 0u);
        } else if (kind == BARE_GPU_FW_NV_FECS_SIG || kind == BARE_GPU_FW_NV_GPCCS_SIG ||
                   kind == BARE_GPU_FW_NV_SEC2_SIG) {
            sz_ok = (size == 76u || size == 192u);
        } else if (kind == BARE_GPU_FW_NV_SEC2_DESC) {
            BareGpuNvLsDescInfo di;
            if (bare_gpu_fw_parse_nv_ls_desc(data, size, &di)) {
                sz_ok = true; tag = 0x53454344u; /* "SECD" */
            }
        } else if (kind == BARE_GPU_FW_NV_SEC2_IMAGE) {
            sz_ok = (size >= 1024u && size <= 262144u && (size & 3u) == 0u);
            tag = 0x53454349u; /* "SECI" */
        } else if (kind == BARE_GPU_FW_NV_GRCTX_CSDATA) {
            if (size >= 28u && size <= 65536u && (size & 3u) == 0u &&
                rd_le32(data + 0u) == 0x54445343u && rd_le32(data + 4u) == 1u) {
                uint64_t total_w = 0ull;
                for (unsigned p = 0u; p < 5u; ++p)
                    total_w += rd_le32(data + 8u + p * 4u);
                sz_ok = (total_w > 0ull && 28ull + total_w * 4ull == (uint64_t)size);
            }
            tag = 0x54445343u; /* "CSDT" */
        } else if (kind == BARE_GPU_FW_NV_ACR_BL || kind == BARE_GPU_FW_NV_ACR_UNLOAD_BL) {
            BareGpuNvFlcnBlInfo bi;
            if (bare_gpu_fw_parse_nv_flcn_bl(data, size, &bi)) {
                sz_ok = true; pay_off = bi.payload_offset; pay_sz = bi.payload_bytes;
                tag = 0x41435242u; /* "ACRB" */
            }
        } else if (kind == BARE_GPU_FW_NV_ACR_LOAD || kind == BARE_GPU_FW_NV_ACR_UNLOAD) {
            BareGpuNvHsInfo hi;
            if (bare_gpu_fw_parse_nv_acr_hs(data, size, &hi)) {
                sz_ok = true; pay_off = hi.payload_offset; pay_sz = hi.payload_bytes;
                tag = 0x4143524Cu; /* "ACRL" */
            }
        }
        if (!sz_ok)
            return false;
        out->kind           = kind;
        out->image          = data;
        out->image_bytes    = size;
        out->payload_offset = pay_off;
        out->payload_bytes  = pay_sz;
        out->rsa_offset     = 0u;
        out->rsa_bytes      = 0u;
        out->ucode_version  = 1u;
        out->ip_version     = tag;
        out->crc32          = bare_gpu_fw_crc32(data, size);
        bare_gpu_fw_sha256(data, size, out->sha256);
        out->valid          = true;
        return true;
    }
    if (kind != BARE_GPU_FW_NV_BOOTER_LOAD && kind != BARE_GPU_FW_NV_BOOTLOADER &&
        kind != BARE_GPU_FW_NV_GSP)
        return false;

    const uint32_t magic     = rd_le32(data + 0x00u);

    /* Real NVIDIA R570+ linux-firmware gsp-*.bin images are ELF64 little-endian RISC-V
     * containers (EM_RISCV = 0xF3) carrying .fwimage + .fwsignature_<family>. */
    if (kind == BARE_GPU_FW_NV_GSP && size >= 64u && magic == 0x464C457Fu) {
        const uint16_t e_machine = rd_le16(data + 18u);
        uint32_t fw_off = 0u, fw_sz = 0u;
        if (e_machine != 0x00F3u || !bare_gpu_fw_find_elf64_section(data, size, ".fwimage", &fw_off, &fw_sz))
            return false;
        out->kind           = kind;
        out->image          = data;
        out->image_bytes    = size;
        out->payload_offset = fw_off;
        out->payload_bytes  = fw_sz;
        out->rsa_offset     = 0u;
        out->rsa_bytes      = 0u;
        out->ucode_version  = 1u;
        out->ip_version     = e_machine;
        out->crc32          = 0u;
        bare_gpu_fw_sha256(data, size, out->sha256);
        out->valid          = true;
        return true;
    }
    if (kind == BARE_GPU_FW_NV_BOOTER_LOAD && size >= 52u && magic == 0x464C457Fu) {
        uint32_t im_off = 0u, im_sz = 0u, hs_off = 0u, hs_sz = 0u, sg_off = 0u, sg_sz = 0u;
        if (!bare_gpu_fw_find_elf32_section(data, size, "image", &im_off, &im_sz) ||
            !bare_gpu_fw_find_elf32_section(data, size, "hash", &hs_off, &hs_sz) ||
            !bare_gpu_fw_find_elf32_section(data, size, "signature", &sg_off, &sg_sz))
            return false;
        out->kind           = kind;
        out->image          = data;
        out->image_bytes    = size;
        out->payload_offset = im_off;
        out->payload_bytes  = im_sz;
        out->rsa_offset     = 0u;
        out->rsa_bytes      = 0u;
        out->ucode_version  = 1u;
        out->ip_version     = 0x464C4532u; /* ELF32 FMC */
        out->crc32          = bare_gpu_fw_crc32(data, size);
        bare_gpu_fw_sha256(data, size, out->sha256);
        out->valid          = true;
        return true;
    }

    const uint32_t ver       = rd_le32(data + 0x04u);
    const uint32_t bin_size  = rd_le32(data + 0x08u);
    const uint32_t hdr_off   = rd_le32(data + 0x0Cu);
    const uint32_t data_off  = rd_le32(data + 0x10u);
    const uint32_t data_size = rd_le32(data + 0x14u);

    if (magic != 0x000010DEu || ver != 1u)
        return false;
    if (hdr_off < 24u || hdr_off >= data_off)
        return false;
    if (data_size == 0u || (data_size & 3u) != 0u)
        return false;
    if ((uint64_t)data_off + (uint64_t)data_size != (uint64_t)size)
        return false;
    if (bin_size < data_size || bin_size > (uint32_t)size + 256u)
        return false;

    out->kind           = kind;
    out->image          = data;
    out->image_bytes    = size;
    out->payload_offset = data_off;
    out->payload_bytes  = data_size;
    out->rsa_offset     = 0u;
    out->rsa_bytes      = 0u;
    out->ucode_version  = ver;
    out->ip_version     = magic;
    out->crc32          = bare_gpu_fw_crc32(data + data_off, data_size);
    bare_gpu_fw_sha256(data, size, out->sha256);
    out->valid          = true;
    return true;
}

bool bare_gpu_fw_parse_intel_guc(const uint8_t *data, size_t size, BareGpuFwParsed *out)
{
    /* Linux drivers/gpu/drm/i915/gt/uc/intel_uc_fw_abi.h struct uc_css_header:
     *   0x00 module_type (6 = CSS)
     *   0x04 header_len_dw (0xA1 = 644B RSA-2048 [TGL/Xe-LP], 0xE1 = 900B RSA-3072 [DG2/BMG/PTL])
     *   0x08 header_version (major in [31:16] >= 1)
     *   0x0C module_id (0 on modern GuC, 1 on legacy)
     *   0x10 module_vendor (0x8086)
     *   0x18 size_dw (total dwords incl. key_size_dw + exponent_size_dw)
     *   0x1C key_size_dw (64 RSA-2048, 96 RSA-3072)
     *   0x20 modulus_size_dw (64 RSA-2048, 96 RSA-3072)
     *   0x24 exponent_size_dw (1)
     *   0x40 sw_version */
    if (!data || !out || size < 644u)
        return false;

    const uint32_t mod_type = rd_le32(data + 0x00u);
    const uint32_t hdr_dw   = rd_le32(data + 0x04u);
    const uint32_t hdr_ver  = rd_le32(data + 0x08u);
    const uint32_t mod_id   = rd_le32(data + 0x0Cu);
    const uint32_t vendor   = rd_le32(data + 0x10u);
    const uint32_t size_dw  = rd_le32(data + 0x18u);
    const uint32_t key_dw   = rd_le32(data + 0x1Cu);
    const uint32_t mod_dw   = rd_le32(data + 0x20u);
    const uint32_t exp_dw   = rd_le32(data + 0x24u);

    if (mod_type != 6u || vendor != 0x8086u || mod_id > 1u || (hdr_ver >> 16) == 0u)
        return false;
    if (!((hdr_dw == 0xA1u && key_dw == 64u && mod_dw == 64u) ||
          (hdr_dw == 0xE1u && key_dw == 96u && mod_dw == 96u)))
        return false;
    if (exp_dw != 1u || size_dw <= hdr_dw + key_dw + exp_dw)
        return false;
    /* Per Linux v6.14 xe_uc_fw.c:400-424 & xe_uc_fw_abi.h:
     *   [0 .. 128):                uc_css_header (32 dwords)
     *   [128 .. 128 + ucode_size): uCode payload (size_dw - header_size_dw) * 4
     *   [rsa_offset .. +rsa_size): RSA key (key_size_dw * 4: 256B RSA-2048 or 384B RSA-3072) */
    const uint32_t css_bytes = (hdr_dw - key_dw - mod_dw - exp_dw) * 4u;
    if (css_bytes != 128u)
        return false;
    const uint64_t expected_bytes = (uint64_t)(size_dw - mod_dw - exp_dw) * 4ull;
    if (expected_bytes != (uint64_t)size)
        return false;
    const uint32_t ucode_bytes = (size_dw - hdr_dw) * 4u;
    const uint32_t rsa_bytes   = key_dw * 4u;
    const uint32_t rsa_offset  = css_bytes + ucode_bytes;
    if (ucode_bytes == 0u || (uint64_t)rsa_offset + (uint64_t)rsa_bytes != (uint64_t)size)
        return false;

    out->kind           = BARE_GPU_FW_INTEL_GUC;
    out->image          = data;
    out->image_bytes    = size;
    out->payload_offset = css_bytes;
    out->payload_bytes  = ucode_bytes;
    out->rsa_offset     = rsa_offset;
    out->rsa_bytes      = rsa_bytes;
    out->ucode_version  = rd_le32(data + 0x40u);
    out->ip_version     = hdr_ver;
    out->crc32          = bare_gpu_fw_crc32(data + css_bytes, ucode_bytes);
    bare_gpu_fw_sha256(data, size, out->sha256);
    out->valid          = true;
    return true;
}

size_t bare_gpu_fw_bundle_bytes(const BareGpuFwBundleHeader *hdr)
{
    if (!hdr || hdr->magic != BARE_GPU_FW_BUNDLE_MAGIC ||
        hdr->version != BARE_GPU_FW_BUNDLE_VERSION ||
        hdr->entry_count == 0u || hdr->entry_count > BARE_GPU_FW_BUNDLE_MAX_ENTRIES)
        return 0;
    const size_t min_bytes = sizeof(BareGpuFwBundleHeader) +
                             (size_t)hdr->entry_count * sizeof(BareGpuFwBundleEntry);
    if (hdr->total_bytes < min_bytes || hdr->total_bytes > BARE_GPU_FW_BUNDLE_MAX_BYTES)
        return 0;
    return hdr->total_bytes;
}

/* P237a: Independent full 32-byte FIPS 180-4 SHA-256 manifest verification binding every
 * supported (BareGpuFwKind, BareGpuArch, BareGpuFwChip) across all 5 Fenix86 firmware bundles
 * to its exact verified upstream payload. Never derives role/chip trust from the mutable
 * BareGpuFwBundleEntry table in RAM or on disk. */
static bool sha256_eq32(const uint8_t a[32], const uint8_t b[32])
{
    uint8_t diff = 0u;
    for (unsigned i = 0u; i < 32u; ++i)
        diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

bool bare_gpu_fw_verify_chip_digest(BareGpuFwKind kind, uint16_t arch, uint16_t chip,
                                    const uint8_t sha256[32], bool require_manifest_entry)
{
    if (!sha256 || kind <= BARE_GPU_FW_NONE || kind >= BARE_GPU_FW_KIND_COUNT)
        return false;
    if (arch >= BARE_GPU_ARCH_COUNT || chip >= BARE_GPU_FW_CHIP_COUNT)
        return false;
    if (arch == 0u && chip != 0u)
        return false;

    const size_t n = sizeof(PINNED_FW_MANIFEST_SHA256) / sizeof(PINNED_FW_MANIFEST_SHA256[0]);
    bool target_has_pinned = false;
    bool target_matched = false;
    bool sha_known_anywhere = false;
    bool wildcard_gsp_matched = false;

    for (size_t i = 0u; i < n; ++i) {
        const BareGpuFwPinnedDigest *e = &PINNED_FW_MANIFEST_SHA256[i];
        const bool eq = sha256_eq32(sha256, e->sha256);
        if (eq)
            sha_known_anywhere = true;
        if (e->kind == (uint16_t)kind && e->arch == arch && e->chip == chip) {
            target_has_pinned = true;
            if (eq)
                target_matched = true;
        }
        if (e->kind == (uint16_t)BARE_GPU_FW_NV_GSP && e->arch == 0u && e->chip == 0u &&
            kind == BARE_GPU_FW_NV_GSP && eq) {
            wildcard_gsp_matched = true;
        }
    }

    if (require_manifest_entry) {
        if (target_has_pinned)
            return target_matched;
        if (kind == BARE_GPU_FW_NV_GSP && wildcard_gsp_matched &&
            (arch == 0u || (arch >= BARE_GPU_NV_TURING && arch <= BARE_GPU_NV_BLACKWELL)))
            return true;
        if (sha_known_anywhere)
            return false; /* Known real firmware blob used under an unauthorized (kind, arch, chip)! */
        if (chip != 0u)
            return false; /* Unpinned chip-specific bundle entry rejected fail-closed! */
        return true;
    }

    /* Direct registration runtime check (require_manifest_entry == false):
     * any known upstream vendor binary MUST be authorized for the active GPU's (kind, arch, chip)! */
    if (sha_known_anywhere) {
        if (target_matched)
            return true;
        if (kind == BARE_GPU_FW_NV_GSP && wildcard_gsp_matched &&
            (arch == 0u || (arch >= BARE_GPU_NV_TURING && arch <= BARE_GPU_NV_BLACKWELL)))
            return true;
        return false;
    }
    return true;
}

unsigned bare_gpu_fw_load_bundle_for_arch(const uint8_t *bundle, size_t bundle_bytes,
                                          uint32_t target_arch,
                                          bool (*register_cb)(BareGpuFwKind kind, const uint8_t *data, size_t size))
{
    if (!bundle || !register_cb || bundle_bytes < sizeof(BareGpuFwBundleHeader))
        return 0;
    BareGpuFwBundleHeader hdr;
    const uint8_t *hb = bundle;
    hdr.magic       = rd_le32(hb + 0u);
    hdr.version     = rd_le32(hb + 4u);
    hdr.total_bytes = rd_le32(hb + 8u);
    hdr.entry_count = rd_le32(hb + 12u);
    const size_t expected = bare_gpu_fw_bundle_bytes(&hdr);
    if (!expected || expected != bundle_bytes)
        return 0;

    const uint16_t want_arch = (uint16_t)(target_arch & 0xFFFFu);
    const uint16_t want_chip = (uint16_t)(target_arch >> 16);
    if (want_arch >= BARE_GPU_ARCH_COUNT || want_chip >= BARE_GPU_FW_CHIP_COUNT ||
        (want_arch == 0u && want_chip != 0u))
        return 0;

    const size_t table_end = sizeof(BareGpuFwBundleHeader) +
                             (size_t)hdr.entry_count * sizeof(BareGpuFwBundleEntry);
    /* Pass 1: fail-closed integrity, metadata bounds, uniqueness & full 32B SHA-256 manifest
     * verification of EVERY entry in GPUFW.PAK BEFORE any registration callback runs! */
    for (unsigned i = 0u; i < hdr.entry_count; ++i) {
        const uint8_t *ep = bundle + sizeof(BareGpuFwBundleHeader) + (size_t)i * sizeof(BareGpuFwBundleEntry);
        const uint32_t kind   = rd_le32(ep + 0u);
        const uint32_t off    = rd_le32(ep + 4u);
        const uint32_t sz     = rd_le32(ep + 8u);
        const uint32_t target = rd_le32(ep + 12u);
        const uint8_t *exp_sha = ep + 16u;
        const uint16_t ent_arch = (uint16_t)(target & 0xFFFFu);
        const uint16_t ent_chip = (uint16_t)(target >> 16);
        if (kind <= BARE_GPU_FW_NONE || kind >= BARE_GPU_FW_KIND_COUNT ||
            ent_arch >= BARE_GPU_ARCH_COUNT || ent_chip >= BARE_GPU_FW_CHIP_COUNT ||
            (ent_arch == 0u && ent_chip != 0u) ||
            off < table_end || sz == 0u || (uint64_t)off + (uint64_t)sz > (uint64_t)bundle_bytes)
            return 0;
        /* Reject ambiguous duplicate (kind, target) keys anywhere in the bundle! */
        for (unsigned j = 0u; j < i; ++j) {
            const uint8_t *prev = bundle + sizeof(BareGpuFwBundleHeader) + (size_t)j * sizeof(BareGpuFwBundleEntry);
            if (rd_le32(prev + 0u) == kind && rd_le32(prev + 12u) == target)
                return 0;
        }
        uint8_t actual_sha[32];
        bare_gpu_fw_sha256(bundle + off, sz, actual_sha);
        if (!sha256_eq32(actual_sha, exp_sha))
            return 0; /* Fail-closed on SHA-256 mismatch */
        if (!bare_gpu_fw_verify_chip_digest((BareGpuFwKind)kind, ent_arch, ent_chip, actual_sha, true))
            return 0; /* Fail-closed on role swap, wrong-chip swap, or unpinned chip entry */
    }

    /* Pass 2a: pre-validate matching entries (uniqueness per kind + target-chip manifest binding
     * against wildcard-entry bypasses) BEFORE invoking register_cb on ANY entry! */
    uint64_t seen_kind_mask = 0ull;
    for (unsigned i = 0u; i < hdr.entry_count; ++i) {
        const uint8_t *ep = bundle + sizeof(BareGpuFwBundleHeader) + (size_t)i * sizeof(BareGpuFwBundleEntry);
        const uint32_t kind       = rd_le32(ep + 0u);
        const uint32_t entry_arch = rd_le32(ep + 12u);
        const uint8_t *ent_sha    = ep + 16u;
        if (target_arch != 0u) {
            const uint16_t ent_arch = (uint16_t)(entry_arch & 0xFFFFu);
            const uint16_t ent_chip = (uint16_t)(entry_arch >> 16);
            if (ent_arch != 0u && ent_arch != want_arch)
                continue;
            if (ent_chip != 0u && ent_chip != want_chip)
                continue;
            if (kind < 64u) {
                if ((seen_kind_mask & (1ull << kind)) != 0ull)
                    return 0; /* Ambiguous duplicate kind for this target */
                seen_kind_mask |= (1ull << kind);
            }
            if (want_arch != 0u && want_chip != 0u) {
                if (!bare_gpu_fw_verify_chip_digest((BareGpuFwKind)kind, want_arch, want_chip, ent_sha, true))
                    return 0; /* Prevent wildcard target_arch=0/(arch,0) from bypassing chip manifest! */
            }
        }
    }

    /* Pass 2b: register validated entries matching target_arch. */
    unsigned loaded = 0u;
    for (unsigned i = 0u; i < hdr.entry_count; ++i) {
        const uint8_t *ep = bundle + sizeof(BareGpuFwBundleHeader) + (size_t)i * sizeof(BareGpuFwBundleEntry);
        const uint32_t kind       = rd_le32(ep + 0u);
        const uint32_t off        = rd_le32(ep + 4u);
        const uint32_t sz         = rd_le32(ep + 8u);
        const uint32_t entry_arch = rd_le32(ep + 12u);
        if (target_arch != 0u) {
            const uint16_t ent_arch = (uint16_t)(entry_arch & 0xFFFFu);
            const uint16_t ent_chip = (uint16_t)(entry_arch >> 16);
            if (ent_arch != 0u && ent_arch != want_arch)
                continue;
            if (ent_chip != 0u && ent_chip != want_chip)
                continue;
        }
        if (!register_cb((BareGpuFwKind)kind, bundle + off, sz))
            return 0;
        loaded++;
    }
    return loaded;
}

unsigned bare_gpu_fw_load_bundle_for_chip(const uint8_t *bundle, size_t bundle_bytes,
                                          uint32_t target_arch, uint16_t fw_chip,
                                          bool (*register_cb)(BareGpuFwKind kind, const uint8_t *data, size_t size))
{
    return bare_gpu_fw_load_bundle_for_arch(bundle, bundle_bytes,
                                            BARE_GPU_FW_TARGET(target_arch, fw_chip), register_cb);
}

unsigned bare_gpu_fw_load_bundle(const uint8_t *bundle, size_t bundle_bytes,
                                 bool (*register_cb)(BareGpuFwKind kind, const uint8_t *data, size_t size))
{
    return bare_gpu_fw_load_bundle_for_arch(bundle, bundle_bytes, 0u, register_cb);
}
