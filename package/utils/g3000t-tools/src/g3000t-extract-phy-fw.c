/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g3000t-extract-phy-fw: Zero-dependency pure-C99 on-device 10G PHY & SerDes
 * firmware extractor for Sony NSD-G3000T (Broadcom BCM68580_B0).
 *
 * Reads ONLY the device's own read-only stock partition volume:
 *   mtd "kfs_2" (mtd10) -> UBI static volume "filestruct_full.bin" (vol_id=10)
 *     -> filestruct entry "vmlinux.lz" (Broadcom CRC32 verified)
 *     -> LZMA-alone decompression -> scans & writes:
 *        - <out_dir>/bcm84891l_b0.bin   (294,720 B, Blackfin B0 10G PHY FW)
 *        - <out_dir>/bcm6858_merlin.bin ( 25,504 B, Merlin Dual SerDes uCode)
 *
 * Zero proprietary blobs are embedded in this utility or firmware images.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_INPUT_SIZE			(32U * 1024U * 1024U)
#define MAX_VMLINUX_UNCOMP		(32U * 1024U * 1024U)
#define BCM84891L_B0_EXPECTED_SIZE	294720U
#define BCM6858_MERLIN_EXPECTED_SIZE	25504U

static const uint8_t BLACKFIN_ARM_VECTORS[32] = {
	0x17, 0x00, 0x00, 0xea, 0x18, 0xf0, 0x9f, 0xe5,
	0x18, 0xf0, 0x9f, 0xe5, 0x18, 0xf0, 0x9f, 0xe5,
	0x18, 0xf0, 0x9f, 0xe5, 0x00, 0xf0, 0x20, 0xe3,
	0x18, 0xf0, 0x9f, 0xe5, 0x18, 0xf0, 0x9f, 0xe5,
};
static const uint32_t BLACKFIN_INTERNAL_MAGIC = 0xc0de512eU;

static const uint8_t MERLIN_UCODE_SIG[16] = {
	0x75, 0x81, 0x31, 0x02, 0x57, 0xae, 0xe5, 0x31,
	0x70, 0x28, 0x12, 0x4d, 0xbe, 0x12, 0x5d, 0x44,
};
static const uint8_t MERLIN_TRAILER_SIG[5] = {
	0x00, 0x00, 0x01, 0x80, 0x00,
};

static uint32_t rd_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
	return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

