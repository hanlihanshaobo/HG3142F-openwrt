/*
 * hg3142f-cfgstore — 读取 FiberHome factory(cfgstore) 分区里的出厂身份
 *
 * 分区布局：
 *   记录头 20 字节：85 19 <01 E0/02 E0/04 20> | u32 len | u32 crc | u32 id | u32 ver
 *   type=2 数据记录：+0x1c u32 usize，payload 从 +0x44 开始
 *   payload 以 0x78 开头 → zlib(deflate)，否则明文
 *   解压后是 UCI 文本：config key 'X' / option value 'Y'
 *
 * 用法：
 *   hg3142f-cfgstore             # 人类可读
 *   hg3142f-cfgstore --json      # LuCI 用
 *   hg3142f-cfgstore <file>      # 离线解析指定镜像
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "puff.h"

#define MAX_DEST (4u << 20)
#define KEY_LEN 64
#define VAL_LEN 256

struct kv {
	const char *key;
	char val[VAL_LEN];
	unsigned int fields;
	uint32_t version;
	uint32_t object;
};

static struct kv identity[] = {
	{ .key = "SerialNumber" }, { .key = "brmac" }, { .key = "GponSN" },
	{ .key = "GPONPassWord" }, { .key = "pon_flag" }, { .key = "pon_mode" },
	{ .key = "Apei" }, { .key = "ManufacturerOUI" }
};
#define FIELD_COUNT (sizeof(identity) / sizeof(identity[0]))

static uint32_t rd32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const char *kv_get(const char *key)
{
	size_t i;

	for (i = 0; i < FIELD_COUNT; i++)
		if (!strcmp(identity[i].key, key) && identity[i].fields)
			return identity[i].val;
	return NULL;
}

struct object_name {
	uint32_t id, version;
	int factory;
};

static int by_id(const void *a, const void *b)
{
	const struct object_name *x = a, *y = b;
	return (x->id > y->id) - (x->id < y->id);
}

static int by_name_version(const void *a, const void *b)
{
	const struct object_name *x = a, *y = b;
	int cmp = by_id(a, b);
	return cmp ? cmp : (x->version < y->version) - (x->version > y->version);
}

/* 命名记录可以出现在数据之后。每个对象仅保留最新名称。 */
static size_t index_names(const unsigned char *buf, long start, long end,
			  struct object_name *names)
{
	size_t count = 0, unique = 0, i;
	long off;

	for (off = start; off + 20 <= end;) {
		const unsigned char *r = buf + off;
		uint32_t len = rd32(r + 4), version = rd32(r + 16);

		if (r[2] == 1 && len >= 40) {
			size_t n = r[28];
			struct object_name *entry = &names[count++];
			entry->id = rd32(r + 20);
			entry->version = version;
			if (n <= len - 40) {
				while (n && (!r[39 + n] || r[39 + n] == ' '))
					n--;
				entry->factory = n == 12 && !memcmp(r + 40, "factory_conf", 12);
			}
		}
		off += (len + 3) & ~3u;
	}
	qsort(names, count, sizeof(*names), by_name_version);
	for (i = 0; i < count; i++)
		if (!unique || names[unique - 1].id != names[i].id)
			names[unique++] = names[i];
	return unique;
}

static void parse_uci(const char *t, uint32_t version, uint32_t object)
{
	const char *p = t;
	char values[FIELD_COUNT][VAL_LEN] = {{0}};
	unsigned int count = 0;
	size_t k;

	while ((p = strstr(p, "config key '")) != NULL) {
		char key[KEY_LEN];
		const char *end, *v;
		int i = 0;

		p += 12;
		while (*p && *p != '\'' && i < KEY_LEN - 1)
			key[i++] = *p++;
		key[i] = 0;
		if (!key[0] || *p != '\'')
			continue;

		end = strstr(p, "config key '");
		v = strstr(p, "option value '");
		if (v && (!end || v < end)) {
			char val[VAL_LEN];
			int j = 0;

			v += 14;
			while (*v && *v != '\'' && *v != '\r' && *v != '\n' && j < VAL_LEN - 1)
				val[j++] = *v++;
			if (*v != '\'')
				continue;
			val[j] = 0;
			count++;
			for (k = 0; k < FIELD_COUNT; k++)
				if (!strcmp(key, identity[k].key))
					strcpy(values[k], val);
		}
	}

	/* 完整记录优先；同样完整时取新版，缺失字段由其它版本补齐。 */
	if (!strstr(t, "config key 'brmac'"))
		return;
	for (k = 0; k < FIELD_COUNT; k++) {
		struct kv *field = &identity[k];
		if (!values[k][0] || count < field->fields)
			continue;
		if (count == field->fields && (version < field->version ||
		    (version == field->version && object >= field->object)))
			continue;
		field->fields = count;
		field->version = version;
		field->object = object;
		strcpy(field->val, values[k]);
	}
}

