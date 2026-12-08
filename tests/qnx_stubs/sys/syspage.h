#ifndef BASTION_TEST_QNX_SYSPAGE_H
#define BASTION_TEST_QNX_SYSPAGE_H

#include <stdint.h>

struct qtime_entry {
    uint64_t cycles_per_sec;
};

extern struct qtime_entry bastion_test_qtime;
#define SYSPAGE_ENTRY(name) (&bastion_test_qtime)

#endif
