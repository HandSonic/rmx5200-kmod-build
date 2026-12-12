// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include "../batsoh_model.h"

int main(void)
{
	struct bsm_values v;
	struct bsm_columns cols;
	char header[] = ",batt_qmax,batt_soh,gauge_car_c,batt_rm,batt_fcc,aux";
	char bad_header[] = ",batt_qmax,batt_rm,batt_fcc,batt_rm,batt_soh";
	char log[] = ",6500,91,12345,1650,6000,42\n";
	char short_log[] = ",6500,91,12345";
	char bcc[] = "10,10,-3,3257,3262,-3,4632,355,100,0,0,0,0,0,0,0,0,0,0";
	char mismatch[] = "10,10,-3,3257,3261,-3,4632,355,100,0,0,0,0,0,0,0,0,0,0";
	char sample[] = "POWER_SUPPLY_NAME=battery\nPOWER_SUPPLY_CHARGE_FULL_DESIGN=7000000\n"
			"POWER_SUPPLY_CHARGE_FULL=7000000\nPOWER_SUPPLY_CHARGE_COUNTER=1900000\n";
	char missing[] = "POWER_SUPPLY_NAME=battery\n";
	char bad[] = "POWER_SUPPLY_CHARGE_COUNTER=a\nPOWER_SUPPLY_CHARGE_FULL=1\n";
	char duplicate[] = "POWER_SUPPLY_CHARGE_COUNTER=0\nPOWER_SUPPLY_CHARGE_FULL=1\n"
			   "POWER_SUPPLY_CHARGE_FULL=1\n";
	char overflow[] = "POWER_SUPPLY_CHARGE_COUNTER=100\nPOWER_SUPPLY_CHARGE_FULL=100\n";
	char out[4096];
	unsigned int p, s;

	for (p = 1; p <= 100; p++) {
		for (s = 0; s <= 100; s++) {
			assert(!bsm_calc(7000, p, s, &v));
			assert(v.fcc == p * 70 && v.full == 70000 * p);
			assert(v.rm <= v.fcc && v.counter == v.rm * 1000);
			assert(v.rm == 70 * p * s / 100);
		}
	}
	assert(bsm_calc(7000, 0, 100, &v) < 0);
	assert(bsm_calc(7000, 101, 100, &v) < 0);
	assert(bsm_calc(7000, 75, 101, &v) < 0);
	assert(bsm_calc(0, 75, 100, &v) < 0);
	assert(!bsm_calc(7000, 75, 33, &v));
	assert(v.qmax == 5475 && v.rm == 1732);
	assert(bsm_columns_from_header(bad_header, &cols) < 0);
	assert(!bsm_columns_from_header(header, &cols));
	assert(bsm_csv(log, &v, &cols, 0, out, sizeof(out)) > 0);
	assert(!strcmp(out, ",5475,75,12345,1732,5250,42\n"));
	assert(bsm_csv(short_log, &v, &cols, 0, out, sizeof(out)) < 0);
	assert(bsm_csv(bcc, &v, NULL, 6519, out, sizeof(out)) > 0);
	assert(!strcmp(out, "10,10,-3,2735,2740,-3,4632,355,100,0,0,0,0,0,0,0,0,0,0"));
	assert(bsm_csv(mismatch, &v, NULL, 6519, out, sizeof(out)) < 0);
	assert(bsm_event(sample, &v, out, sizeof(out)) > 0);
	assert(!strcmp(out, "POWER_SUPPLY_NAME=battery\nPOWER_SUPPLY_CHARGE_FULL_DESIGN=7000000\n"
		       "POWER_SUPPLY_CHARGE_FULL=5250000\nPOWER_SUPPLY_CHARGE_COUNTER=1732000\n"));
	assert(bsm_event(missing, &v, out, sizeof(out)) < 0);
	assert(bsm_event(bad, &v, out, sizeof(out)) < 0);
	assert(bsm_event(duplicate, &v, out, sizeof(out)) < 0);
	assert(bsm_event(overflow, &v, out, 10) == -EOVERFLOW);
	puts("PASS: 10100 capacity cases, log, BCC, uevent, malformed input, bounds");
	return 0;
}
