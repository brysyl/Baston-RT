#ifndef BASTION_TEST_QNX_DISPATCH_H
#define BASTION_TEST_QNX_DISPATCH_H

typedef struct dispatch dispatch_t;
typedef struct dispatch_context dispatch_context_t;

dispatch_t *dispatch_create(int flags);
int dispatch_destroy(dispatch_t *dispatch);
dispatch_context_t *dispatch_context_alloc(dispatch_t *dispatch);
void dispatch_context_free(dispatch_context_t *context);
dispatch_context_t *dispatch_block(dispatch_context_t *context);
int dispatch_handler(dispatch_context_t *context);
int dispatch_unblock(dispatch_t *dispatch);

#endif