/* 前 4 字节 ASCII + 后 4 字节 hex */
static void decode_gpon_sn(const char *hex, char *out, size_t outlen)
{
	unsigned char raw[8];
	size_t n = strlen(hex), i;

	if (n != 16 || strspn(hex, "0123456789abcdefABCDEF") != n)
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

static void json_string(const char *s)
{
	putchar('"');
	while (s && *s) {
		unsigned char c = (unsigned char)*s++;
		if (c < 0x20 || c >= 0x7f)
			printf("\\u%04x", (unsigned)c);
		else {
			if (c == '"' || c == '\\')
				putchar('\\');
			putchar(c);
		}
	}
	putchar('"');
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

	if (gsn)
		decode_gpon_sn(gsn, gsn_txt, sizeof(gsn_txt));
	printf("{\"status\":\"%s\",\"source\":", err ? "error" : "ok");
	json_string(src);
	printf(",\"sn\":"); json_string(sn);
	printf(",\"mac\":"); json_string(mac);
	printf(",\"gpon_sn\":"); json_string(gsn_txt);
	printf(",\"gpon_sn_hex\":"); json_string(gsn);
	printf(",\"has_gpon_password\":%s", gpw && *gpw ? "true" : "false");
	printf(",\"pon_flag\":"); json_string(pflag);
	printf(",\"pon_mode\":"); json_string(pmode);
	printf(",\"apei\":"); json_string(apei);
	printf(",\"oui\":"); json_string(oui);
	puts("}");
}

static int factory_device(char *path, size_t size)
{
	FILE *mtd = fopen("/proc/mtd", "r");
	char line[256], name[128];
	unsigned int index;
	if (!mtd)
		return 0;
	while (fgets(line, sizeof(line), mtd)) {
		if (sscanf(line, "mtd%u: %*x %*x \"%127[^\"]\"", &index, name) == 2 &&
		    !strcmp(name, "factory")) {
			snprintf(path, size, "/dev/mtd%u", index);
			fclose(mtd);
			return 1;
		}
	}
	fclose(mtd);
	return 0;
}

/* 从 start 严格走记录链，返回链尾偏移，count 输出记录数 */
static long walk_chain(const unsigned char *buf, long sz, long start, int *count)
{
	long p = start;
	int n = 0;

	while (p + 20 <= sz) {
		uint32_t len;

		if (buf[p] != 0x85 || buf[p + 1] != 0x19)
			break;
		if (!(((buf[p + 2] == 1 || buf[p + 2] == 2) && buf[p + 3] == 0xe0) ||
		      (buf[p + 2] == 4 && buf[p + 3] == 0x20)))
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
	char device[32];
	const char *path = NULL;
	int json = 0, i, found;
	FILE *f;
	long sz, off, start, end;
	unsigned char *buf, *dest;
	struct object_name *names;
	size_t name_count;
	int records = 0, decoded = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--json"))
			json = 1;
		else if (argv[i][0] != '-' && !path)
			path = argv[i];
		else
			return 1;
	}

	if (!path) {
		if (!factory_device(device, sizeof(device))) {
			if (json)
				print_json("factory", "");
			else
				fprintf(stderr, "找不到 factory 分区\n");
			return 1;
		}
		path = device;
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
	dest = malloc(MAX_DEST + 1);
	if (!buf || !dest || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		fclose(f);
		free(buf);
		free(dest);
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
		start = best;
		end = walk_chain(buf, sz, start, &records);
	}

	names = calloc(records, sizeof(*names));
	if (!names) {
		free(buf);
		free(dest);
		if (json)
			print_json("memory", path);
		return 1;
	}
	name_count = index_names(buf, start, end, names);
	for (off = start; off + 20 <= end;) {
		unsigned char type;
		uint32_t len, usize, id, version;
		const struct object_name *name;
		long plen;

		type = buf[off + 2];
		len = rd32(buf + off + 4);
		id = rd32(buf + off + 12);
		version = rd32(buf + off + 16);

		name = bsearch(&(struct object_name){ .id = id }, names, name_count,
			       sizeof(*names), by_id);
		if (type == 2 && len > 0x44 && name && name->factory) {
			unsigned char *pl = buf + off + 0x44;

			usize = rd32(buf + off + 0x1c);
			plen = (long)len - 0x44;
			if (pl[0] == 0x78 && plen > 6) {
				unsigned long dlen = (usize && usize < MAX_DEST) ? usize : MAX_DEST;
				unsigned long slen = (unsigned long)plen - 6;

				if (puff(dest, &dlen, pl + 2, &slen) == 0) {
					dest[dlen] = 0;
					parse_uci((char *)dest, version, id);
					decoded++;
				}
			} else {
				memcpy(dest, pl, plen);
				dest[plen] = 0;
				parse_uci((char *)dest, version, id);
				decoded++;
			}
		}
		off += (long)((len + 3) & ~3u);
	}

	free(names);
	found = kv_get("SerialNumber") || kv_get("brmac") || kv_get("GponSN");
	if (!json) {
		printf("分区: %s  记录: %d  出厂配置: %d\n", path, records, decoded);
		const char *keys[] = {"SerialNumber", "brmac", "GponSN", "pon_flag", "pon_mode", NULL};
		for (i = 0; keys[i]; i++)
			if (kv_get(keys[i]))
				printf("  %-20s = %s\n", keys[i], kv_get(keys[i]));
	} else {
		print_json(found ? NULL : "identity", path);
	}

	free(buf);
	free(dest);
	return found ? 0 : 2;
}
