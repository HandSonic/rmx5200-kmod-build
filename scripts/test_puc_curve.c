// SPDX-License-Identifier: GPL-2.0
/* Replay actual callback and parameter operations on private memory. */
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
struct kernel_param;
struct kernel_param_ops {
	int (*set)(const char *, const struct kernel_param *);
	int (*get)(char *, const struct kernel_param *);
};
#define module_param_cb(a,b,c,d)
#define MODULE_PARM_DESC(a,b)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,y) ((x) = (y))
#define atomic_read(x) (*(x))
#define atomic_inc(x) (++*(x))
#define pr_info(...) do { if (0) printf(__VA_ARGS__); } while (0)
#define kaddr_valid(x) ((x) != 0)
#define puc_lock(flags) (*(flags) = 0)
#define puc_unlock(flags) ((void)(flags))
#define puc_poison(why) (puc_poisoned = 1)
#define puc_skip(reason, ...) (-(reason))
static int ladder_hook, ladder_vbat = 4570;
static int puc_calls, puc_patch, puc_poisoned, g_desc_off;
static bool ladder_force, ladder_probe, puc_kp_ok = true;
#include "puc.inc"
typedef u32 step[5];
_Static_assert(sizeof(unsigned long) == 8, "64-bit slots required");
_Static_assert(sizeof(step) == PUC_ROW_SZ, "wrong stride");
struct desc { step *rows; u32 n; };
struct strategy { struct desc *desc; u32 level; };
static int simulate(step *rows, u32 n, u32 level)
{
	struct desc desc = {rows,n};
	struct strategy obj = {&desc,level};
	struct pt_regs regs = {{(unsigned long)&obj}};
	return puc_pre(NULL, &regs);
}
static void reset_ladder(void)
{
	int done, skip;
	unsigned long addr;
	ladder_hook=0;
	puc_restore_all_locked(&done,&skip,&addr);
	assert(!skip && !puc_saved_n);
}
static void configure(const char *csv)
{
	char buf[512];
	assert(!curve_ops.set(csv,NULL));
	int len=curve_ops.get(buf,NULL);
	buf[len-1]=0;
	assert(!strcmp(buf,csv));
}
#ifdef REPLAY_CAPTURE
int main(void)
{
	char csv[512];
	unsigned int id,n;
	int fields;
	if (scanf("%d %d %511s",&ladder_hook,&ladder_vbat,csv)!=3)
		return 2;
	int ladder=ladder_hook;
	while ((fields=scanf("%u %u",&id,&n))==2) {
		step rows[PUC_MAXROWS], original[PUC_MAXROWS], first[PUC_MAXROWS];
		if (!n || n>PUC_MAXROWS)
			return 2;
		for (u32 i=0;i<n;i++)
			for (int j=0;j<5;j++)
				if (scanf("%u",&rows[i][j])!=1)
					return 2;
		size_t bytes=n*sizeof(step);
		memcpy(original,rows,bytes);
		ladder_hook=ladder;
		configure(csv);
		int rc=simulate(rows,n,0);
		char stat[64];
		assert(curve_stat_ops.get(stat,NULL)>0);
		memcpy(first,rows,bytes);
		for (u32 i=0;i<n;i++) {
			assert(simulate(rows,n,i)==rc);
			assert(!memcmp(rows,first,bytes));
			if (curve_n) assert(curve_level==i);
		}
		printf("%u %d %u",id,rc,curve_n);
		for (u32 i=0;i<n;i++) {
			assert(rows[i][0]==original[i][0] && rows[i][3]==original[i][3] && rows[i][4]==original[i][4]);
			printf(" %u/%u",rows[i][1],rows[i][2]);
		}
		putchar('\n');
		configure("0");
		reset_ladder();
		assert(!memcmp(rows,original,bytes));
	}
	return fields==EOF && !ferror(stdin) ? 0 : 2;
}
#else
int main(void)
{
	char csv[512],buf[512];
	int k=0;
	step rows[22],original[22];
	for (int i=0; i<CURVE_COUNT; i++)
		k+=sprintf(csv+k,"%s500",i?",":"");
	configure("0");
	puc_kp_ok=false;
	assert(curve_ops.set(csv,NULL)==-ENODEV);
	puc_kp_ok=true;
	configure(csv);
	const char *bad[]={"","0,0","00","1","600,","0500,500","500,550","549,500",
			   "10950,500","50000000000000000","-500,500","500\n0"};
	for (u32 i=0;i<ARRAY_SIZE(bad);i++)
		assert(curve_ops.set(bad[i],NULL)==-EINVAL);
	assert(curve_on);
	strcpy(buf,csv);
	strcat(buf,",500");
	assert(curve_ops.set(buf,NULL)==-EINVAL);
	for (u32 t=0; t<ARRAY_SIZE(curve_sizes); t++) {
		u32 n=curve_sizes[t];
		size_t bytes=n*sizeof(step);
		for (u32 i=0;i<n;i++) {
			u32 j=curve_index(n,i);
			rows[i][0]=11000;
			rows[i][1]=i==n-1?4570:j<13?curve_mv[j]:4560;
			rows[i][2]=curve_factory(n,i);
			rows[i][3]=i==n-1;
			rows[i][4]=i==0 && n>=21?30:0;
		}
		memcpy(original,rows,bytes);
		ladder_hook=0;
		configure("0");
		assert(!simulate(rows,n,0) && !memcmp(rows,original,bytes));
		configure(csv);
		for (u32 i=0;i<n;i++) {
			assert(!simulate(rows,n,i) && curve_n==n && curve_level==i && rows[i][2]==500);
			int len=curve_stat_ops.get(buf,NULL);
			buf[len]=0;
			unsigned int a,b,v;
			assert(sscanf(buf,"%u %u %u",&a,&b,&v)==3 && a==n && b==i && v==500);
		}
		assert(!simulate(rows,n,n) && !curve_n && !memcmp(rows,original,bytes));
		assert(!simulate(rows,n,0) && curve_n==n);
		assert(simulate(rows,0,0)==-3 && !curve_n);
		/* Untrusted length: invalidate the snapshot without reading past it. */
		memcpy(rows,original,bytes);
		assert(!simulate(rows,n,0) && curve_n==n);
		configure(csv);
		assert(curve_n==n);
		configure("0");
		assert(!memcmp(rows,original,bytes));
		configure(csv);
		assert(!simulate(rows,n,0) && curve_n==n);
		rows[0][2]=700;
		configure("0");
		assert(rows[0][2]==700);
		rows[0][2]=original[0][2];
		assert(!memcmp(rows,original,bytes));
		ladder_vbat=4580;
		for (int order=0;order<2;order++) {
			ladder_hook=1;
			assert(!simulate(rows,n,0) && rows[n-1][1]==4580);
			configure(csv);
			assert(!simulate(rows,n,0) && rows[n-1][1]==4580 && rows[n-1][2]==500);
			if (order==0) {
				configure("0");
				assert(rows[n-1][1]==4580 && rows[n-1][2]==original[n-1][2]);
				reset_ladder();
			} else {
				reset_ladder();
				assert(!simulate(rows,n,0) && rows[n-1][1]==4570 && rows[n-1][2]==500);
				configure("0");
			}
			assert(!memcmp(rows,original,bytes));
		}
	}
	puts("PASS both switch orders, 76 steps, invalid profiles, stale match, restore");
	return 0;
}
#endif
