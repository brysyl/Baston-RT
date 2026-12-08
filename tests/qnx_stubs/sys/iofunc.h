#ifndef BASTION_TEST_QNX_IOFUNC_H
#define BASTION_TEST_QNX_IOFUNC_H

#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef EOK
#define EOK 0
#endif

typedef struct {
    mode_t mode;
} iofunc_attr_t;

typedef struct {
    iofunc_attr_t *attr;
    off_t offset;
} iofunc_ocb_t;

#define RESMGR_OCB_T iofunc_ocb_t

typedef struct {
    uint16_t xtype;
    uint16_t nbytes;
} _io_read;

typedef struct {
    uint16_t nbytes;
} _io_read_reply;

typedef struct {
    _io_read i;
    _io_read_reply o;
} io_read_t;

struct resmgr_context;
typedef struct resmgr_context resmgr_context_t;

void iofunc_attr_init(
    iofunc_attr_t *attr, mode_t mode, void *owner, void *group);
int iofunc_read_verify(
    resmgr_context_t *context, io_read_t *message,
    RESMGR_OCB_T *ocb, int *nonblock);

#define _IO_XTYPE_MASK UINT16_C(0x00ff)
#define _IO_XTYPE_NONE UINT16_C(0)
#define _IO_SET_READ_NBYTES(context, count) \
    ((void)(context), (void)(count))

#endif
