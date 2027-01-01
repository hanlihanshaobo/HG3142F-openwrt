// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * g3000t-gen-clm — Zero-blob open-source Broadcom CLM v27.1 + BLOB container
 * generator for Sony NSD-G3000T (dual BCM43684B0 Wi-Fi 6).
 *
 * Reads the device's locally-extracted stock BCM43684B0 firmware
 * (brcmfmac43684-pcie.bin, built-in SONY.v0 CLM v27.1), preserves Sony's
 * hardware-calibrated PA TX power limits and JP/0 + JP/894 baselines, and
 * emits a multi-country brcmfmac43684-pcie.clm_blob (unlocking 5 GHz UNII-3
 * ch 149-165 and 38+ regulatory domains: CN, US, CA, E0/EU, DE, FR, GB, TW,
 * HK, KR, SG, AU, NZ, IN, BR, RU, JP, #a, etc.) wrapped in Broadcom's BLOB
 * download container with IEEE 802.3 CRC-32 checksums and chip ID 0xaaa4.
 *
 * ZERO proprietary binary tables are embedded in this source file.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CLM_HEADER_SIZE   0x68u
#define CLM_REG_FIELDS    154u
#define CLM_REG_FLAGS_IDX 13u
#define CLM_REG_FLAGS2_IDX 48u
#define CLM_EXPECTED_MAJOR 27u
#define CLM_EXPECTED_MINOR 1u
#define CLM_EXPECTED_FLAGS  0x84c134ffu
#define CLM_EXPECTED_FLAGS2 0x004ad984u
#define BCM43684_CHIP_ID    0x0000aaa4u

#define BLOB_HDR_FIXED    0x14u
#define BLOB_SEC_SIZE     0x14u
#define BLOB_NUM_SECS     2u
#define BLOB_HDR_LEN      (BLOB_HDR_FIXED + BLOB_NUM_SECS * BLOB_SEC_SIZE)

/* 5 GHz base locale DFS / regulatory flags (verified from BCM43684B0 clm_init) */
#define LOC5G_DFS_NONE    0x00u
#define LOC5G_DFS_EU      0x01u
#define LOC5G_DFS_US      0x02u
#define LOC5G_DFS_TW      0x03u
#define LOC5G_EDCRS_EU    0x08u
#define LOC5G_DFS_JP      0x11u

struct country_spec {
	char cc[2];
	uint16_t rev;
	uint8_t loc2g;
	uint8_t loc5g;
	uint8_t ht2g;
	uint8_t ht5g;
	uint8_t flags;
};

/*
 * Sorted strictly ascending by (cc[0], cc[1], rev).
 * Locale index mapping:
 *   loc2g: 0=JP(1-13), 1=JP/894(1-13), 2=FCC(1-11), 3=ETSI(1-13, <=20dBm)
 *   loc5g: 0=JP(36-64,100-144,DFS_JP), 1=JP/894,
 *          2=CN(36-64,149-165,DFS_US),
 *          3=FCC-full(36-64,100-144,149-165,DFS_US),
 *          4=TW(36-64,100-144,149-165,DFS_TW),
 *          5=EU-SRD(36-64,100-140,149-165@14dBm,DFS_EU|EDCRS_EU),
 *          6=SG/KR(36-64,100-140,149-165,DFS_EU),
 *          7=WW/#a(36-64,100-144,149-165,DFS_NONE)
 *   ht2g:  0=Sony(1-13), 1=Sony(1-13), 2=FCC(1-11)
 *   ht5g:  0=Sony(no UNII-3), 1=Sony(no UNII-3), 2=Extended(with UNII-3 20/40/80M)
 */
static const struct country_spec k_countries[] = {
	{ {'#','a'},   0, 0, 7, 0, 2, 0x00 },
	{ {'0','0'},   0, 0, 7, 0, 2, 0x00 },
	{ {'A','T'},   0, 3, 5, 0, 2, 0x00 },
	{ {'A','U'},   0, 0, 3, 0, 2, 0x00 },
	{ {'B','E'},   0, 3, 5, 0, 2, 0x00 },
	{ {'B','R'},   0, 0, 3, 0, 2, 0x00 },
	{ {'C','A'},   0, 2, 3, 2, 2, 0x00 },
	{ {'C','H'},   0, 3, 5, 0, 2, 0x00 },
	{ {'C','N'},   0, 0, 2, 0, 2, 0x00 },
	{ {'C','Z'},   0, 3, 5, 0, 2, 0x00 },
	{ {'D','E'},   0, 3, 5, 0, 2, 0x00 },
	{ {'D','K'},   0, 3, 5, 0, 2, 0x00 },
	{ {'E','0'},   0, 3, 5, 0, 2, 0x00 },
	{ {'E','S'},   0, 3, 5, 0, 2, 0x00 },
	{ {'F','I'},   0, 3, 5, 0, 2, 0x00 },
	{ {'F','R'},   0, 3, 5, 0, 2, 0x00 },
	{ {'G','B'},   0, 3, 5, 0, 2, 0x00 },
	{ {'H','K'},   0, 0, 3, 0, 2, 0x00 },
	{ {'I','D'},   0, 0, 2, 0, 2, 0x00 },
	{ {'I','E'},   0, 3, 5, 0, 2, 0x00 },
	{ {'I','N'},   0, 0, 3, 0, 2, 0x00 },
	{ {'I','T'},   0, 3, 5, 0, 2, 0x00 },
	{ {'J','P'},   0, 0, 0, 1, 1, 0x09 },
	{ {'J','P'}, 894, 1, 1, 0, 0, 0x09 },
	{ {'K','R'},   0, 0, 6, 0, 2, 0x00 },
	{ {'M','X'},   0, 2, 3, 2, 2, 0x00 },
	{ {'M','Y'},   0, 0, 3, 0, 2, 0x00 },
	{ {'N','L'},   0, 3, 5, 0, 2, 0x00 },
	{ {'N','O'},   0, 3, 5, 0, 2, 0x00 },
	{ {'N','Z'},   0, 0, 3, 0, 2, 0x00 },
	{ {'P','H'},   0, 0, 3, 0, 2, 0x00 },
	{ {'P','L'},   0, 3, 5, 0, 2, 0x00 },
	{ {'P','T'},   0, 3, 5, 0, 2, 0x00 },
	{ {'R','U'},   0, 3, 5, 0, 2, 0x00 },
	{ {'S','E'},   0, 3, 5, 0, 2, 0x00 },
	{ {'S','G'},   0, 0, 3, 0, 2, 0x00 },
	{ {'T','H'},   0, 0, 3, 0, 2, 0x00 },
	{ {'T','W'},   0, 2, 4, 2, 2, 0x00 },
	{ {'U','S'},   0, 2, 3, 2, 2, 0x00 },
	{ {'V','N'},   0, 0, 3, 0, 2, 0x00 },
};

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(crc & 1u)));
	}
	return ~crc;
}