/* Broadcom raw CRC-32 (IEEE 802.3 polynomial 0xedb88320, no final XOR) */
static uint32_t bcm_crc32_raw(const uint8_t *data, size_t len, uint32_t init)
{
	uint32_t crc = init;
	size_t i;

	for (i = 0; i < len; i++) {
		int b;

		crc ^= data[i];
		for (b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
	}
	return crc;
}

static uint8_t *read_all_fd(int fd, size_t *out_len)
{
	size_t cap = 4U * 1024U * 1024U;
	size_t len = 0;
	uint8_t *buf = malloc(cap);

	if (!buf)
		return NULL;

	for (;;) {
		ssize_t n;

		if (len == cap) {
			size_t new_cap = cap * 2U;
			uint8_t *nb;

			if (new_cap > MAX_INPUT_SIZE)
				new_cap = MAX_INPUT_SIZE;
			if (new_cap <= cap) {
				free(buf);
				fprintf(stderr, "g3000t-extract-phy-fw: input exceeds %u bytes\n",
					MAX_INPUT_SIZE);
				return NULL;
			}
			nb = realloc(buf, new_cap);
			if (!nb) {
				free(buf);
				return NULL;
			}
			buf = nb;
			cap = new_cap;
		}
		n = read(fd, buf + len, cap - len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			return NULL;
		}
		if (n == 0)
			break;
		len += (size_t)n;
	}

	*out_len = len;
	return buf;
}

static int looks_like_filestruct(const uint8_t *raw, size_t len)
{
	uint32_t total_len, data_ptr, stored_crc;

	if (len < 24U)
		return 0;
	total_len = rd_be32(raw);
	data_ptr = rd_be32(raw + 4);
	stored_crc = rd_be32(raw + 12);
	if (total_len < 16U || (size_t)total_len + 4U > len)
		return 0;
	if (data_ptr < 9U || data_ptr > total_len)
		return 0;
	return bcm_crc32_raw(raw, 12U, 0xffffffffU) == stored_crc;
}

static int extract_from_filestruct(const uint8_t *raw, size_t len,
				   const char *wanted,
				   const uint8_t **out_ptr, size_t *out_len)
{
	size_t pos = 0;

	while (pos + 4U <= len) {
		uint32_t total_len = rd_be32(raw + pos);
		uint32_t data_ptr, data_len, stored_hcrc, stored_dcrc;
		size_t name_start, payload_start, payload_end, name_len;

		if (total_len == 0U)
			break;
		if (total_len < 16U || pos + 4U + (size_t)total_len > len) {
			fprintf(stderr, "g3000t-extract-phy-fw: corrupt filestruct at 0x%zx\n",
				pos);
			return -1;
		}
		data_ptr = rd_be32(raw + pos + 4U);
		data_len = rd_be32(raw + pos + 8U);
		stored_hcrc = rd_be32(raw + pos + 12U);
		if (bcm_crc32_raw(raw + pos, 12U, 0xffffffffU) != stored_hcrc) {
			fprintf(stderr, "g3000t-extract-phy-fw: filestruct hdr_crc mismatch at 0x%zx\n",
				pos);
			return -1;
		}

		name_start = pos + 16U;
		payload_start = pos + 8U + (size_t)data_ptr;
		payload_end = payload_start + (size_t)data_len;
		if (payload_start < name_start || payload_end + 4U != pos + 4U + (size_t)total_len) {
			fprintf(stderr, "g3000t-extract-phy-fw: filestruct framing error at 0x%zx\n",
				pos);
			return -1;
		}

		stored_dcrc = rd_be32(raw + payload_end);
		if (bcm_crc32_raw(raw + name_start, payload_end - name_start, 0xffffffffU) != stored_dcrc) {
			fprintf(stderr, "g3000t-extract-phy-fw: filestruct data_crc mismatch at 0x%zx\n",
				pos);
			return -1;
		}

		name_len = 0;
		while (name_start + name_len < payload_start &&
		       raw[name_start + name_len] != 0)
			name_len++;

		if (name_len == strlen(wanted) &&
		    memcmp(raw + name_start, wanted, name_len) == 0) {
			*out_ptr = raw + payload_start;
			*out_len = (size_t)data_len;
			return 0;
		}
		pos += 4U + (size_t)total_len;
	}

	fprintf(stderr, "g3000t-extract-phy-fw: '%s' not found in filestruct\n", wanted);
	return -1;
}

/* ------------------------------------------------------------------
 * Pure-C99 LZMA-alone (13-byte header + raw LZMA1 stream) decoder
 * ------------------------------------------------------------------ */

#define LZMA_NUM_STATES		12
#define LZMA_POS_STATES_MAX	16
#define LZMA_LEN_TO_POS_STATES	4
#define LZMA_POS_SLOT_BITS	6
#define LZMA_START_POS_MODEL	4
#define LZMA_END_POS_MODEL	14
#define LZMA_NUM_FULL_DIST	128
#define LZMA_ALIGN_BITS		4
#define LZMA_MATCH_MIN_LEN	2
#define LZMA_PROB_BITS		11U
#define LZMA_PROB_TOTAL		(1U << LZMA_PROB_BITS)
#define LZMA_PROB_INIT		(LZMA_PROB_TOTAL / 2U)
#define LZMA_MOVE_BITS		5U
#define LZMA_TOP_VALUE		(1U << 24)

struct lzma_rc {
	const uint8_t *data;
	size_t len;
	size_t pos;
	uint32_t range;
	uint32_t code;
};

struct lzma_len_dec {
	uint16_t choice;
	uint16_t choice2;
	uint16_t low[LZMA_POS_STATES_MAX][8];
	uint16_t mid[LZMA_POS_STATES_MAX][8];
	uint16_t high[256];
};

static inline void rc_norm(struct lzma_rc *rc)
{
	if (rc->range < LZMA_TOP_VALUE) {
		uint8_t b = (rc->pos < rc->len) ? rc->data[rc->pos++] : 0U;

		rc->range <<= 8;
		rc->code = (rc->code << 8) | (uint32_t)b;
	}
}

static inline uint32_t rc_bit(struct lzma_rc *rc, uint16_t *prob)
{
	uint32_t p = *prob;
	uint32_t bound = (rc->range >> LZMA_PROB_BITS) * p;

	if (rc->code < bound) {
		rc->range = bound;
		*prob = (uint16_t)(p + ((LZMA_PROB_TOTAL - p) >> LZMA_MOVE_BITS));
		rc_norm(rc);
		return 0U;
	}
	rc->range -= bound;
	rc->code -= bound;
	*prob = (uint16_t)(p - (p >> LZMA_MOVE_BITS));
	rc_norm(rc);
	return 1U;
}

static uint32_t rc_bit_tree(struct lzma_rc *rc, uint16_t *probs, unsigned int bits)
{
	uint32_t m = 1U;
	unsigned int i;

	for (i = 0; i < bits; i++)
		m = (m << 1) | rc_bit(rc, &probs[m]);
	return m - (1U << bits);
}

static uint32_t rc_rev_bit_tree(struct lzma_rc *rc, uint16_t *probs,
				unsigned int bits)
{
	uint32_t m = 1U, sym = 0U;
	unsigned int i;

	for (i = 0; i < bits; i++) {
		uint32_t b = rc_bit(rc, &probs[m]);

		m = (m << 1) | b;
		sym |= b << i;
	}
	return sym;
}

static uint32_t rc_direct_bits(struct lzma_rc *rc, unsigned int bits)
{
	uint32_t res = 0U;
	unsigned int i;

	for (i = 0; i < bits; i++) {
		uint32_t t;

		rc->range >>= 1;
		t = (rc->code - rc->range) >> 31;
		rc->code -= rc->range & (t - 1U);
		res = (res << 1) | (1U - t);
		rc_norm(rc);
	}
	return res;
}

static void len_dec_init(struct lzma_len_dec *ld)
{
	size_t i, j;

	ld->choice = LZMA_PROB_INIT;
	ld->choice2 = LZMA_PROB_INIT;
	for (i = 0; i < LZMA_POS_STATES_MAX; i++) {
		for (j = 0; j < 8; j++) {
			ld->low[i][j] = LZMA_PROB_INIT;
			ld->mid[i][j] = LZMA_PROB_INIT;
		}
	}
	for (i = 0; i < 256; i++)
		ld->high[i] = LZMA_PROB_INIT;
}

static uint32_t len_dec_decode(struct lzma_len_dec *ld, struct lzma_rc *rc,
			       unsigned int pos_state)
{
	if (rc_bit(rc, &ld->choice) == 0U)
		return rc_bit_tree(rc, ld->low[pos_state], 3U);
	if (rc_bit(rc, &ld->choice2) == 0U)
		return 8U + rc_bit_tree(rc, ld->mid[pos_state], 3U);
	return 16U + rc_bit_tree(rc, ld->high, 8U);
}

static uint8_t *decode_lzma_alone(const uint8_t *src, size_t src_len,
				  size_t *out_len)
{
	uint8_t prop, lc, lp, pb;
	uint64_t raw_size;
	int has_size;
	struct lzma_rc rc;
	uint16_t is_match[LZMA_NUM_STATES][LZMA_POS_STATES_MAX];
	uint16_t is_rep[LZMA_NUM_STATES];
	uint16_t is_rep_g0[LZMA_NUM_STATES];
	uint16_t is_rep_g1[LZMA_NUM_STATES];
	uint16_t is_rep_g2[LZMA_NUM_STATES];
	uint16_t is_rep0_long[LZMA_NUM_STATES][LZMA_POS_STATES_MAX];
	uint16_t pos_slot[LZMA_LEN_TO_POS_STATES][1U << LZMA_POS_SLOT_BITS];
	uint16_t spec_pos[LZMA_NUM_FULL_DIST - LZMA_END_POS_MODEL + 1];
	uint16_t align[1U << LZMA_ALIGN_BITS];
	struct lzma_len_dec len_dec, rep_len_dec;
	uint16_t *lit_probs = NULL;
	size_t lit_count, out_cap, pos = 0, i, j;
	uint8_t *out = NULL;
	unsigned int state = 0U;
	uint32_t rep0 = 0U, rep1 = 0U, rep2 = 0U, rep3 = 0U;
	size_t pos_mask, lp_mask;

	if (src_len < 18U) {
		fprintf(stderr, "g3000t-extract-phy-fw: LZMA stream too short\n");
		return NULL;
	}
	prop = src[0];
	if (prop >= 9U * 5U * 5U) {
		fprintf(stderr, "g3000t-extract-phy-fw: invalid LZMA prop 0x%02x\n", prop);
		return NULL;
	}
	lc = prop % 9U;
	prop /= 9U;
	lp = prop % 5U;
	pb = prop / 5U;

	raw_size = rd_le64(src + 5U);
	has_size = (raw_size != UINT64_MAX);
	if (has_size && raw_size > MAX_VMLINUX_UNCOMP) {
		fprintf(stderr, "g3000t-extract-phy-fw: LZMA size %llu exceeds limit\n",
			(unsigned long long)raw_size);
		return NULL;
	}

	if (src[13] != 0U) {
		fprintf(stderr, "g3000t-extract-phy-fw: invalid LZMA range init byte 0x%02x\n",
			src[13]);
		return NULL;
	}
	rc.data = src + 13U;
	rc.len = src_len - 13U;
	rc.pos = 5U;
	rc.range = 0xffffffffU;
	rc.code = rd_be32(src + 14U);

	for (i = 0; i < LZMA_NUM_STATES; i++) {
		is_rep[i] = LZMA_PROB_INIT;
		is_rep_g0[i] = LZMA_PROB_INIT;
		is_rep_g1[i] = LZMA_PROB_INIT;
		is_rep_g2[i] = LZMA_PROB_INIT;
		for (j = 0; j < LZMA_POS_STATES_MAX; j++) {
			is_match[i][j] = LZMA_PROB_INIT;
			is_rep0_long[i][j] = LZMA_PROB_INIT;
		}
	}
	for (i = 0; i < LZMA_LEN_TO_POS_STATES; i++)
		for (j = 0; j < (1U << LZMA_POS_SLOT_BITS); j++)
			pos_slot[i][j] = LZMA_PROB_INIT;
	for (i = 0; i < sizeof(spec_pos) / sizeof(spec_pos[0]); i++)
		spec_pos[i] = LZMA_PROB_INIT;
	for (i = 0; i < (1U << LZMA_ALIGN_BITS); i++)
		align[i] = LZMA_PROB_INIT;
	len_dec_init(&len_dec);
	len_dec_init(&rep_len_dec);

	lit_count = (size_t)0x300U << (lc + lp);
	lit_probs = malloc(lit_count * sizeof(uint16_t));
	if (!lit_probs)
		return NULL;
	for (i = 0; i < lit_count; i++)
		lit_probs[i] = LZMA_PROB_INIT;

	out_cap = has_size ? (size_t)raw_size : (16U * 1024U * 1024U);
	if (out_cap < 65536U)
		out_cap = 65536U;
	out = malloc(out_cap);
	if (!out) {
		free(lit_probs);
		return NULL;
	}

	pos_mask = ((size_t)1U << pb) - 1U;
	lp_mask = ((size_t)1U << lp) - 1U;

	for (;;) {
		unsigned int pos_state;

		if (has_size && (uint64_t)pos >= raw_size)
			break;

		pos_state = (unsigned int)(pos & pos_mask);
		if (rc_bit(&rc, &is_match[state][pos_state]) == 0U) {
			unsigned int prev = (pos > 0U) ? out[pos - 1U] : 0U;
			size_t lit_state = ((pos & lp_mask) << lc) + (prev >> (8U - lc));
			uint16_t *probs = &lit_probs[lit_state * 0x300U];
			unsigned int sym = 1U;

			if (state >= 7U) {
				unsigned int match_byte;

				if ((size_t)rep0 >= pos)
					goto fail;
				match_byte = out[pos - 1U - rep0];
				while (sym < 0x100U) {
					unsigned int mb = (match_byte >> 7) & 1U;
					unsigned int bit;

					match_byte <<= 1;
					bit = rc_bit(&rc, &probs[((1U + mb) << 8) + sym]);
					sym = (sym << 1) | bit;
					if (mb != bit)
						break;
				}
			}
			while (sym < 0x100U)
				sym = (sym << 1) | rc_bit(&rc, &probs[sym]);

			if (pos >= out_cap) {
				size_t nc = out_cap * 2U;
				uint8_t *nb;

				if (nc > MAX_VMLINUX_UNCOMP)
					nc = MAX_VMLINUX_UNCOMP;
				if (pos >= nc)
					goto fail;
				nb = realloc(out, nc);
				if (!nb)
					goto fail;
				out = nb;
				out_cap = nc;
			}
			out[pos++] = (uint8_t)(sym - 0x100U);
			if (state < 4U)
				state = 0U;
			else if (state < 10U)
				state -= 3U;
			else
				state -= 6U;
		} else {
			uint32_t mlen;

			if (rc_bit(&rc, &is_rep[state]) == 1U) {
				if (rc_bit(&rc, &is_rep_g0[state]) == 0U) {
					if (rc_bit(&rc, &is_rep0_long[state][pos_state]) == 0U) {
						state = (state < 7U) ? 9U : 11U;
						if ((size_t)rep0 >= pos)
							goto fail;
						if (pos >= out_cap) {
							size_t nc = out_cap * 2U;
							uint8_t *nb;

							if (nc > MAX_VMLINUX_UNCOMP)
								nc = MAX_VMLINUX_UNCOMP;
							if (pos >= nc)
								goto fail;
							nb = realloc(out, nc);
							if (!nb)
								goto fail;
							out = nb;
							out_cap = nc;
						}
						out[pos] = out[pos - 1U - rep0];
						pos++;
						continue;
					}
				} else {
					uint32_t dist;

					if (rc_bit(&rc, &is_rep_g1[state]) == 0U) {
						dist = rep1;
					} else {
						if (rc_bit(&rc, &is_rep_g2[state]) == 0U) {
							dist = rep2;
						} else {
							dist = rep3;
							rep3 = rep2;
						}
						rep2 = rep1;
					}
					rep1 = rep0;
					rep0 = dist;
				}
				mlen = len_dec_decode(&rep_len_dec, &rc, pos_state) + LZMA_MATCH_MIN_LEN;
				state = (state < 7U) ? 8U : 11U;
			} else {
				uint32_t ps, lps;

				rep3 = rep2;
				rep2 = rep1;
				rep1 = rep0;
				mlen = len_dec_decode(&len_dec, &rc, pos_state) + LZMA_MATCH_MIN_LEN;
				state = (state < 7U) ? 7U : 10U;
				lps = mlen - LZMA_MATCH_MIN_LEN;
				if (lps >= LZMA_LEN_TO_POS_STATES)
					lps = LZMA_LEN_TO_POS_STATES - 1U;
				ps = rc_bit_tree(&rc, pos_slot[lps], LZMA_POS_SLOT_BITS);
				if (ps < LZMA_START_POS_MODEL) {
					rep0 = ps;
				} else {
					unsigned int dbits = (ps >> 1) - 1U;
					uint32_t dist = (2U | (ps & 1U)) << dbits;

					if (ps < LZMA_END_POS_MODEL) {
						dist += rc_rev_bit_tree(&rc,
									&spec_pos[dist - ps],
									dbits);
					} else {
						dist += rc_direct_bits(&rc, dbits - LZMA_ALIGN_BITS)
							<< LZMA_ALIGN_BITS;
						dist += rc_rev_bit_tree(&rc, align, LZMA_ALIGN_BITS);
						if (dist == 0xffffffffU)
							break; /* End-of-stream marker */
					}
					rep0 = dist;
				}
			}

			if ((size_t)rep0 >= pos || pos + mlen > MAX_VMLINUX_UNCOMP)
				goto fail;
			if (pos + mlen > out_cap) {
				size_t nc = out_cap;
				uint8_t *nb;

				while (nc < pos + mlen)
					nc *= 2U;
				if (nc > MAX_VMLINUX_UNCOMP)
					nc = MAX_VMLINUX_UNCOMP;
				if (pos + mlen > nc)
					goto fail;
				nb = realloc(out, nc);
				if (!nb)
					goto fail;
				out = nb;
				out_cap = nc;
			}
			for (i = 0; i < mlen; i++) {
				out[pos] = out[pos - 1U - rep0];
				pos++;
			}
		}
	}

	free(lit_probs);
	*out_len = pos;
	return out;

fail:
	free(lit_probs);
	free(out);
	fprintf(stderr, "g3000t-extract-phy-fw: LZMA decompression error\n");
	return NULL;
}

static int has_blackfin_b0_tag(const uint8_t *tail, size_t rem, char *ver, size_t ver_sz)
{
	size_t win = rem < 64U ? rem : 64U;
	size_t start;

	for (start = 0; start < win && start < 16U; start++) {
		size_t end = start;
		char low[16];
		size_t k;

		while (end < win && tail[end] != 0U)
			end++;
		if (end - start < 11U)
			continue;
		for (k = 0; k < 11U; k++)
			low[k] = (char)tolower((unsigned char)tail[start + k]);
		low[11] = '\0';
		if (strcmp(low, "blackfin b0") == 0 || strcmp(low, "blackfin-b0") == 0) {
			size_t n = end - start;

			if (n >= ver_sz)
				n = ver_sz - 1U;
			memcpy(ver, tail + start, n);
			ver[n] = '\0';
			return 1;
		}
	}
	return 0;
}

static int scan_bcm84891l_b0(const uint8_t *buf, size_t len,
			     const uint8_t **blob_out, size_t *sz_out,
			     char *ver_out, size_t ver_sz)
{
	size_t off;

	for (off = 0; off + BCM84891L_B0_EXPECTED_SIZE <= len; off += 4U) {
		size_t sizes[2];
		size_t nsizes = 0, si;

		if (memcmp(buf + off, BLACKFIN_ARM_VECTORS, sizeof(BLACKFIN_ARM_VECTORS)) != 0)
			continue;
		if (off + 0x48U > len || rd_le32(buf + off + 0x44U) != BLACKFIN_INTERNAL_MAGIC)
			continue;

		if (off >= 0x18U) {
			uint64_t dsz = rd_le64(buf + off - 0x18U);

			if (dsz >= 200000U && dsz <= 350000U)
				sizes[nsizes++] = (size_t)dsz;
		}
		if (nsizes == 0U || sizes[0] != BCM84891L_B0_EXPECTED_SIZE)
			sizes[nsizes++] = BCM84891L_B0_EXPECTED_SIZE;

		for (si = 0; si < nsizes; si++) {
			size_t sz = sizes[si];

			if (off + sz <= len &&
			    has_blackfin_b0_tag(buf + off + sz, len - (off + sz), ver_out, ver_sz)) {
				*blob_out = buf + off;
				*sz_out = sz;
				return 0;
			}
		}
	}

	fprintf(stderr, "g3000t-extract-phy-fw: BCM84891L B0 firmware not found\n");
	return -1;
}

static int scan_bcm6858_merlin(const uint8_t *buf, size_t len,
			       const uint8_t **blob_out, size_t *sz_out)
{
	size_t off;

	for (off = 0; off + BCM6858_MERLIN_EXPECTED_SIZE <= len; off += 4U) {
		const uint8_t *endp;
		size_t k;

		if (memcmp(buf + off, MERLIN_UCODE_SIG, sizeof(MERLIN_UCODE_SIG)) != 0)
			continue;
		endp = buf + off + BCM6858_MERLIN_EXPECTED_SIZE - 8U;
		for (k = 0; k + sizeof(MERLIN_TRAILER_SIG) <= 8U; k++) {
			if (memcmp(endp + k, MERLIN_TRAILER_SIG, sizeof(MERLIN_TRAILER_SIG)) == 0) {
				*blob_out = buf + off;
				*sz_out = BCM6858_MERLIN_EXPECTED_SIZE;
				return 0;
			}
		}
	}

	fprintf(stderr, "g3000t-extract-phy-fw: BCM6858 Merlin SerDes ucode not found\n");
	return -1;
}

static int write_file_atomic(const char *dir, const char *name,
			     const uint8_t *data, size_t len)
{
	char tmp_path[512], dst_path[512];
	int fd;
	size_t off = 0;

	if (snprintf(tmp_path, sizeof(tmp_path), "%s/%s.tmp", dir, name) >= (int)sizeof(tmp_path) ||
	    snprintf(dst_path, sizeof(dst_path), "%s/%s", dir, name) >= (int)sizeof(dst_path))
		return -1;

	fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		perror(tmp_path);
		return -1;
	}
	while (off < len) {
		ssize_t n = write(fd, data + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			perror(tmp_path);
			close(fd);
			unlink(tmp_path);
			return -1;
		}
		off += (size_t)n;
	}
	if (fsync(fd) < 0 || close(fd) < 0) {
		perror(tmp_path);
		unlink(tmp_path);
		return -1;
	}
	if (chmod(tmp_path, 0644) < 0 || rename(tmp_path, dst_path) < 0) {
		perror(dst_path);
		unlink(tmp_path);
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	int fd;
	uint8_t *raw = NULL;
	size_t raw_len = 0;
	const uint8_t *vmlz = NULL;
	size_t vmlz_len = 0;
	uint8_t *vmlinux_alloc = NULL;
	const uint8_t *vmlinux = NULL;
	size_t vmlinux_len = 0;
	const uint8_t *phy_blob = NULL, *merlin_blob = NULL;
	size_t phy_len = 0, merlin_len = 0;
	char phy_ver[64] = "Blackfin B0";
	int rc = 1;

	if (argc != 3) {
		fprintf(stderr, "Usage: %s <filestruct_full.bin|ubi_vol|vmlinux.lz|vmlinux> <out_dir>\n",
			argv[0]);
		return 2;
	}

	fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}
	raw = read_all_fd(fd, &raw_len);
	close(fd);
	if (!raw || raw_len < 33U) {
		fprintf(stderr, "g3000t-extract-phy-fw: failed reading %s (%zu bytes)\n",
			argv[1], raw_len);
		goto out;
	}

	if (looks_like_filestruct(raw, raw_len)) {
		if (extract_from_filestruct(raw, raw_len, "vmlinux.lz", &vmlz, &vmlz_len) < 0)
			goto out;
	} else if (memcmp(raw + 12U, "BRCM", 4U) == 0) {
		vmlz = raw;
		vmlz_len = raw_len;
	} else {
		vmlinux = raw;
		vmlinux_len = raw_len;
	}

	if (vmlz) {
		uint32_t comp_len, comp_type;

		if (vmlz_len < 33U || memcmp(vmlz + 12U, "BRCM", 4U) != 0) {
			fprintf(stderr, "g3000t-extract-phy-fw: invalid vmlinux.lz BRCM header\n");
			goto out;
		}
		comp_len = rd_le32(vmlz + 8U);
		comp_type = rd_le32(vmlz + 16U);
		if (comp_type != 0U || 20U + (size_t)comp_len > vmlz_len) {
			fprintf(stderr, "g3000t-extract-phy-fw: unsupported vmlinux.lz (type=%u len=%u/%zu)\n",
				comp_type, comp_len, vmlz_len);
			goto out;
		}
		vmlinux_alloc = decode_lzma_alone(vmlz + 20U, comp_len, &vmlinux_len);
		if (!vmlinux_alloc)
			goto out;
		vmlinux = vmlinux_alloc;
	}

	if (scan_bcm84891l_b0(vmlinux, vmlinux_len, &phy_blob, &phy_len,
			      phy_ver, sizeof(phy_ver)) < 0)
		goto out;
	if (scan_bcm6858_merlin(vmlinux, vmlinux_len, &merlin_blob, &merlin_len) < 0)
		goto out;

	if (write_file_atomic(argv[2], "bcm84891l_b0.bin", phy_blob, phy_len) < 0)
		goto out;
	if (write_file_atomic(argv[2], "bcm6858_merlin.bin", merlin_blob, merlin_len) < 0)
		goto out;

	printf("g3000t-extract-phy-fw: extracted bcm84891l_b0.bin (%zu B, %s) + bcm6858_merlin.bin (%zu B)\n",
	       phy_len, phy_ver, merlin_len);
	rc = 0;

out:
	free(vmlinux_alloc);
	free(raw);
	return rc;
}
