/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * CBOR maps: a small encoder for telemetry and reported state (definite
 * lengths, as fleet-server and canonical CBOR expect), and readers for the
 * desired state.
 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zcbor_decode.h>

#include "fleet_internal.h"

/* ---- encoder ------------------------------------------------------------- */

static size_t head_len(uint64_t v)
{
	return v < 24 ? 1 : v <= 0xff ? 2 : v <= 0xffff ? 3 : v <= 0xffffffff ? 5 : 9;
}

static void put_head(uint8_t *p, uint8_t major, uint64_t v)
{
	major <<= 5;
	if (v < 24) {
		p[0] = major | v;
	} else if (v <= 0xff) {
		p[0] = major | 24;
		p[1] = v;
	} else if (v <= 0xffff) {
		p[0] = major | 25;
		sys_put_be16(v, &p[1]);
	} else if (v <= 0xffffffff) {
		p[0] = major | 26;
		sys_put_be32(v, &p[1]);
	} else {
		p[0] = major | 27;
		sys_put_be64(v, &p[1]);
	}
}

/* Appends head + body as one item; fails the whole map if it does not fit. */
static int put(struct fleet_map *m, uint8_t major, uint64_t v, const void *body, size_t len)
{
	size_t need = head_len(v) + len;

	if (m->err) {
		return m->err;
	}
	if (m->len + need > sizeof(m->buf)) {
		m->err = -ENOMEM;
		return m->err;
	}
	put_head(&m->buf[m->len], major, v);
	if (len) {
		memcpy(&m->buf[m->len + head_len(v)], body, len);
	}
	m->len += need;
	return 0;
}

static int put_key(struct fleet_map *m, const char *key)
{
	size_t n = strlen(key);
	int err = put(m, 3, n, key, n);

	if (!err) {
		m->count++;
	}
	return err;
}

/* Key and value go in together or not at all. */
#define ENTRY(m, key, value_expr)                                                          \
	({                                                                                 \
		size_t _len = (m)->len;                                                    \
		uint16_t _count = (m)->count;                                              \
		int _err = put_key(m, key);                                                \
		_err = _err ?: (value_expr);                                               \
		if (_err) {                                                                \
			(m)->len = _len;                                                   \
			(m)->count = _count;                                               \
		}                                                                          \
		_err;                                                                      \
	})

void fleet_map_init(struct fleet_map *m)
{
	m->len = 0;
	m->count = 0;
	m->err = 0;
}

static int put_int(struct fleet_map *m, int64_t v)
{
	return v >= 0 ? put(m, 0, (uint64_t)v, NULL, 0) : put(m, 1, (uint64_t)(-1 - v), NULL, 0);
}

int fleet_map_int(struct fleet_map *m, const char *key, int64_t value)
{
	return ENTRY(m, key, put_int(m, value));
}

/* A float: head byte 0xfa (float32) or 0xfb (float64), then big-endian bits. */
static int put_fixed(struct fleet_map *m, uint8_t head, const uint8_t *be, size_t n)
{
	if (m->err) {
		return m->err;
	}
	if (m->len + 1 + n > sizeof(m->buf)) {
		m->err = -ENOMEM;
		return m->err;
	}
	m->buf[m->len] = head;
	memcpy(&m->buf[m->len + 1], be, n);
	m->len += 1 + n;
	return 0;
}

static int put_float(struct fleet_map *m, float v)
{
	uint32_t bits;
	uint8_t be[4];

	memcpy(&bits, &v, sizeof(bits));
	sys_put_be32(bits, be);
	return put_fixed(m, 0xfa, be, sizeof(be));
}

int fleet_map_float(struct fleet_map *m, const char *key, float value)
{
	return ENTRY(m, key, put_float(m, value));
}

static int put_double(struct fleet_map *m, double v)
{
	uint64_t bits;
	uint8_t be[8];

	memcpy(&bits, &v, sizeof(bits));
	sys_put_be64(bits, be);
	return put_fixed(m, 0xfb, be, sizeof(be));
}

int fleet_map_double(struct fleet_map *m, const char *key, double value)
{
	return ENTRY(m, key, put_double(m, value));
}

int fleet_map_bool(struct fleet_map *m, const char *key, bool value)
{
	return ENTRY(m, key, put(m, 7, value ? 21 : 20, NULL, 0));
}