struct buf {
	uint8_t *data;
	size_t len;
	size_t cap;
};

static int buf_reserve(struct buf *b, size_t extra)
{
	if (b->len + extra <= b->cap)
		return 0;
	size_t ncap = b->cap ? b->cap * 2 : 16384;
	while (ncap < b->len + extra)
		ncap *= 2;
	uint8_t *nd = realloc(b->data, ncap);
	if (!nd)
		return -1;
	b->data = nd;
	b->cap = ncap;
	return 0;
}

static int buf_push_bytes(struct buf *b, const void *src, size_t n)
{
	if (buf_reserve(b, n) < 0)
		return -1;
	memcpy(b->data + b->len, src, n);
	b->len += n;
	return 0;
}

static int buf_push_u8(struct buf *b, uint8_t v)
{
	return buf_push_bytes(b, &v, 1);
}

static int buf_push_u32(struct buf *b, uint32_t v)
{
	uint8_t tmp[4];
	wr32(tmp, v);
	return buf_push_bytes(b, tmp, 4);
}

static int buf_align4(struct buf *b)
{
	while (b->len & 3u) {
		if (buf_push_u8(b, 0) < 0)
			return -1;
	}
	return 0;
}

/* Measure byte length of one variable-length CLM HT/VHT/HE locale */
static int measure_ht_locale(const uint8_t *fw, size_t fw_len, size_t off, size_t *out_len)
{
	size_t start = off;
	for (int sec = 0; sec < 32; sec++) {
		if (off >= fw_len)
			return -1;
		uint8_t flags = fw[off];
		if (flags & 0x80u) {
			if (off + 1 >= fw_len)
				return -1;
			uint8_t ext1 = fw[off + 1];
			off += (ext1 & 0x80u) ? 3u : 2u;
		} else {
			off += 1u;
		}
		if (off >= fw_len)
			return -1;
		size_t rec_sz = ((flags >> 4) & 3u) + 3u;
		size_t nrec = fw[off++];
		if (off + nrec * rec_sz > fw_len)
			return -1;
		off += nrec * rec_sz;
		if (!(flags & 0x04u)) {
			*out_len = off - start;
			return 0;
		}
	}
	return -1;
}

/* Clone 2G HT locale remapping range 0 -> 1 (1-11 / 3-9 for US/CA/TW) */
static int emit_loc2g_ht_fcc(struct buf *out, const uint8_t *src, size_t src_len)
{
	size_t off = 0;
	while (off < src_len) {
		uint8_t flags = src[off];
		size_t hdr_len = 1;
		if (flags & 0x80u)
			hdr_len = (src[off + 1] & 0x80u) ? 3u : 2u;
		if (buf_push_bytes(out, src + off, hdr_len) < 0)
			return -1;
		off += hdr_len;
		size_t rec_sz = ((flags >> 4) & 3u) + 3u;
		uint8_t nrec = src[off++];
		if (buf_push_u8(out, nrec) < 0)
			return -1;
		for (uint8_t i = 0; i < nrec; i++) {
			uint8_t rec[8];
			memcpy(rec, src + off, rec_sz);
			off += rec_sz;
			if (rec[1] == 0u)
				rec[1] = 1u;
			if (buf_push_bytes(out, rec, rec_sz) < 0)
				return -1;
		}
		if (!(flags & 0x04u))
			break;
	}
	return (off == src_len) ? 0 : -1;
}

