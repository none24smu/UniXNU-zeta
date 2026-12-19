/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026, UniXNU contributors. All rights reserved.
 * D2D to AWDL record layout based on UniXNU-sheng's WifiAwdlCore.h.
 */
#ifndef HAKIOS_AWDL_SERVICES_H
#define HAKIOS_AWDL_SERVICES_H

enum { AWDL_PTR = 12, AWDL_TXT = 16, AWDL_SRV = 33 };

static unsigned
awdl_u16(const uint8_t *p)
{
	return p[0] | ((unsigned)p[1] << 8);
}

static void
awdl_put16(uint8_t *p, unsigned value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

/* The local dictionary uses c00c for _tcp.local. On air c00c
 * means local, and the owner of a PTR is implicit in its target. */
static int
awdl_encode_services(const uint8_t *raw, unsigned length, uint16_t sui,
    uint8_t *out, unsigned capacity, unsigned *written)
{
	static const uint8_t tcp[] = "\004_tcp\005local";
	static const uint8_t arpa[] = "\003ip6\004arpa";
	static const uint8_t types[] = { AWDL_PTR, AWDL_SRV, AWDL_TXT };
	static const struct {
		const char *label;
		uint8_t code;
	} services[] = {
		{ "_airdrop", 7 }, { "_appsvcprepair", 10 }, { "_applicationservicepairing", 10 },
		{ "_airplay", 1 }, { "_raop", 4 },
	};
	uint8_t hashes[32] = {};
	unsigned used = 0;
	*written = 0;
	if (!length) {
		return 0;
	}
	/* Reserve the maximum service bitmap, then compact once. */
	if (capacity < 44) {
		return ENOSPC;
	}
	used = 44;
	for (unsigned pass = 0; pass < sizeof(types); pass++) {
		for (unsigned pos = 0; pos < length;) {
			if (length - pos < 3) {
				return EINVAL;
			}
			const uint8_t *tlv = raw + pos;
			unsigned size = awdl_u16(tlv + 1);
			if (size > length - pos - 3) {
				return EINVAL;
			}
			pos += size + 3;
			/* Browse requests are local filters, not response records. */
			if (*tlv != 2) {
				continue;
			}
			const uint8_t *v = tlv + 3;
			if (size < 10) {
				return EINVAL;
			}
			unsigned key = awdl_u16(v);
			if (key < 3 || key > size - 7 || v[key - 1] || v[key + 1] != 1 ||
			    awdl_u16(v + key + 4) || awdl_u16(v + key + 2) != size - key - 6) {
				return EINVAL;
			}
			uint8_t rr = v[key];
			if (rr != types[pass]) {
				continue;
			}
			const uint8_t *name = v + 2, *value = v + key + 6;
			unsigned n = key - 3, len = size - key - 6;
			if (rr == AWDL_PTR && n == 64 + sizeof(arpa) && !memcmp(name + 64, arpa, sizeof(arpa))) {
				if (len < 4 || len > 66 || value[0] != len - 3 ||
				    value[len - 2] != 0xc0 || value[len - 1] != 0x11) {
					return EINVAL;
				}
				if (capacity - used < len + 4) {
					return ENOSPC;
				}
				out[used] = 0x10;
				awdl_put16(out + used + 1, len + 1);
				out[used + 3] = 3;
				memcpy(out + used + 4, value, len);
				used += len + 4;
				out[used - 1] = 0x0c;
				continue;
			}
			unsigned prefix = rr == AWDL_PTR || !n ? 0 : name[0] + 1u;
			if (prefix > 64 || n < prefix + 3 || name[n - 2] != 0xc0 || name[n - 1] != 0x0c ||
			    name[prefix] != n - prefix - 3) {
				continue;
			}
			unsigned code = 0;
			for (unsigned i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
				if (strlen(services[i].label) == name[prefix] &&
				    !memcmp(name + prefix + 1, services[i].label, name[prefix])) {
					code = services[i].code;
					break;
				}
			}
			if (!code) {
				continue;
			}
			uint8_t crc = 0;
			for (unsigned i = 0; i < n - 2 + sizeof(tcp); i++) {
				crc ^= i < n - 2 ? name[i] : tcp[i - (n - 2)];
				for (unsigned bit = 0; bit < 8; bit++) {
					crc = (uint8_t)((crc << 1) ^ ((crc & 0x80) ? 7 : 0));
				}
			}
			hashes[crc >> 3] |= 1u << (crc & 7);
			if (rr == AWDL_PTR || rr == AWDL_SRV) {
				unsigned start = rr == AWDL_PTR ? 0 : 6;
				if (len < start + 4 || len > start + 66 || value[start] != len - start - 3 ||
				    value[len - 2] != 0xc0 || value[len - 1] != (rr == AWDL_PTR ? 0x27 : 0x11)) {
					return EINVAL;
				}
				if (rr == AWDL_PTR) {
					len -= 2;
				}
			}
			unsigned keep = code == 10 ? n - 2 : prefix;
			unsigned record = 12 + keep + len;
			if (record > capacity - used) {
				return ENOSPC;
			}
			uint8_t *dst = out + used;
			dst[0] = 2;
			awdl_put16(dst + 1, record - 3);
			awdl_put16(dst + 3, keep + 3);
			memcpy(dst + 5, name, keep);
			dst += 5 + keep;
			dst[0] = 0xc0;
			dst[1] = (uint8_t)code;
			dst[2] = rr;
			awdl_put16(dst + 3, len);
			awdl_put16(dst + 5, 0);
			memcpy(dst + 7, value, len);
			used += record;
			if (rr == AWDL_SRV) {
				out[used - 1] = 0x0c;
			}
		}
	}
	memset(out, 0, 12);
	out[0] = 6;
	awdl_put16(out + 6, sui);
	unsigned end = 12;
	for (unsigned i = 0; i < sizeof(hashes); i++) {
		if (hashes[i]) {
			out[8 + i / 8] |= 1u << (i % 8);
			out[end++] = hashes[i];
		}
	}
	awdl_put16(out + 1, end - 3);
	memmove(out + end, out + 44, used - 44);
	*written = end + used - 44;
	return 0;
}

#endif
