#ifndef ODYSSEY_DEPLOY_H
#define ODYSSEY_DEPLOY_H

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include "common_const.h"

int od_deploy(od_client_t *, char *);

/* YB: Store the client context that Postgres built for this client. */
int yb_client_set_context(od_client_t *client, const char *data, size_t len);

#endif /* ODYSSEY_DEPLOY_H */