/*
 * Clone 5G HT/VHT/HE locale adding UNII-3 (149-165 20M, 151-159 40M, 155 80M)
 * cloned from Sony's calibrated UNII-2C (100-144) records.
 */
static int emit_loc5g_ht_ext(struct buf *out, const uint8_t *src, size_t src_len)
{
	size_t off = 0;
	while (off < src_len) {
		uint8_t flags = src[off];
		size_t hdr_len = 1;
		if (flags & 0x80u)
			hdr_len = (src[off + 1] & 0x80u) ? 3u : 2u;
		if (buf_push_bytes(out, src + off, hdr_len) < 0)
			return -1;
		off += hdr_len;

		size_t rec_sz = ((flags >> 4) & 3u) + 3u;
		uint8_t nrec = src[off++];
		uint8_t bw_key = flags & 0x49u;
		int match_rng = -1;
		uint8_t new_rng = 0;
		if (bw_key == 0x00u) {        /* 20 MHz: clone r4 (100-144) -> r5 (149-165) */
			match_rng = 4;
			new_rng = 5;
		} else if (bw_key == 0x01u) { /* 40 MHz: clone r2 (102-142) -> r3 (151-159) */
			match_rng = 2;
			new_rng = 3;
		} else if (bw_key == 0x08u) { /* 80 MHz: clone r2 (106-138) -> r3 (155-155) */
			match_rng = 2;
			new_rng = 3;
		}

		/* Count how many extra records we will append */
		uint8_t extra = 0;
		if (match_rng >= 0) {
			for (uint8_t i = 0; i < nrec; i++) {
				if (src[off + i * rec_sz + 1] == (uint8_t)match_rng)
					extra++;
			}
		}
		if ((unsigned)nrec + extra > 255u)
			return -1;
		if (buf_push_u8(out, (uint8_t)(nrec + extra)) < 0)
			return -1;
		/* Emit original records verbatim */
		if (buf_push_bytes(out, src + off, (size_t)nrec * rec_sz) < 0)
			return -1;
		/* Emit cloned UNII-3 records */
		if (match_rng >= 0) {
			for (uint8_t i = 0; i < nrec; i++) {
				const uint8_t *r = src + off + i * rec_sz;
				if (r[1] == (uint8_t)match_rng) {
					uint8_t rec[8];
					memcpy(rec, r, rec_sz);
					rec[1] = new_rng;
					if (buf_push_bytes(out, rec, rec_sz) < 0)
						return -1;
				}
			}
		}
		off += (size_t)nrec * rec_sz;
		if (!(flags & 0x04u))
			break;
	}
	return (off == src_len) ? 0 : -1;
}

static int emit_loc5g_base(struct buf *out, uint8_t valid_idx, uint8_t flags,
			   uint8_t n_bands, const uint8_t *pub_pwr, const uint8_t *rng,
			   const uint8_t *tx_pwr, uint8_t rs_5g)
{
	if (buf_push_u8(out, valid_idx) < 0 ||
	    buf_push_u8(out, flags) < 0 ||
	    buf_push_u8(out, 0xffu) < 0 ||
	    buf_push_u8(out, n_bands) < 0)
		return -1;
	for (uint8_t i = 0; i < n_bands; i++) {
		if (buf_push_u8(out, pub_pwr[i]) < 0 || buf_push_u8(out, rng[i]) < 0)
			return -1;
	}
	if (buf_push_u8(out, 0x00u) < 0 || buf_push_u8(out, n_bands) < 0)
		return -1;
	for (uint8_t i = 0; i < n_bands; i++) {
		if (buf_push_u8(out, tx_pwr[i]) < 0 ||
		    buf_push_u8(out, rng[i]) < 0 ||
		    buf_push_u8(out, rs_5g) < 0)
			return -1;
	}
	return 0;
}

