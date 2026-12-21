#ifndef ODYSSEY_DEPLOY_H
#define ODYSSEY_DEPLOY_H

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include "common_const.h"

int od_deploy(od_client_t *, char *);

/* YB: Store the client context that Postgres returned for this client. */
int yb_handle_ycm_internal_client_context_pkt(od_client_t *client,
					      machine_msg_t *msg);

#endif /* ODYSSEY_DEPLOY_H */