int fleet_map_str(struct fleet_map *m, const char *key, const char *value)
{
	size_t n = strlen(value);

	return ENTRY(m, key, put(m, 3, n, value, n));
}

int fleet_map_bytes(struct fleet_map *m, const char *key, const void *data, size_t len)
{
	return ENTRY(m, key, put(m, 2, len, data, len));
}

static int put_raw(struct fleet_map *m, const void *cbor, size_t len)
{
	if (m->err) {
		return m->err;
	}
	if (m->len + len > sizeof(m->buf)) {
		m->err = -ENOMEM;
		return m->err;
	}
	memcpy(&m->buf[m->len], cbor, len);
	m->len += len;
	return 0;
}

int fleet_map_cbor(struct fleet_map *m, const char *key, const void *cbor, size_t len)
{
	return ENTRY(m, key, put_raw(m, cbor, len));
}

int fleet_map_finish(const struct fleet_map *m, const struct fleet_map *front, uint8_t *out,
		     size_t size, size_t *len)
{
	uint16_t count = m->count + (front ? front->count : 0);
	size_t hl = head_len(count);
	size_t total = hl + (front ? front->len : 0) + m->len;

	if (m->err || (front && front->err)) {
		return -ENOMEM;
	}
	if (total > size) {
		return -ENOMEM;
	}
	put_head(out, 5, count);
	if (front) {
		memcpy(&out[hl], front->buf, front->len);
		hl += front->len;
	}
	memcpy(&out[hl], m->buf, m->len);
	*len = total;
	return 0;
}

/* ---- desired-state readers ----------------------------------------------------- */

int fleet_cbor_find(const uint8_t *cbor, size_t len, const char *key, const uint8_t **val,
		    size_t *val_len)
{
	zcbor_state_t s[4];
	size_t klen = strlen(key);

	if (!cbor || !len) {
		return -ENOENT;
	}
	zcbor_new_decode_state(s, ARRAY_SIZE(s), cbor, len, 1, NULL, 0);
	if (!zcbor_map_start_decode(s)) {
		return -EPROTO;
	}
	while (!zcbor_array_at_end(s)) {
		struct zcbor_string k;
		const uint8_t *start;

		if (!zcbor_tstr_decode(s, &k)) {
			return -EPROTO;
		}
		start = s[0].payload;
		if (!zcbor_any_skip(s, NULL)) {
			return -EPROTO;
		}
		if (k.len == klen && !memcmp(k.value, key, klen)) {
			*val = start;
			*val_len = s[0].payload - start;
			return 0;
		}
	}
	return -ENOENT;
}

static bool value_state(const struct fleet_desired *d, const char *key, zcbor_state_t *s,
			size_t n)
{
	const uint8_t *v;
	size_t vlen;

	if (!d || fleet_cbor_find(d->cbor, d->len, key, &v, &vlen)) {
		return false;
	}
	zcbor_new_decode_state(s, n, v, vlen, 1, NULL, 0);
	return true;
}

bool fleet_desired_int(const struct fleet_desired *d, const char *key, int64_t *out)
{
	zcbor_state_t s[2];

	return value_state(d, key, s, ARRAY_SIZE(s)) && zcbor_int64_decode(s, out);
}

bool fleet_desired_double(const struct fleet_desired *d, const char *key, double *out)
{
	zcbor_state_t s[2];
	int64_t i;

	if (!value_state(d, key, s, ARRAY_SIZE(s))) {
		return false;
	}
	if (zcbor_float_decode(s, out)) {
		return true;
	}
	/* A failed decode leaves the state at the value: try it as an integer. */
	if (zcbor_int64_decode(s, &i)) {
		*out = (double)i;
		return true;
	}
	return false;
}

bool fleet_desired_bool(const struct fleet_desired *d, const char *key, bool *out)
{
	zcbor_state_t s[2];

	return value_state(d, key, s, ARRAY_SIZE(s)) && zcbor_bool_decode(s, out);
}

bool fleet_desired_str(const struct fleet_desired *d, const char *key, char *out, size_t size)
{
	zcbor_state_t s[2];
	struct zcbor_string str;

	if (!value_state(d, key, s, ARRAY_SIZE(s)) || !zcbor_tstr_decode(s, &str) ||
	    str.len >= size) {
		return false;
	}
	memcpy(out, str.value, str.len);
	out[str.len] = '\0';
	return true;
}
