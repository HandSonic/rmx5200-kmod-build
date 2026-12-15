/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BATSOH_MODEL_H
#define BATSOH_MODEL_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

struct bsm_values {
	unsigned int pct, fcc, qmax, rm, counter, full;
	unsigned int cycles;
};

static inline int bsm_calc(unsigned int design, unsigned int pct,
			   unsigned int soc, struct bsm_values *out)
{
	if (design < 100 || design > 100000 || pct < 1 || pct > 100 || soc > 100)
		return -ERANGE;
	out->pct = pct;
	out->fcc = design * pct / 100;
	out->qmax = out->fcc * 1043 / 1000;
	out->rm = out->fcc * soc / 100;
	out->counter = out->rm * 1000;
	out->full = out->fcc * 1000;
	out->cycles = 0;
	return 0;
}

static inline int bsm_number(const char *text, unsigned int *result)
{
	unsigned int val = 0;

	if (!text || !*text)
		return -EINVAL;
	for (; *text; ++text) {
		unsigned int digit = *text - '0';

		if (digit > 9 || val > (2147483647U - digit) / 10)
			return -EINVAL;
		val = val * 10 + digit;
	}
	*result = val;
	return 0;
}

struct bsm_out {
	char *buf;
	size_t len, cap;
};

static inline int bsm_append(struct bsm_out *dst, const char *text)
{
	size_t n = strlen(text);

	if (dst->len >= dst->cap || n >= dst->cap - dst->len)
		return -EOVERFLOW;
	memcpy(dst->buf + dst->len, text, n);
	dst->len += n;
	dst->buf[dst->len] = 0;
	return 0;
}

static inline int bsm_uint(struct bsm_out *dst, unsigned int value)
{
	char temp[16];

	snprintf(temp, sizeof(temp), "%u", value);
	return bsm_append(dst, temp);
}

/* Data belongs to the caller. Never edit a buffer owned by the driver. */
static inline int bsm_event_select(char *data, const struct bsm_values *v,
				   char *buf, size_t cap, unsigned int required,
				   unsigned int *matched)
{
	static const char *const keys[] = {
		"POWER_SUPPLY_CHARGE_COUNTER=", "POWER_SUPPLY_CHARGE_FULL=",
		"POWER_SUPPLY_SOH=", "POWER_SUPPLY_CYCLE_COUNT="
	};
	const unsigned int values[] = { v->counter, v->full, v->pct, v->cycles };
	struct bsm_out out = { buf, 0, cap };
	char *row;
	unsigned int seen = 0;

	while ((row = strsep(&data, "\n")) != NULL) {
		int i;

		for (i = 0; i < 4; i++) {
			size_t n = strlen(keys[i]);
			unsigned int old;

			if (!(required & (1U << i)) || strncmp(row, keys[i], n))
				continue;
			if ((seen & (1U << i)) || bsm_number(row + n, &old))
				return -EINVAL;
			seen |= 1U << i;
			if (bsm_append(&out, keys[i]) ||
			    bsm_uint(&out, values[i]))
				return -EOVERFLOW;
			break;
		}
		if (i == 4 && bsm_append(&out, row))
			return -EOVERFLOW;
		if (data && bsm_append(&out, "\n"))
			return -EOVERFLOW;
	}
	if (matched)
		*matched = seen;
	return seen && (matched || seen == required) ? (int)out.len : -EINVAL;
}

static inline int bsm_event(char *data, const struct bsm_values *v,
			    char *buf, size_t cap)
{
	return bsm_event_select(data, v, buf, cap, 3, NULL);
}

struct bsm_columns {
	unsigned int qmax, soh, rm, fcc, count, cycle;
};

static inline int bsm_columns_from_header(char *header, struct bsm_columns *c)
{
	char *field;

	memset(c, 0, sizeof(*c));
	while ((field = strsep(&header, ",")) != NULL) {
		unsigned int *slot;

		++c->count;
		if (!strcmp(field, "chg_cycle"))
			slot = &c->cycle;
		else if (!strcmp(field, "batt_qmax"))
			slot = &c->qmax;
		else if (!strcmp(field, "batt_soh"))
			slot = &c->soh;
		else if (!strcmp(field, "batt_rm"))
			slot = &c->rm;
		else if (!strcmp(field, "batt_fcc"))
			slot = &c->fcc;
		else
			continue;
		if (*slot)
			return -EINVAL;
		*slot = c->count;
	}
	return c->qmax && c->soh && c->rm && c->fcc ? 0 : -EINVAL;
}

/* Only replace a known numeric mirror. Leave control values and units intact. */
static inline int bsm_cycle_column(char *data, unsigned int count,
				   unsigned int index, unsigned int actual,
				   unsigned int wanted, char *buf, size_t cap)
{
	struct bsm_out out = { buf, 0, cap };
	unsigned int n = 0, old;
	size_t len = strlen(data);
	int newline = len && data[len - 1] == '\n';
	char *field;

	if (newline)
		data[len - 1] = 0;
	if (!index || index > count || strchr(data, '\n') || strchr(data, '\r'))
		return -EINVAL;
	while ((field = strsep(&data, ",")) != NULL) {
		if (n++ && bsm_append(&out, ","))
			return -EOVERFLOW;
		if (n == index) {
			if (bsm_number(field, &old) || old != actual)
				return -EINVAL;
			if (bsm_uint(&out, wanted))
				return -EOVERFLOW;
		} else if (bsm_append(&out, field)) {
			return -EOVERFLOW;
		}
	}
	if (n != count)
		return -EINVAL;
	if (newline && bsm_append(&out, "\n"))
		return -EOVERFLOW;
	return (int)out.len;
}

static inline int bsm_csv(char *data, const struct bsm_values *v,
			  const struct bsm_columns *cols, unsigned int raw_qmax,
			  char *buf, size_t cap)
{
	struct bsm_out out = { buf, 0, cap };
	unsigned int cnt = 0, first = 0, split = 0;
	char *field;
	size_t len = strlen(data);
	int newline = len && data[len - 1] == '\n';

	if (newline)
		data[len - 1] = 0;
	if (strchr(data, '\n') || strchr(data, '\r'))
		return -EINVAL;

	while ((field = strsep(&data, ",")) != NULL) {
		unsigned int val = 0;
		int changed = 1;

		if (cnt++ && bsm_append(&out, ","))
			return -EOVERFLOW;
		if (cols) {
			if (cnt == cols->qmax)
				val = v->qmax;
			else if (cnt == cols->soh)
				val = v->pct;
			else if (cnt == cols->rm)
				val = v->rm;
			else if (cnt == cols->fcc)
				val = v->fcc;
			else
				changed = 0;
		} else if (cnt == 4) {
			if (!raw_qmax || raw_qmax > 200000 ||
			    bsm_number(field, &first) || !first || first >= raw_qmax)
				return -EINVAL;
			split = (unsigned int)(((unsigned long long)v->qmax * first +
						raw_qmax / 2) / raw_qmax);
			if (!split || split >= v->qmax)
				return -ERANGE;
			val = split;
		} else if (cnt == 5) {
			unsigned int second;

			if (bsm_number(field, &second) || second != raw_qmax - first)
				return -EINVAL;
			val = v->qmax - split;
		} else {
			changed = 0;
		}
		if (changed ? bsm_uint(&out, val) : bsm_append(&out, field))
			return -EOVERFLOW;
	}
	if (cnt != (cols ? cols->count : 19))
		return -EINVAL;
	if (newline && bsm_append(&out, "\n"))
		return -EOVERFLOW;
	return (int)out.len;
}
#endif
