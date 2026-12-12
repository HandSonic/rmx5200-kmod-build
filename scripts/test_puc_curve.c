// SPDX-License-Identifier: GPL-2.0
/* Single-threaded replay of the actual PUC callback against in-memory rows. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
struct kprobe;
struct pt_regs { unsigned long regs[1]; };
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, y) ((x) = (y))
#define atomic_read(x) (*(x))
#define atomic_inc(x) (++*(x))
#define atomic_add(n, x) (*(x) += (n))
#define pr_info(...) do { if (0) printf(__VA_ARGS__); } while (0)
#define kaddr_valid(x) ((x) != 0)
#define puc_lock(flags) (*(flags) = 0)
#define puc_unlock(flags) ((void)(flags))
#define puc_poison(why) (puc_poisoned = 1)
#define puc_skip(reason, ...) (-(reason))

static int ladder_hook, ladder_vbat = 4570, ufcs_early_ibus_ma;
static int puc_calls, puc_patch, puc_poisoned, g_desc_off;
static bool ladder_force, ladder_probe;

#include "puc.inc"

typedef u32 step[5];
_Static_assert(sizeof(unsigned long) == 8, "replay requires 64-bit address slots");
_Static_assert(sizeof(step) == PUC_ROW_SZ, "row layout must match driver");

#ifdef REPLAY_CAPTURE
/* Run the callback on a private copy of each device-tree property. */
int main(void)
{
	step rows[PUC_MAXROWS], original[PUC_MAXROWS], first_pass[PUC_MAXROWS];
	unsigned int id, num;
	int fields;

	while ((fields = scanf("%u %u", &id, &num)) == 2) {
		if (!num || num > PUC_MAXROWS)
			return 2;
		for (unsigned int i = 0; i < num; i++) {
			for (int j = 0; j < 5; j++) {
				if (scanf("%u", &rows[i][j]) != 1)
					return 2;
			}
		}
		struct { step *rows; u32 num; } desc = {rows, num};
		unsigned long curve = (unsigned long)&desc;
		struct pt_regs regs = {{(unsigned long)&curve}};
		int restored, skipped, rc;
		unsigned long first_skip;
		size_t bytes = num * sizeof(step);
		memcpy(original, rows, bytes);
		puc_patch = 0;
		ladder_hook = 1;
		rc = puc_pre(NULL, &regs);
		memcpy(first_pass, rows, bytes);
		int count = puc_patch;
		for (int pass = 0; pass < 2; pass++) {
			if (puc_pre(NULL, &regs) != rc || puc_patch != count ||
			    memcmp(first_pass, rows, bytes) || puc_poisoned)
				return 3;
		}
		ladder_hook = 0;
		puc_restore_all_locked(&restored, &skipped, &first_skip);
		if (restored != count || skipped || puc_saved_n || memcmp(rows, original, bytes))
			return 4;
		printf("%u %d %d %d", id, rc, count, restored);
		for (unsigned int i = 0; i < num; i++)
			printf(" %u/%u", first_pass[i][1], first_pass[i][2]);
		putchar('\n');
	}
	return fields == EOF && !ferror(stdin) ? 0 : 2;
}
#else
static void replay(step *rows, u32 num, bool taper)
{
	struct { step *rows; u32 num; } desc = {rows, num};
	unsigned long curve = (unsigned long)&desc;
	struct pt_regs regs = {{(unsigned long)&curve}};
	step original[PUC_MAXROWS], expected[PUC_MAXROWS];
	size_t bytes = num * sizeof(step);
	int restored, skipped, before = puc_patch, count = 0;
	unsigned long first_skip;

	memcpy(original, rows, bytes);
	memcpy(expected, rows, bytes);
	if (taper) {
		for (u32 i = 1; i <= 12; i++)
			expected[i][2] = i == 11 ? 8500 : i == 12 ? 6400 : 10900;
		count = 12;
	}
	ladder_hook = 0;
	assert(puc_pre(NULL, &regs) == 0);
	assert(!memcmp(original, rows, bytes));
	ladder_hook = 1;
	for (int pass = 0; pass < 3; pass++) {
		assert(puc_pre(NULL, &regs) == 0);
		assert(!memcmp(expected, rows, bytes));
		assert(puc_patch == before + count && puc_saved_n == count);
	}
	ladder_hook = 0;
	puc_restore_all_locked(&restored, &skipped, &first_skip);
	assert(restored == count && skipped == 0 && puc_saved_n == 0);
	assert(!memcmp(original, rows, bytes));
}

static void insufficient_space(step *rows, u32 num)
{
	struct { step *rows; u32 num; } desc = {rows, num};
	unsigned long curve = (unsigned long)&desc;
	struct pt_regs regs = {{(unsigned long)&curve}};
	step original[PUC_MAXROWS];
	int before = puc_patch;

	memcpy(original, rows, num * sizeof(step));
	ladder_hook = 1;
	puc_saved_n = PUC_MAXSAVE - 11;
	assert(puc_pre(NULL, &regs) == 0);
	assert(puc_poisoned && puc_saved_n == PUC_MAXSAVE - 11);
	assert(puc_patch == before && !memcmp(original, rows, num * sizeof(step)));
	puc_saved_n = 0;
	puc_poisoned = 0;
	ladder_hook = 0;
}

int main(void)
{
	static const u32 currents[] = {
		10900, 10000, 9100, 8500, 8000, 7500, 7000, 6500, 6400, 6000,
		5600, 5500, 5000, 4800, 4500, 4000, 3500, 3000, 2500, 2000, 1500, 1100
	};
	static const u32 voltages[] = {
		4110, 4120, 4120, 4120, 4330, 4330, 4330, 4330, 4470, 4470,
		4530, 4530, 4530, 4560, 4560, 4560, 4560, 4560, 4560, 4560, 4560, 4570
	};
	step rows[22] = {0};
	for (u32 n = 21; n <= 22; n++) {
		for (u32 i = 0; i < n; i++) {
			rows[i][0] = 11000;
			rows[i][1] = voltages[i];
			rows[i][2] = currents[i];
			rows[i][3] = i == n - 1;
			rows[i][4] = i == 0 ? 30 : 0;
		}
		if (n == 21) {
			rows[20][1] = 4570;
			rows[20][2] = 1700;
		}
		replay(rows, n, true);
		insufficient_space(rows, n);
		rows[1][2] = 10900;
		replay(rows, n, false);
		rows[1][2] = 10000;
		rows[0][4] = 60;
		replay(rows, n, false);
		rows[0][4] = 30;
		rows[n - 1][2] += 50;
		replay(rows, n, false);
		rows[n - 1][2] -= 50;
		rows[10][0] = 9000;
		replay(rows, n, false);
		rows[10][0] = 11000;
		ladder_vbat = 4600;
		replay(rows, n, true);
		ladder_vbat = 4570;
	}
	replay(rows + 13, 9, false);
	step warm[] = {{11000, 4120, 1800, 0, 0}, {11000, 4130, 500, 1, 0}};
	replay(warm, ARRAY_SIZE(warm), false);
	assert(!puc_poisoned);
	puts("PASS: matched curves, near misses, voltage preservation, capacity, repeat and restore");
	return 0;
}
#endif
