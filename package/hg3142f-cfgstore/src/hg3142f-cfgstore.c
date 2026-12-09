/*
 * hg3142f-cfgstore — 读取 FiberHome factory(cfgstore) 分区里的出厂身份
 *
 * 分区布局（见 docs/FACTORY-CFGSTORE.md）：
 *   记录头 20 字节：85 19 <type> E0 | u32 len | u32 crc | u32 id | u32 ver
 *   type=2 数据记录：+0x08 u32 usize，payload 从 +0x30 开始
 *   payload 以 0x78 开头 → zlib(deflate)，否则明文
 *   解压后是 UCI 文本：config key 'X' / option value 'Y'
 *
 * 用法：
 *   hg3142f-cfgstore             # 人类可读
 *   hg3142f-cfgstore --json      # LuCI 用
 *   hg3142f-cfgstore <file>      # 读指定镜像而不是 /dev/mtd4
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "puff.h"

#define MAX_DEST (4u << 20)
#define MAX_KV 256
#define KEY_LEN 64
#define VAL_LEN 256

struct kv {
	char key[KEY_LEN];
	char val[VAL_LEN];
};

static struct kv g_kv[MAX_KV];
static int g_n;

static uint32_t rd32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const char *kv_get(const char *key)
{
	int i;

	for (i = 0; i < g_n; i++)
		if (!strcmp(g_kv[i].key, key))
			return g_kv[i].val;
	return NULL;
}

static void kv_set(const char *key, const char *val)
{
	int i;

	for (i = 0; i < g_n; i++) {
		if (!strcmp(g_kv[i].key, key)) {
			snprintf(g_kv[i].val, VAL_LEN, "%s", val);
			return;
		}
	}
	if (g_n >= MAX_KV)
		return;
	snprintf(g_kv[g_n].key, KEY_LEN, "%s", key);
	snprintf(g_kv[g_n].val, VAL_LEN, "%s", val);
	g_n++;
}

static void parse_uci(const char *t)
{
	const char *p = t;

	while ((p = strstr(p, "config key '")) != NULL) {
		char key[KEY_LEN];
		const char *end, *v;
		int i = 0;

		p += 12;
		while (*p && *p != '\'' && i < KEY_LEN - 1)
			key[i++] = *p++;
		key[i] = 0;
		if (!key[0])
			continue;

		end = strstr(p, "config key '");
		v = strstr(p, "option value '");
		if (v && (!end || v < end)) {
			char val[VAL_LEN];
			int j = 0;

			v += 14;
			while (*v && *v != '\'' && j < VAL_LEN - 1)
				val[j++] = *v++;
			val[j] = 0;
			kv_set(key, val);
		}
	}
}

/* "4638355454C1501099" → 前 4 字节 ASCII + 后 4 字节 hex */
static void decode_gpon_sn(const char *hex, char *out, size_t outlen)
{
	unsigned char raw[8];
	size_t n = strlen(hex), i;

	if (n < 16)
		goto copy;
	for (i = 0; i < 8; i++) {
		unsigned int b;
		if (sscanf(hex + i * 2, "%2x", &b) != 1)
			goto copy;
		raw[i] = (unsigned char)b;
	}
	snprintf(out, outlen, "%c%c%c%c%02X%02X%02X%02X",
		 raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
	return;
copy:
	snprintf(out, outlen, "%s", hex);
}

static void print_json(const char *err, const char *src)
{
	const char *sn = kv_get("SerialNumber");
	const char *mac = kv_get("brmac");
	const char *gsn = kv_get("GponSN");
	const char *gpw = kv_get("GPONPassWord");
	const char *pflag = kv_get("pon_flag");
	const char *pmode = kv_get("pon_mode");
	const char *apei = kv_get("Apei");
	const char *oui = kv_get("ManufacturerOUI");
	char gsn_txt[VAL_LEN] = "";
	char gpw_txt[VAL_LEN] = "";

	if (gsn)
		decode_gpon_sn(gsn, gsn_txt, sizeof(gsn_txt));
	if (gpw) {
		size_t n = strlen(gpw), i;
		int ok = (n >= 10 && n % 2 == 0);
		for (i = 0; ok && i < n; i += 2) {
			unsigned int b;
			if (sscanf(gpw + i, "%2x", &b) != 1 || b < 0x20 || b > 0x7e)
				ok = 0;
			else
				gpw_txt[i / 2] = (char)b;
		}
		if (ok)
			gpw_txt[n / 2] = 0;
		else
			gpw_txt[0] = 0;
	}

	printf("{\"status\":\"%s\",\"source\":\"%s\",", err ? "error" : "ok", src);
	printf("\"sn\":\"%s\",", sn ? sn : "");
	printf("\"mac\":\"%s\",", mac ? mac : "");
	printf("\"gpon_sn\":\"%s\",", gsn_txt);
	printf("\"gpon_sn_hex\":\"%s\",", gsn ? gsn : "");
	printf("\"gpon_password\":\"%s\",", gpw_txt);
	printf("\"pon_flag\":\"%s\",", pflag ? pflag : "");
	printf("\"pon_mode\":\"%s\",", pmode ? pmode : "");
	printf("\"apei\":\"%s\",", apei ? apei : "");
	printf("\"oui\":\"%s\"}\n", oui ? oui : "");
}

/* 从 start 严格走记录链，返回链尾偏移，count 输出记录数 */
static long walk_chain(const unsigned char *buf, long sz, long start, int *count)
{
	long p = start;
	int n = 0;

	while (p + 20 <= sz) {
		uint32_t len;

		if (buf[p] != 0x85 || buf[p + 1] != 0x19 || buf[p + 3] != 0xE0)
			break;
		len = rd32(buf + p + 4);
		if (len < 20 || len > 0x40000 || p + (long)len > sz)
			break;
		n++;
		p += (long)((len + 3) & ~3u);
	}
	*count = n;
	return p;
}

int main(int argc, char **argv)
{
	const char *path = "/dev/mtd4";
	int json = 0, dump = 0, i;
	FILE *f;
	long sz, off;
	unsigned char *buf, *dest;
	int records = 0, decoded = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--json"))
			json = 1;
		else if (!strcmp(argv[i], "--dump"))
			dump = 1;
		else if (argv[i][0] != '-')
			path = argv[i];
	}

	f = fopen(path, "rb");
	if (!f) {
		if (json)
			print_json("open", path);
		else
			fprintf(stderr, "打不开 %s\n", path);
		return 1;
	}
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0 || sz > (64 << 20)) {
		fclose(f);
		if (json)
			print_json("size", path);
		else
			fprintf(stderr, "分区大小异常: %ld\n", sz);
		return 1;
	}
	buf = malloc((size_t)sz);
	dest = malloc(MAX_DEST);
	if (!buf || !dest || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		fclose(f);
		if (json)
			print_json("read", path);
		else
			fprintf(stderr, "读取失败 %s\n", path);
		return 1;
	}
	fclose(f);

	/* 64KB 对齐的候选起点里，选记录链最长的那条 */
	{
		long best = -1, cand;
		int bestn = 0;

		for (cand = 0; cand + 20 < sz; cand += 0x10000) {
			int n;

			walk_chain(buf, sz, cand, &n);
			if (n > bestn) {
				bestn = n;
				best = cand;
			}
		}
		if (best < 0 || bestn < 8) {
			if (json)
				print_json("nochain", path);
			else
				printf("没找到 cfgstore 记录链（最佳候选记录数 %d）\n", bestn);
			free(buf);
			free(dest);
			return 2;
		}
		off = best;
	}

	for (; off + 20 < sz;) {
		unsigned char type;
		uint32_t len, usize;
		long plen;

		if (buf[off] != 0x85 || buf[off + 1] != 0x19 || buf[off + 3] != 0xE0)
			break;
		type = buf[off + 2];
		len = rd32(buf + off + 4);
		if (len < 20 || len > 0x40000 || off + (long)len > sz)
			break;

		records++;
		if (type == 2 && len > 0x44) {
			unsigned char *pl = buf + off + 0x44;

			usize = rd32(buf + off + 0x1c);
			plen = (long)len - 0x44;
			if (pl[0] == 0x78 && plen > 6) {
				unsigned long dlen = (usize && usize < MAX_DEST) ? usize : MAX_DEST;
				unsigned long slen = (unsigned long)plen - 6;

				if (puff(dest, &dlen, pl + 2, &slen) == 0) {
					dest[dlen < MAX_DEST ? dlen : MAX_DEST - 1] = 0;
					if (dump && decoded < 3) {
						printf("---- payload %d (usize=%u dlen=%lu) ----\n",
						       decoded, usize, dlen);
						fwrite(dest, 1, dlen > 400 ? 400 : dlen, stdout);
						printf("\n");
					}
					parse_uci((char *)dest);
					decoded++;
				}
			} else {
				pl[plen < MAX_DEST ? plen : MAX_DEST - 1] = 0;
				if (dump && decoded < 3) {
					printf("---- plain %d (plen=%ld) ----\n", decoded, plen);
					fwrite(pl, 1, plen > 400 ? 400 : (size_t)plen, stdout);
					printf("\n");
				}
				parse_uci((char *)pl);
				decoded++;
			}
		}
		off += (long)((len + 3) & ~3u);
	}

	if (!json) {
		printf("分区: %s  记录: %d  解出文本: %d  字段: %d\n",
		       path, records, decoded, g_n);
		for (i = 0; i < g_n; i++)
			printf("  %-20s = %s\n", g_kv[i].key, g_kv[i].val);
	} else {
		print_json(NULL, path);
	}

	free(buf);
	free(dest);
	return 0;
}
