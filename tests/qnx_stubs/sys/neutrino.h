#ifndef BASTION_TEST_QNX_NEUTRINO_H
#define BASTION_TEST_QNX_NEUTRINO_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define ND_LOCAL_NODE 0
#define _NTO_SIDE_CHANNEL 0
#define SIGEV_PULSE_PRIO_INHERIT 0
#define BASTION_TEST_SIGEV_PULSE_INIT(event, connection, priority, pulse_code, value) \
    do {                                                                              \
        (void)(connection);                                                           \
        (void)(priority);                                                             \
        (event)->sigev_notify = SIGEV_SIGNAL;                                         \
        (event)->sigev_signo = (pulse_code);                                          \
        (event)->sigev_value.sival_int = (value);                                    \
    } while (0)
#define SIGEV_PULSE_INIT(event, connection, priority, pulse_code, value) \
    BASTION_TEST_SIGEV_PULSE_INIT(                                       \
        event, connection, priority, pulse_code, value)

struct _pulse {
    int code;
    union sigval value;
};

struct _msg_info {
    int unused;
};

int ChannelCreate(unsigned flags);
int ChannelDestroy(int channel_id);
int ConnectAttach(uint32_t node, pid_t pid, int channel_id,
                  unsigned index, int flags);
int ConnectDetach(int connection_id);
int MsgReceivePulse(int channel_id, struct _pulse *pulse, size_t pulse_size,
                    const struct _msg_info *info);
int MsgSendPulse(int connection_id, int priority, int code, int value);
uint64_t ClockCycles(void);
timer_t TimerCreate(clockid_t clock_id, const struct sigevent *event);
int TimerDestroy(timer_t timer_id);

#endif