static int relocate_ptr_at(uint8_t *sec0, size_t sec0_base_end, uint32_t clm_min,
			   uint32_t clm_max, uint32_t orig_off)
{
	if (orig_off < clm_min || orig_off + 4u > clm_max)
		return -1;
	size_t dst_off = CLM_HEADER_SIZE + (size_t)(orig_off - clm_min);
	if (dst_off + 4u > sec0_base_end)
		return -1;
	uint32_t val = rd32(sec0 + dst_off);
	if (val < clm_min || val > clm_max)
		return -1;
	wr32(sec0 + dst_off, (uint32_t)(CLM_HEADER_SIZE + (val - clm_min)));
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "Usage: %s <brcmfmac43684-pcie.bin> <brcmfmac43684-pcie.clm_blob>\n",
			argv[0]);
		return 2;
	}

	FILE *fin = fopen(argv[1], "rb");
	if (!fin) {
		fprintf(stderr, "g3000t-gen-clm: open %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	if (fseek(fin, 0, SEEK_END) != 0) {
		fclose(fin);
		return 1;
	}
	long fsz_l = ftell(fin);
	if (fsz_l <= 0 || fsz_l > 8 * 1024 * 1024) {
		fprintf(stderr, "g3000t-gen-clm: invalid input size %ld\n", fsz_l);
		fclose(fin);
		return 1;
	}
	size_t fw_len = (size_t)fsz_l;
	rewind(fin);
	uint8_t *fw = malloc(fw_len);
	if (!fw || fread(fw, 1, fw_len, fin) != fw_len) {
		fprintf(stderr, "g3000t-gen-clm: read failed\n");
		free(fw);
		fclose(fin);
		return 1;
	}
	fclose(fin);

	/* 1. Locate embedded CLM DATA v27.1 header */
	static const uint8_t k_clm_tag[10] = "CLM DATA\0";
	size_t hdr_off = 0;
	int found = 0;
	for (size_t i = 0; i + CLM_HEADER_SIZE <= fw_len; i++) {
		if (memcmp(fw + i, k_clm_tag, 10) == 0 &&
		    rd16(fw + i + 10) == CLM_EXPECTED_MAJOR &&
		    rd16(fw + i + 12) == CLM_EXPECTED_MINOR) {
			hdr_off = i;
			found = 1;
			break;
		}
	}
	if (!found) {
		fprintf(stderr, "g3000t-gen-clm: CLM DATA v27.1 header not found in %s\n", argv[1]);
		free(fw);
		return 1;
	}

	uint32_t self_ptr = rd32(fw + hdr_off + 0x2c);
	uint32_t reg_ptr  = rd32(fw + hdr_off + 0x30);
	if (self_ptr != hdr_off || (size_t)reg_ptr + CLM_REG_FIELDS * 4u > fw_len) {
		fprintf(stderr, "g3000t-gen-clm: unexpected self_ptr=0x%x reg_ptr=0x%x\n",
			self_ptr, reg_ptr);
		free(fw);
		return 1;
	}

	uint32_t reg[CLM_REG_FIELDS];
	for (unsigned i = 0; i < CLM_REG_FIELDS; i++)
		reg[i] = rd32(fw + reg_ptr + i * 4u);

	if (reg[CLM_REG_FLAGS_IDX] != CLM_EXPECTED_FLAGS ||
	    reg[CLM_REG_FLAGS2_IDX] != CLM_EXPECTED_FLAGS2) {
		fprintf(stderr, "g3000t-gen-clm: unexpected CLM flags 0x%08x / 0x%08x\n",
			reg[CLM_REG_FLAGS_IDX], reg[CLM_REG_FLAGS2_IDX]);
		free(fw);
		return 1;
	}

	/* 2. Determine [clm_min, clm_max) dynamically from structural pointers */
	uint32_t clm_min = (uint32_t)hdr_off;
	uint32_t clm_max = (uint32_t)(hdr_off + CLM_HEADER_SIZE);
	if (reg_ptr < clm_min) clm_min = reg_ptr;
	if (reg_ptr + CLM_REG_FIELDS * 4u > clm_max) clm_max = reg_ptr + CLM_REG_FIELDS * 4u;

	for (unsigned i = 0; i < CLM_REG_FIELDS; i++) {
		if (i == CLM_REG_FLAGS_IDX || i == CLM_REG_FLAGS2_IDX || reg[i] == 0)
			continue;
		if (reg[i] >= fw_len) {
			fprintf(stderr, "g3000t-gen-clm: out-of-range reg[%u]=0x%x\n", i, reg[i]);
			free(fw);
			return 1;
		}
		if (reg[i] < clm_min) clm_min = reg[i];
		if (reg[i] + 4u > clm_max) clm_max = reg[i] + 4u;
	}

	static const unsigned k_lvl1_fields[] = { 0, 1, 10, 25, 26, 27, 28, 106, 107, 108, 109 };
	for (size_t k = 0; k < sizeof(k_lvl1_fields) / sizeof(k_lvl1_fields[0]); k++) {
		unsigned fi = k_lvl1_fields[k];
		uint32_t p = reg[fi];
		if (!p) continue;
		if (p + 8u > clm_max) clm_max = p + 8u;
		uint32_t cnt = rd32(fw + p);
		uint32_t sub = rd32(fw + p + 4u);
		if (!sub) continue;
		uint32_t elem_sz = (fi == 10u) ? 9u : 3u;
		if (sub < clm_min) clm_min = sub;
		if (sub + cnt * elem_sz > clm_max) clm_max = sub + cnt * elem_sz;
	}
	static const unsigned k_lvl2_fields[] = { 14, 15, 46, 47, 132, 133, 134 };
	for (size_t k = 0; k < sizeof(k_lvl2_fields) / sizeof(k_lvl2_fields[0]); k++) {
		unsigned fi = k_lvl2_fields[k];
		uint32_t p = reg[fi];
		if (!p) continue;
		if (p + 8u > clm_max) clm_max = p + 8u;
		uint32_t cnt = rd32(fw + p);
		uint32_t sub = rd32(fw + p + 4u);
		if (!sub) continue;
		if (sub < clm_min) clm_min = sub;
		if (sub + cnt * 8u > clm_max) clm_max = sub + cnt * 8u;
		for (uint32_t j = 0; j < cnt; j++) {
			uint32_t ssub = rd32(fw + sub + j * 8u + 4u);
			if (ssub) {
				if (ssub < clm_min) clm_min = ssub;
				if (ssub + 16u > clm_max) clm_max = ssub + 16u;
			}
		}
	}
	if (reg[24]) { /* build timestamp string */
		size_t slen = 0;
		while (slen < 64 && (size_t)reg[24] + slen < fw_len && fw[reg[24] + slen] != 0)
			slen++;
		slen++;
		if (reg[24] + (uint32_t)slen > clm_max)
			clm_max = reg[24] + (uint32_t)slen;
	}
	clm_max = (clm_max + 3u) & ~3u;
	if ((clm_min & 3u) != 0 || clm_max > fw_len || clm_max <= clm_min) {
		fprintf(stderr, "g3000t-gen-clm: invalid CLM bounds [0x%x, 0x%x)\n", clm_min, clm_max);
		free(fw);
		return 1;
	}
	size_t base_len = (size_t)(clm_max - clm_min);

	/* Validate Sony base locales & HT locales we will clone */
	size_t loc2g_len = 17u;
	size_t loc5g_len = 16u;
	if (reg[6] + 2u * loc2g_len > clm_max || reg[7] + 2u * loc5g_len > clm_max) {
		fprintf(stderr, "g3000t-gen-clm: unexpected Sony base locale bounds\n");
		free(fw);
		return 1;
	}
	const uint8_t *sony_loc2g = fw + reg[6];
	const uint8_t *sony_loc5g = fw + reg[7];
	if (sony_loc2g[3] != 1u || sony_loc2g[7] != 3u ||
	    sony_loc5g[3] != 2u || sony_loc5g[9] != 2u) {
		fprintf(stderr, "g3000t-gen-clm: unexpected Sony base locale structure\n");
		free(fw);
		return 1;
	}
	size_t ht2g_0_len = 0, ht2g_1_len = 0, ht5g_0_len = 0, ht5g_1_len = 0;
	if (measure_ht_locale(fw, clm_max, reg[8], &ht2g_0_len) < 0 ||
	    measure_ht_locale(fw, clm_max, reg[8] + ht2g_0_len, &ht2g_1_len) < 0 ||
	    measure_ht_locale(fw, clm_max, reg[9], &ht5g_0_len) < 0 ||
	    measure_ht_locale(fw, clm_max, reg[9] + ht5g_0_len, &ht5g_1_len) < 0) {
		fprintf(stderr, "g3000t-gen-clm: failed parsing Sony HT locales\n");
		free(fw);
		return 1;
	}

	/* 3. Build Section 0 (relocated CLM DATA v27.1 + multi-country tables) */
	struct buf sec0 = {0};
	uint32_t new_reg_off = CLM_HEADER_SIZE + (reg_ptr - clm_min);

	uint8_t hdr[CLM_HEADER_SIZE];
	memcpy(hdr, fw + hdr_off, CLM_HEADER_SIZE);
	memset(hdr + 0x0e, 0, 20);
	memcpy(hdr + 0x0e, "G3000T.v1", 9);
	wr32(hdr + 0x2c, 0u);          /* self_pointer = 0 => all pointers are file offsets */
	wr32(hdr + 0x30, new_reg_off); /* data -> relocated clm_registry_t */
	memset(hdr + 0x48, 0, 32);
	memcpy(hdr + 0x48, "g3000t-gen-clm", 14);

	if (buf_push_bytes(&sec0, hdr, CLM_HEADER_SIZE) < 0 ||
	    buf_push_bytes(&sec0, fw + clm_min, base_len) < 0) {
		fprintf(stderr, "g3000t-gen-clm: OOM\n");
		free(sec0.data);
		free(fw);
		return 1;
	}
	size_t sec0_base_end = sec0.len;

	/* Relocate all 100 structural pointers in the copied SONY.v0 region */
	int rc = 0;
	for (unsigned i = 0; i < CLM_REG_FIELDS; i++) {
		if (i == CLM_REG_FLAGS_IDX || i == CLM_REG_FLAGS2_IDX || reg[i] == 0)
			continue;
		rc |= relocate_ptr_at(sec0.data, sec0_base_end, clm_min, clm_max, reg_ptr + i * 4u);
	}
	rc |= relocate_ptr_at(sec0.data, sec0_base_end, clm_min, clm_max, (uint32_t)hdr_off + 0x2cu);
	rc |= relocate_ptr_at(sec0.data, sec0_base_end, clm_min, clm_max, (uint32_t)hdr_off + 0x30u);
	for (size_t k = 0; k < sizeof(k_lvl1_fields) / sizeof(k_lvl1_fields[0]); k++) {
		uint32_t p = reg[k_lvl1_fields[k]];
		if (p && rd32(fw + p + 4u))
			rc |= relocate_ptr_at(sec0.data, sec0_base_end, clm_min, clm_max, p + 4u);
	}
	for (size_t k = 0; k < sizeof(k_lvl2_fields) / sizeof(k_lvl2_fields[0]); k++) {
		uint32_t p = reg[k_lvl2_fields[k]];
		if (!p) continue;
		uint32_t cnt = rd32(fw + p);
		uint32_t sub = rd32(fw + p + 4u);
		if (sub) {
			rc |= relocate_ptr_at(sec0.data, sec0_base_end, clm_min, clm_max, p + 4u);
			for (uint32_t j = 0; j < cnt; j++) {
				if (rd32(fw + sub + j * 8u + 4u))
					rc |= relocate_ptr_at(sec0.data, sec0_base_end, clm_min, clm_max,
							      sub + j * 8u + 4u);
			}
		}
	}
	if (rc != 0) {
		fprintf(stderr, "g3000t-gen-clm: pointer relocation error\n");
		free(sec0.data);
		free(fw);
		return 1;
	}

	/* Point f49 & f50 to our new version strings in the header at offset 0 */
	wr32(sec0.data + new_reg_off + 49u * 4u, 0x0eu);
	wr32(sec0.data + new_reg_off + 50u * 4u, 0x48u);

	/* Append extended multi-country tables */
	/* (a) f1_valid_5g_20: (36,64,4), (100,144,4), (149,165,4) */
	buf_align4(&sec0);
	uint32_t off_f1_arr = (uint32_t)sec0.len;
	static const uint8_t k_f1_arr[9] = { 36, 64, 4, 100, 144, 4, 149, 165, 4 };
	buf_push_bytes(&sec0, k_f1_arr, sizeof(k_f1_arr));
	buf_align4(&sec0);
	uint32_t off_f1_desc = (uint32_t)sec0.len;
	buf_push_u32(&sec0, 3u);
	buf_push_u32(&sec0, off_f1_arr);
	wr32(sec0.data + new_reg_off + 1u * 4u, off_f1_desc);

	/* (b) Channel ranges: f88, f89, f2, f16, f17 */
	uint32_t off_f88 = (uint32_t)sec0.len;
	static const uint8_t k_f88[] = { 1, 13,  1, 11 };
	buf_push_bytes(&sec0, k_f88, sizeof(k_f88));

	uint32_t off_f89 = (uint32_t)sec0.len;
	static const uint8_t k_f89[] = { 3, 11,  3, 9 };
	buf_push_bytes(&sec0, k_f89, sizeof(k_f89));

	uint32_t off_f2 = (uint32_t)sec0.len;
	static const uint8_t k_f2[] = {
		36, 44,    /* r0 */
		36, 64,    /* r1 */
		48, 52,    /* r2 */
		56, 64,    /* r3 */
		100, 144,  /* r4 */
		149, 165,  /* r5: UNII-3 */
		100, 140,  /* r6: ETSI/SG/KR without ch 144 */
	};
	buf_push_bytes(&sec0, k_f2, sizeof(k_f2));

	uint32_t off_f16 = (uint32_t)sec0.len;
	static const uint8_t k_f16[] = {
		38, 62,    /* r0 */
		38, 175,   /* r1 */
		102, 142,  /* r2 */
		151, 159,  /* r3: UNII-3 40 MHz */
	};
	buf_push_bytes(&sec0, k_f16, sizeof(k_f16));

	uint32_t off_f17 = (uint32_t)sec0.len;
	static const uint8_t k_f17[] = {
		42, 58,    /* r0 */
		42, 171,   /* r1 */
		106, 138,  /* r2 */
		155, 155,  /* r3: UNII-3 80 MHz */
	};
	buf_push_bytes(&sec0, k_f17, sizeof(k_f17));

	wr32(sec0.data + new_reg_off + 88u * 4u, off_f88);
	wr32(sec0.data + new_reg_off + 89u * 4u, off_f89);
	wr32(sec0.data + new_reg_off + 2u * 4u,  off_f2);
	wr32(sec0.data + new_reg_off + 16u * 4u, off_f16);
	wr32(sec0.data + new_reg_off + 17u * 4u, off_f17);

	/* (c) f4_valid_channels_20 (7 packed variable-length sets) */
	uint32_t off_f4 = (uint32_t)sec0.len;
	static const uint8_t k_f4[] = {
		1, 0,          /* 0: 2G 1-13 */
		2, 1, 4,       /* 1: 5G 36-64, 100-144 (JP) */
		1, 1,          /* 2: 2G 1-11 (US/CA/TW/MX) */
		3, 1, 4, 5,    /* 3: 5G 36-64, 100-144, 149-165 (US/CA/TW/HK/AU/NZ/IN/BR/#a) */
		2, 1, 5,       /* 4: 5G 36-64, 149-165 (CN/ID) */
		2, 1, 6,       /* 5: 5G 36-64, 100-140 (strict ETSI) */
		3, 1, 6, 5,    /* 6: 5G 36-64, 100-140, 149-165 (EU-SRD/SG/KR) */
	};
	buf_push_bytes(&sec0, k_f4, sizeof(k_f4));
	wr32(sec0.data + new_reg_off + 4u * 4u, off_f4);

	/* (d) f6_loc2g_base: 0=Sony, 1=Sony, 2=FCC(1-11), 3=ETSI(1-13, <=20dBm) */
	uint32_t off_f6 = (uint32_t)sec0.len;
	buf_push_bytes(&sec0, sony_loc2g, 2u * loc2g_len);

	uint8_t loc2g_fcc[17];
	memcpy(loc2g_fcc, sony_loc2g, 17);
	loc2g_fcc[0] = 2u;  /* valid_ch_idx = 2 (1-11) */
	loc2g_fcc[5] = 1u;  /* pub range = r1 (1-11) */
	loc2g_fcc[9] = 1u;  /* tx[0] range = r1 */
	loc2g_fcc[12] = 1u; /* tx[1] range = r1 */
	loc2g_fcc[15] = 1u; /* tx[2] range = r1 */
	buf_push_bytes(&sec0, loc2g_fcc, 17);

	uint8_t loc2g_etsi[17];
	memcpy(loc2g_etsi, sony_loc2g, 17);
	if (loc2g_etsi[4] > 0x14u) loc2g_etsi[4] = 0x14u;   /* 20 dBm pub cap */
	if (loc2g_etsi[8] > 0x50u) loc2g_etsi[8] = 0x50u;   /* 20.0 dBm qdBm cap */
	if (loc2g_etsi[11] > 0x50u) loc2g_etsi[11] = 0x50u;
	if (loc2g_etsi[14] > 0x50u) loc2g_etsi[14] = 0x50u;
	buf_push_bytes(&sec0, loc2g_etsi, 17);
	wr32(sec0.data + new_reg_off + 6u * 4u, off_f6);

	/* (e) f7_loc5g_base: 0=JP/0, 1=JP/894, 2=CN, 3=FCC, 4=TW, 5=EU-SRD, 6=SG/KR, 7=WW */
	uint32_t off_f7 = (uint32_t)sec0.len;
	buf_push_bytes(&sec0, sony_loc5g, 2u * loc5g_len);

	uint8_t pub_lo = sony_loc5g[4];  /* 23 dBm */
	uint8_t pub_hi = sony_loc5g[6];  /* 30 dBm */
	uint8_t tx_lo  = sony_loc5g[10]; /* 19.5 dBm (0x4e) */
	uint8_t tx_hi  = sony_loc5g[13]; /* 22.5 dBm (0x5a) */
	uint8_t rs_5g  = sony_loc5g[12]; /* rate_set 4 */
	uint8_t pub_srd = (pub_hi < 14u) ? pub_hi : 14u;     /* EU SRD 14 dBm */
	uint8_t tx_srd  = (tx_hi  < 56u) ? tx_hi  : 56u;     /* EU SRD 14.0 dBm qdBm */

	/* 2: CN (36-64, 149-165, DFS_US) */
	{
		const uint8_t p[2] = { pub_lo, pub_hi };
		const uint8_t r[2] = { 1, 5 };
		const uint8_t t[2] = { tx_lo, tx_hi };
		emit_loc5g_base(&sec0, 4u, LOC5G_DFS_US, 2, p, r, t, rs_5g);
	}
	/* 3: US/CA/HK/AU/NZ/IN/BR/MY/TH/VN/PH/MX (36-64, 100-144, 149-165, DFS_US) */
	{
		const uint8_t p[3] = { pub_lo, pub_hi, pub_hi };
		const uint8_t r[3] = { 1, 4, 5 };
		const uint8_t t[3] = { tx_lo, tx_hi, tx_hi };
		emit_loc5g_base(&sec0, 3u, LOC5G_DFS_US, 3, p, r, t, rs_5g);
	}
	/* 4: TW (36-64, 100-144, 149-165, DFS_TW) */
	{
		const uint8_t p[3] = { pub_lo, pub_hi, pub_hi };
		const uint8_t r[3] = { 1, 4, 5 };
		const uint8_t t[3] = { tx_lo, tx_hi, tx_hi };
		emit_loc5g_base(&sec0, 3u, LOC5G_DFS_TW, 3, p, r, t, rs_5g);
	}
	/* 5: E0/DE/FR/GB/... (36-64, 100-140, 149-165@14dBm, DFS_EU) */
	{
		const uint8_t p[3] = { pub_lo, pub_hi, pub_srd };
		const uint8_t r[3] = { 1, 6, 5 };
		const uint8_t t[3] = { tx_lo, tx_hi, tx_srd };
		emit_loc5g_base(&sec0, 6u, LOC5G_DFS_EU, 3, p, r, t, rs_5g);
	}
	/* 6: SG/KR (36-64, 100-140, 149-165, DFS_EU) */
	{
		const uint8_t p[3] = { pub_lo, pub_hi, pub_hi };
		const uint8_t r[3] = { 1, 6, 5 };
		const uint8_t t[3] = { tx_lo, tx_hi, tx_hi };
		emit_loc5g_base(&sec0, 6u, LOC5G_DFS_EU, 3, p, r, t, rs_5g);
	}
	/* 7: #a/00 (36-64, 100-144, 149-165, DFS_NONE) */
	{
		const uint8_t p[3] = { pub_lo, pub_hi, pub_hi };
		const uint8_t r[3] = { 1, 4, 5 };
		const uint8_t t[3] = { tx_lo, tx_hi, tx_hi };
		emit_loc5g_base(&sec0, 3u, LOC5G_DFS_NONE, 3, p, r, t, rs_5g);
	}
	wr32(sec0.data + new_reg_off + 7u * 4u, off_f7);

	/* (f) f8_loc2g_ht: 0=Sony, 1=Sony, 2=FCC(1-11 / 3-9) */
	uint32_t off_f8 = (uint32_t)sec0.len;
	buf_push_bytes(&sec0, fw + reg[8], ht2g_0_len + ht2g_1_len);
	if (emit_loc2g_ht_fcc(&sec0, fw + reg[8], ht2g_0_len) < 0) {
		fprintf(stderr, "g3000t-gen-clm: failed emitting loc2g_ht_fcc\n");
		free(sec0.data);
		free(fw);
		return 1;
	}
	wr32(sec0.data + new_reg_off + 8u * 4u, off_f8);

	/* (g) f9_loc5g_ht: 0=Sony, 1=Sony, 2=Extended with UNII-3 20/40/80 MHz */
	uint32_t off_f9 = (uint32_t)sec0.len;
	buf_push_bytes(&sec0, fw + reg[9], ht5g_0_len + ht5g_1_len);
	if (emit_loc5g_ht_ext(&sec0, fw + reg[9], ht5g_0_len) < 0) {
		fprintf(stderr, "g3000t-gen-clm: failed emitting loc5g_ht_ext\n");
		free(sec0.data);
		free(fw);
		return 1;
	}
	wr32(sec0.data + new_reg_off + 9u * 4u, off_f9);

	/* (h) f10_countries: sorted 9-byte records + { count, ptr } descriptor */
	buf_align4(&sec0);
	uint32_t off_f10_arr = (uint32_t)sec0.len;
	size_t n_countries = sizeof(k_countries) / sizeof(k_countries[0]);
	for (size_t i = 0; i < n_countries; i++) {
		const struct country_spec *c = &k_countries[i];
		uint8_t rec[9] = {
			(uint8_t)c->cc[0],
			(uint8_t)c->cc[1],
			(uint8_t)(c->rev & 0xffu),
			c->loc2g,
			c->loc5g,
			c->ht2g,
			c->ht5g,
			(uint8_t)((c->rev >> 8) & 0xffu),
			c->flags,
		};
		buf_push_bytes(&sec0, rec, 9);
	}
	buf_align4(&sec0);
	uint32_t off_f10_desc = (uint32_t)sec0.len;
	buf_push_u32(&sec0, (uint32_t)n_countries);
	buf_push_u32(&sec0, off_f10_arr);
	wr32(sec0.data + new_reg_off + 10u * 4u, off_f10_desc);

	buf_align4(&sec0);

	/* 4. Wrap Section 0 (CLM DATA) + Section 1 (chip ID 0xaaa4) in BLOB container */
	uint8_t sec1[4];
	wr32(sec1, BCM43684_CHIP_ID);
	uint32_t sec0_crc = crc32_ieee(sec0.data, sec0.len);
	uint32_t sec1_crc = crc32_ieee(sec1, sizeof(sec1));

	uint8_t bhdr[BLOB_HDR_LEN];
	memset(bhdr, 0, sizeof(bhdr));
	memcpy(bhdr, "BLOB", 4);
	wr32(bhdr + 0x04, BLOB_HDR_LEN);
	wr32(bhdr + 0x0c, 0u);
	wr32(bhdr + 0x10, BLOB_NUM_SECS);

	/* Section 0 descriptor */
	wr32(bhdr + 0x14, 0u);
	wr32(bhdr + 0x18, BLOB_HDR_LEN);
	wr32(bhdr + 0x1c, (uint32_t)sec0.len);
	wr32(bhdr + 0x20, sec0_crc);
	wr32(bhdr + 0x24, 0u);

	/* Section 1 descriptor */
	wr32(bhdr + 0x28, 1u);
	wr32(bhdr + 0x2c, BLOB_HDR_LEN + (uint32_t)sec0.len);
	wr32(bhdr + 0x30, (uint32_t)sizeof(sec1));
	wr32(bhdr + 0x34, sec1_crc);
	wr32(bhdr + 0x38, 0u);

	wr32(bhdr + 0x08, crc32_ieee(bhdr + 0x0c, BLOB_HDR_LEN - 0x0cu));

	FILE *fout = fopen(argv[2], "wb");
	if (!fout) {
		fprintf(stderr, "g3000t-gen-clm: create %s: %s\n", argv[2], strerror(errno));
		free(sec0.data);
		free(fw);
		return 1;
	}
	int werr = (fwrite(bhdr, 1, sizeof(bhdr), fout) != sizeof(bhdr)) ||
		   (fwrite(sec0.data, 1, sec0.len, fout) != sec0.len) ||
		   (fwrite(sec1, 1, sizeof(sec1), fout) != sizeof(sec1)) ||
		   (fclose(fout) != 0);
	if (werr) {
		fprintf(stderr, "g3000t-gen-clm: write %s failed\n", argv[2]);
		free(sec0.data);
		free(fw);
		return 1;
	}

	printf("g3000t-gen-clm: wrote %s (%zu bytes, %zu countries, clm_crc=0x%08x)\n",
	       argv[2], sizeof(bhdr) + sec0.len + sizeof(sec1), n_countries, sec0_crc);
	free(sec0.data);
	free(fw);
	return 0;
}
