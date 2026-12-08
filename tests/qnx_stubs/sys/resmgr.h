#ifndef BASTION_TEST_QNX_RESMGR_H
#define BASTION_TEST_QNX_RESMGR_H

#include <stddef.h>
#include <sys/iofunc.h>

typedef struct {
    int nparts_max;
    int msg_max_size;
} resmgr_attr_t;

typedef struct {
    int unused;
} resmgr_connect_funcs_t;

typedef struct {
    int (*read)(resmgr_context_t *, io_read_t *, RESMGR_OCB_T *);
} resmgr_io_funcs_t;

#define _RESMGR_CONNECT_NFUNCS 1
#define _RESMGR_IO_NFUNCS 1
#define _FTYPE_ANY 0
#define _RESMGR_DETACH_ALL 0
#define _RESMGR_NPARTS(count) (count)
#define _RESMGR_PTR(context, pointer, size) \
    ((void)(context), (void)(pointer), (int)(size))

void iofunc_func_init(
    int connect_count, resmgr_connect_funcs_t *connect_functions,
    int io_count, resmgr_io_funcs_t *io_functions);
int resmgr_attach(
    dispatch_t *dispatch, resmgr_attr_t *attributes, const char *path,
    int file_type, int flags,
    resmgr_connect_funcs_t *connect_functions,
    resmgr_io_funcs_t *io_functions, iofunc_attr_t *io_attr);
int resmgr_detach(dispatch_t *dispatch, int id, int flags);

#endif
