#ifndef ODYSSEY_FRONTEND_H
#define ODYSSEY_FRONTEND_H

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#define MAX_STARTUP_ATTEMPTS 7

extern int yb_max_query_size;
extern int yb_wait_timeout;

char *yb_prepare_server_key(char *stmt_name, int stmt_name_len,
			    char *query_string, int query_string_len,
			    int *server_key_len);
void yb_lru_on_new_insert(od_server_t *server, yb_od_hash_64_t yb_stmt_hash,
			  od_hashmap_elt_t *server_key_desc);
void yb_lru_on_cache_hit(od_server_t *server, yb_od_hash_64_t yb_stmt_hash,
			 od_hashmap_elt_t *server_key_desc);

__attribute__((format(printf, 4, 0)))
static inline machine_msg_t *od_frontend_error_msg(od_client_t *client,
						   machine_msg_t *stream,
						   char *code, char *fmt,
						   va_list args)
{
	char *msg = malloc(yb_max_query_size + 1);
	if (msg == NULL)
		return NULL;
	msg[yb_max_query_size] = '\0';
	int msg_len;
	msg_len = od_snprintf(msg, yb_max_query_size,
			      "odyssey: %s%.*s: ", client->id.id_prefix,
			      (signed)sizeof(client->id.id), client->id.id);
	msg_len +=
		od_vsnprintf(msg + msg_len, yb_max_query_size - msg_len, fmt, args);
	machine_msg_t *ret = kiwi_be_write_error(stream, code, msg, msg_len);
	free(msg);
	return ret;
}

__attribute__((format(printf, 4, 0)))
static inline machine_msg_t *od_frontend_fatal_msg(od_client_t *client,
						   machine_msg_t *stream,
						   char *code, char *fmt,
						   va_list args)
{
	char *msg = malloc(yb_max_query_size + 1);
	if (msg == NULL)
		return NULL;

	msg[yb_max_query_size] = '\0';
	int msg_len;
	msg_len = od_snprintf(msg, yb_max_query_size,
			      "odyssey: %s%.*s: ", client->id.id_prefix,
			      (signed)sizeof(client->id.id), client->id.id);
	msg_len +=
		od_vsnprintf(msg + msg_len, yb_max_query_size - msg_len, fmt, args);
	machine_msg_t *ret = kiwi_be_write_error_fatal(stream, code, msg, msg_len);
	free(msg);
	return ret;
}

__attribute__((format(printf, 4, 0)))
static inline machine_msg_t *od_frontend_fatal_msg_forward(od_client_t *client,
						   machine_msg_t *stream,
						   char *code, char *fmt,
						   va_list args)
{
	char *msg = malloc(yb_max_query_size + 1);
	if (msg == NULL)
		return NULL;
	msg[yb_max_query_size] = '\0';
	int msg_len = od_vsnprintf(msg, yb_max_query_size, fmt, args);
	machine_msg_t *ret = kiwi_be_write_error_fatal(stream, code, msg, msg_len);
	free(msg);
	return ret;
}

__attribute__((format(printf, 4, 5)))
static inline machine_msg_t *od_frontend_errorf(od_client_t *client,
						machine_msg_t *stream,
						char *code, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	machine_msg_t *msg;
	msg = od_frontend_error_msg(client, stream, code, fmt, args);
	va_end(args);
	return msg;
}

__attribute__((format(printf, 3, 0)))
static inline machine_msg_t *od_frontend_info_msg(od_client_t *client,
						  machine_msg_t *stream,
						  char *fmt, va_list args)
{
	char *msg = malloc(yb_max_query_size + 1);
	if (msg == NULL)
		return NULL;
	msg[yb_max_query_size] = '\0';
	int msg_len;
	msg_len = od_snprintf(msg, yb_max_query_size,
			      "odyssey: %s%.*s: ", client->id.id_prefix,
			      (signed)sizeof(client->id.id), client->id.id);
	msg_len +=
		od_vsnprintf(msg + msg_len, yb_max_query_size - msg_len, fmt, args);
	machine_msg_t *ret = kiwi_be_write_notice_info(stream, msg, msg_len);
	free(msg);
	return ret;
}

__attribute__((format(printf, 3, 4)))
static inline machine_msg_t *
od_frontend_infof(od_client_t *client, machine_msg_t *stream, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	machine_msg_t *msg;
	msg = od_frontend_info_msg(client, stream, fmt, args);
	va_end(args);
	return msg;
}

int od_frontend_info(od_client_t *, char *, ...)
	__attribute__((format(printf, 2, 3)));
int od_frontend_error(od_client_t *, char *, char *, ...)
	__attribute__((format(printf, 3, 4)));
int od_frontend_fatal(od_client_t *, char *, char *, ...)
	__attribute__((format(printf, 3, 4)));
int od_frontend_fatal_forward(od_client_t *, char *, char *, ...)
	__attribute__((format(printf, 3, 4)));
void od_frontend(void *);
extern bool yb_od_frontend_close_disconnected_server(od_client_t *client,
						     char *context);
extern int yb_execute_on_control_connection(od_client_t *,
					    int (*)(od_client_t *,
						    od_server_t *));
extern int yb_auth_via_auth_backend(od_client_t *client);
extern int yb_drain_parse_queue_till_sync(od_server_t *server,
					  od_client_t *client);

#endif /* ODYSSEY_FRONTEND_H */
