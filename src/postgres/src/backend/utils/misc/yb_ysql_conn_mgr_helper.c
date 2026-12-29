/*-------------------------------------------------------------------------
 *
 * yb_ysql_conn_mgr_helper.c
 * Utilities for Ysql Connection Manager/Yugabyte (Postgres layer) integration
 * that have to be defined on the PostgreSQL side.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License.  You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *	  src/backend/utils/misc/yb_ysql_conn_mgr_helper.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>
#include <float.h>
#include <sys/shm.h>
#include <unistd.h>

#include "access/htup_details.h"
#include "access/xact.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_type.h"
#include "catalog/pg_yb_role_profile.h"
#include "commands/dbcommands.h"
#include "common/ip.h"
#include "common/pg_yb_conn_mgr_protocol.h"
#include "common/string.h"
#include "libpq/libpq-be.h"
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "postmaster/postmaster.h"
#include "storage/dsm_impl.h"
#include "storage/procarray.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/backend_status.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/guc_hooks.h"
#include "utils/syscache.h"
#include "yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_stats.h"
#include "yb_ysql_conn_mgr_helper.h"

/* Max size of string that can be stored in shared memory */
#define SHMEM_MAX_STRING_LEN NAMEDATALEN

/* Max number of session parameters that can be stored in shared memory */
#ifdef YB_GUC_SUPPORT_VIA_SHMEM
#define DEFAULT_SHMEM_ARR_LEN 2
#else
#define DEFAULT_SHMEM_ARR_LEN 0
#endif

/*
 * 0666 sets the access permissions of the memory segment (rwx).
 * IPC_CREAT tells the system to create a new memory segment for the shared
 * memory. IPC_EXCL tells system to throw error if the shared memory with given
 * key is already present.
 */
#define YB_CREATE_SHMEM_FLAG 0666 | IPC_EXCL | IPC_CREAT

bool		yb_is_auth_backend = false;
bool		yb_is_client_ysqlconnmgr = false;
bool		yb_is_parallel_worker = false;

enum YbSessionParameterUpdateRst
{
	SHMEM_RESIZE_NEEDED,
	ERROR_WHILE_STORING_SESSION_PARAMETER,
	NEED_TO_ADD_NEW_ELEMENT_IN_SHMEM_ARRAY,
	SUCCESSFULLY_UPDATED_SHMEM_VALUE
};

bool
YbIsClientYsqlConnMgr()
{
	return IsYugaByteEnabled() && yb_is_client_ysqlconnmgr;
}

/*
 * The connection manager sets the addr and port together, so the addr alone
 * decides, the same way pg_stat_activity does.
 */
bool
YbHasConnMgrLogicalClientAddr(void)
{
	return YbIsClientYsqlConnMgr() &&
		yb_ycm_logical_client_info.client_addr[0] != '\0';
}

/* As above, for the address the logical client connected to. */
bool
YbHasConnMgrServerAddr(void)
{
	return YbIsClientYsqlConnMgr() &&
		yb_ycm_logical_client_info.server_addr[0] != '\0';
}

bool		yb_conn_mgr_is_auth_passthrough_backend = false;

bool
YbIsAuthPassthroughInProgress(struct Port *port)
{
	return YbIsClientYsqlConnMgr() && YbIsAuthPassthroughControlBackend() &&
		   port != NULL && port->yb_is_auth_passthrough_req;
}

/*
 * GH #19781: FATAL or ERROR packet leads to a broken physical connection.
 * Therefore, in auth passthrough, instead of FATAL/ERROR packet, WARNING packet
 * along with FatalForLogicalConnection packet is used.
 */
int
YbAuthFailedErrorLevel(const bool auth_passthrough)
{
	return (YbIsClientYsqlConnMgr() && auth_passthrough == true) ? WARNING :
																   FATAL;
}

int
attach_shmem(int shmem_id, char **shmem_ptr)
{
	*shmem_ptr = shmat(shmem_id, NULL, 0);
	if (*shmem_ptr == (void *) -1)
	{
		int			save_errno = errno;

		ereport(WARNING,
				(errmsg("error at shmat for shared memory segment with id %d",
						shmem_id),
				 errdetail("%s", strerror(save_errno))));
		return -1;
	}
	return 0;
}

int
detach_shmem(int shmem_id, void *shmem_ptr)
{
	if (shmdt(shmem_ptr) == -1)
	{
		int			save_errno = errno;

		ereport(WARNING,
				(errmsg("error at shmdt for shared memory segment with id %d",
						shmem_id),
				 errdetail("%s", strerror(save_errno))));
		return -1;
	}
	return 0;
}

struct YbYsqlConnMgrShmemHeader
{
	/*
	 * Length of the array used to store the session parameter in the shared
	 * memory. It it the maximum number of session parameters that can be stored
	 * in the shared memory. If the number of changed session parameters exceede
	 * this value, then the shared memory will be resized to appropriate value
	 * (increasing the array len value).
	 */
	uint32_t	session_parameter_array_len;

	Oid			database;
	Oid			user;
	bool		is_superuser;
	char		rolename[SHMEM_MAX_STRING_LEN];
};

struct YbShmemSessionParameter
{
	char		name[SHMEM_MAX_STRING_LEN];
	char		value[SHMEM_MAX_STRING_LEN];
};

/*
 * List (linked list) of changed session parameters for the current transaction.
 */
struct YbChangedSessionParametersList
{
	/*
	 * TODO (janand) GH #18301 Use the index of the GUC list instead of string,
	 * to enhance the performance.
	 */
	char		session_parameter_name[SHMEM_MAX_STRING_LEN];
	struct YbChangedSessionParametersList *next;
};

struct YbChangedSessionParametersList *yb_changed_session_parameters = NULL;

int			yb_logical_client_shmem_key = -1;

int
get_shmem_size(const int array_len)
{
	return (sizeof(struct YbYsqlConnMgrShmemHeader) +
			sizeof(struct YbShmemSessionParameter) * array_len);
}

void
YbCleanChangedSessionParameters()
{
	struct YbChangedSessionParametersList *temp_list;

	while (yb_changed_session_parameters != NULL)
	{
		temp_list = yb_changed_session_parameters->next;
		free(yb_changed_session_parameters);
		yb_changed_session_parameters = temp_list;
	}
}

void
YbAddToChangedSessionParametersList(const char *session_parameter_name)
{
	if (session_parameter_name == NULL || yb_logical_client_shmem_key == -1)
		return;

	/*
	 * Length of `session_parameter_name` should be less than
	 * SHMEM_MAX_STRING_LEN.
	 */
	if (strlen(session_parameter_name) >= SHMEM_MAX_STRING_LEN)
	{
		/*
		 * TODO (janand) GH #18302 Handle this exception at the Ysql Conn Mgr
		 * side.
		 */
		ereport(WARNING,
				(errmsg("unable to store session parameter %s in shared memory",
						session_parameter_name),
				 errdetail("Length of session parameter "
						   "(%d) exceeds the max limit (%d).",
						   (int) (strlen(session_parameter_name)),
						   SHMEM_MAX_STRING_LEN)));
		return;
	}

	struct YbChangedSessionParametersList *temp_list;

	/* Check whether the session parameter is already present in the list */
	for (temp_list = yb_changed_session_parameters; temp_list != NULL;
		 temp_list = temp_list->next)
	{
		if (strncmp(temp_list->session_parameter_name, session_parameter_name,
					SHMEM_MAX_STRING_LEN) == 0)
			return;
	}

	temp_list = (struct YbChangedSessionParametersList *)
		malloc(sizeof(struct YbChangedSessionParametersList));
	strncpy(temp_list->session_parameter_name, session_parameter_name,
			SHMEM_MAX_STRING_LEN);
	temp_list->next = yb_changed_session_parameters;
	yb_changed_session_parameters = temp_list;
}

#ifdef YB_GUC_SUPPORT_VIA_SHMEM
static int
change_array_len_in_shmem(const key_t shmem_id, const uint32_t new_array_size)
{
	char	   *shmem_ptr;

	if (attach_shmem(shmem_id, &shmem_ptr) < 0)
		return -1;

	memcpy(shmem_ptr + offsetof(struct YbYsqlConnMgrShmemHeader,
								session_parameter_array_len),
		   &new_array_size, sizeof(new_array_size));

	if (detach_shmem(shmem_id, shmem_ptr) == -1)
		return -1;

	return 0;
}

static int
yb_shmem_resize(const key_t shmem_id, const long new_array_size)
{
	struct shmid_ds buf;
	int			result = shmctl(shmem_id, IPC_STAT, &buf);

	if (result < 0)
	{
		int			save_errno = errno;

		ereport(WARNING,
				(errmsg("error at shmctl for shared memory with key %d while resizing the shared memory",
						shmem_id),
				 errdetail("%s", strerror(save_errno))));
		return -1;
	}

	buf.shm_segsz = get_shmem_size(new_array_size);
	result = shmctl(shmem_id, IPC_SET, &buf);
	if (result < 0)
	{
		int			save_errno = errno;

		ereport(WARNING,
				(errmsg("error at shmctl for shared memory with key %d while resizing the shared memory",
						shmem_id),
				 errdetail("%s", strerror(save_errno))));
		return -1;
	}

	if (change_array_len_in_shmem(shmem_id, new_array_size) != 0)
		return -1;

	ereport(DEBUG5,
			(errmsg("resized shared memory size with id %d", shmem_id)));
	return 0;
}

static int32_t
check_resize_needed(const int shmem_id)
{
	/*
	 * TODO (janand) GH #18303 Compare the shared parameter names in present in
	 * shared memory and `shmem_parameter_list`, to find the accurate value.
	 */
	int			max_length_needed = 0;
	int			length_updates = 0;
	int			length_shmem = 0;

	char	   *shmem_ptr;

	if (attach_shmem(shmem_id, &shmem_ptr) == -1)
		return -1;

	struct YbYsqlConnMgrShmemHeader shmem_header;

	memcpy(&shmem_header, shmem_ptr, sizeof(struct YbYsqlConnMgrShmemHeader));

	struct YbShmemSessionParameter *shmem_parameter_list;

	shmem_parameter_list = (struct YbShmemSessionParameter *)
		(shmem_ptr + sizeof(struct YbYsqlConnMgrShmemHeader));

	/* Find the used up length in the array  */
	for (int i = 0;
		 (strncmp(shmem_parameter_list[i].name, "",
				  SHMEM_MAX_STRING_LEN) != 0) &&
		 i < shmem_header.session_parameter_array_len;
		 i++, length_shmem++);

	/* Find the max number of elements needed in the array   */
	for (struct YbChangedSessionParametersList *temp_list =
		 yb_changed_session_parameters;
		 temp_list != NULL; temp_list = temp_list->next, length_updates++);

	max_length_needed = length_updates + length_shmem;

	unsigned long max_length_supported = shmem_header.session_parameter_array_len;

	if (detach_shmem(shmem_id, shmem_ptr) == -1)
		return -1;

	return ((max_length_supported <= max_length_needed) ?
			2 * max_length_needed :
			0);
}

static int
resize_shmem_if_needed(const key_t shmem_id)
{
	/* TODO (janand) GH #18304 Add a java test for resizing the shared memory */
	int			resize_needed = check_resize_needed(shmem_id);

	if (resize_needed == -1)
		return -1;

	if (resize_needed > 0 && (yb_shmem_resize(shmem_id, resize_needed) == -1))
	{
		int			save_errno = errno;

		ereport(WARNING,
				(errmsg("error while resizing the shared memory segment with key %d",
						shmem_id),
				 errdetail("%s", strerror(save_errno))));
		return -1;
	}

	return 0;
}

static int
update_session_parameter_value(struct YbShmemSessionParameter *shmem_parameter_list,
							   const char *session_parameter_name,
							   const uint32_t max_array_len,
							   uint32_t *shmem_itr)
{
	for (*shmem_itr = 0; *shmem_itr < max_array_len;
		 *shmem_itr = *shmem_itr + 1)
	{
		if (strncmp(shmem_parameter_list[*shmem_itr].name,
					session_parameter_name, SHMEM_MAX_STRING_LEN) == 0)
		{
			/*
			 * TODO: Use GetConfigOptionValues instead of
			 * GetConfigOptionByName.
			 */
			char	   *value = GetConfigOptionByName(session_parameter_name,
													  NULL, false);

			if (strlen(value) >= SHMEM_MAX_STRING_LEN)
			{
				ereport(WARNING,
						(errmsg("value `%s` for session parameter %s "
								"exceeds the max allowable length",
								value, session_parameter_name)));
				return ERROR_WHILE_STORING_SESSION_PARAMETER;
			}

			/* copy the client context to the shared memory */
			strncpy(shmem_parameter_list[*shmem_itr].value, value,
					SHMEM_MAX_STRING_LEN);
			return SUCCESSFULLY_UPDATED_SHMEM_VALUE;
		}

		if (strncmp(shmem_parameter_list[*shmem_itr].name, "",
					SHMEM_MAX_STRING_LEN) == 0)
			return NEED_TO_ADD_NEW_ELEMENT_IN_SHMEM_ARRAY;
	}

	ereport(WARNING,
			(errmsg("unable to add the session parameter %s in shared memory"
					session_parameter_name),
			 errdetail("Need to resize the array.")));
	return SHMEM_RESIZE_NEEDED;
}

static int
add_session_parameter(struct YbShmemSessionParameter *shmem_parameter_list,
					  const char *session_parameter_name,
					  const uint32_t shmem_itr)
{
	Assert(strncmp(shmem_parameter_list[shmem_itr].name, "",
				   SHMEM_MAX_STRING_LEN) == 0);

	char	   *value = GetConfigOptionByName(session_parameter_name, NULL, false);

	if (strlen(value) >= SHMEM_MAX_STRING_LEN)
	{
		ereport(WARNING,
				(errmsg("value `%s` for session parameter %s exceeds "
						"the max allowable length",
						value, session_parameter_name)));
		return -1;
	}

	strncpy(shmem_parameter_list[shmem_itr].name, session_parameter_name,
			SHMEM_MAX_STRING_LEN);
	strncpy(shmem_parameter_list[shmem_itr].value, value, SHMEM_MAX_STRING_LEN);
	return 0;
}

static void
update_session_parameters(struct YbShmemSessionParameter *shmem_parameter_list,
						  const uint32_t max_shmem_array_size)
{
	for (struct YbChangedSessionParametersList *temp_list =
		 yb_changed_session_parameters;
		 temp_list != NULL; temp_list = temp_list->next)
	{
		char	   *session_parameter_name = temp_list->session_parameter_name;
		uint32_t	shmem_itr = 0;
		int			rc = update_session_parameter_value(shmem_parameter_list,
														session_parameter_name,
														max_shmem_array_size,
														&shmem_itr);

		switch (rc)
		{
			case SHMEM_RESIZE_NEEDED:
				/*
				 * TODO (janand): Needs to be resized
				 * Unexpected situation.
				 */
				Assert(false);
				break;

			case ERROR_WHILE_STORING_SESSION_PARAMETER:
				/* Error while storing the session parameter */
				ereport(WARNING,
						(errmsg("unable to store the session parameter %s",
								session_parameter_name)));
				break;

			case NEED_TO_ADD_NEW_ELEMENT_IN_SHMEM_ARRAY:
				/* Need to add a new element in the array. */
				if (add_session_parameter(shmem_parameter_list,
										  session_parameter_name,
										  shmem_itr) < 0)
					ereport(WARNING,
							(errmsg("unable to store the session parameter %s",
									session_parameter_name)));
				break;

			case SUCCESSFULLY_UPDATED_SHMEM_VALUE:
				/* Session parameter is updated successfully. */
				ereport(DEBUG5,
						(errmsg("successfully stored the session parameter %s",
								session_parameter_name)));
				break;

			default:
				/* Invalid state */
				Assert(false);
		}
	}
}
#endif

/*
 *						YbUpdateSharedMemory
 * Update the session parameter key-value parameter stored in session
 * parameters. Resize the shared memory block if needed.
 * NOTE: This function will only be called on `COMMIT`.
 */
void
YbUpdateSharedMemory()
{
#ifdef YB_GUC_SUPPORT_VIA_SHMEM
	if (yb_logical_client_shmem_key == -1)
	{
		/*
		 * yb_changed_session_parameters can only be present if
		 * yb_logical_client_shmem_key is set
		 */
		Assert(yb_changed_session_parameters == NULL);
		return;
	}

	int			shmem_id = yb_logical_client_shmem_key;

	yb_logical_client_shmem_key = -1;

	if (yb_changed_session_parameters == NULL)
		return;

	if (resize_shmem_if_needed(shmem_id) < 0)
		return;

	char	   *shmem_ptr;

	if (attach_shmem(shmem_id, &shmem_ptr) < 0)
		return;

	struct YbYsqlConnMgrShmemHeader shmem_header;

	memcpy(&shmem_header, shmem_ptr, sizeof(shmem_header));

	update_session_parameters((struct YbShmemSessionParameter *)
							  (shmem_ptr +
							   sizeof(struct YbYsqlConnMgrShmemHeader)),
							  shmem_header.session_parameter_array_len);

	detach_shmem(shmem_id, shmem_ptr);
#endif
}

int
yb_shmem_get(const Oid user, const char *user_name, bool is_superuser,
			 const Oid database)
{
	int			shmem_id;
	char	   *shmem_ptr;

	if (strlen(user_name) >= SHMEM_MAX_STRING_LEN)
	{
		/*
		 * Use FATAL, to avoid any edge case of allocating any incorrect
		 * privilege.
		 */
		ereport(FATAL,
				(errmsg("length of the user name '%s' is exceeds the "
						"max supported length",
						user_name)));
	}

	shmem_id = shmget(IPC_PRIVATE, get_shmem_size(DEFAULT_SHMEM_ARR_LEN),
					  YB_CREATE_SHMEM_FLAG);
	if (shmem_id <= 0)
		return -1;

	/* Get the memory ptr */
	if (attach_shmem(shmem_id, &shmem_ptr) < 0)
		return -1;

	struct YbYsqlConnMgrShmemHeader tmp = {
		.session_parameter_array_len = DEFAULT_SHMEM_ARR_LEN,
		.database = database,
		.user = user,
		.is_superuser = is_superuser
	};

	memcpy(shmem_ptr,
		   &tmp,
		   sizeof(struct YbYsqlConnMgrShmemHeader));

	strncpy(((struct YbYsqlConnMgrShmemHeader *) shmem_ptr)->rolename,
			user_name, SHMEM_MAX_STRING_LEN);

	if (detach_shmem(shmem_id, shmem_ptr) == -1)
		return -1;

	return shmem_id;
}

void
SetSessionParameterFromSharedMemory(key_t client_shmem_key)
{
#ifdef YB_GUC_SUPPORT_VIA_SHMEM
	yb_logical_client_shmem_key = client_shmem_key;

	char	   *shared_memory_ptr;

	if (attach_shmem(yb_logical_client_shmem_key, &shared_memory_ptr) < 0)
		return;

	struct YbYsqlConnMgrShmemHeader shmem_header;

	memcpy(&shmem_header, shared_memory_ptr,
		   sizeof(struct YbYsqlConnMgrShmemHeader));

	struct YbShmemSessionParameter *shmem_parameter_list;

	shmem_parameter_list = (struct YbShmemSessionParameter *)
		(shared_memory_ptr + sizeof(struct YbYsqlConnMgrShmemHeader));

	/*
	 * Due to "pool per user, db combination" setting the user context
	 * is not required.
	 */
#if YB_YSQL_CONN_MGR_POOL_MODE == POOL_PER_DB
	YbSetUserContext(shmem_header.user, shmem_header.is_superuser, shmem_header.rolename);
#endif

	int			shmem_itr;

	for (shmem_itr = 0; shmem_itr < shmem_header.session_parameter_array_len;
		 shmem_itr++)
	{
		if (strncmp(shmem_parameter_list[shmem_itr].name, "",
					SHMEM_MAX_STRING_LEN) == 0)
			break;

		/*
		 * PGC_SUSET - Permissions equal to a super user using a SET statement.
		 * YSQL_CONN_MGR - Mark that the session parameter is loaded from
		 * 		the shared memory.
		 */
		(void) set_config_option(shmem_parameter_list[shmem_itr].name,
								 shmem_parameter_list[shmem_itr].value,
								 PGC_SUSET, YSQL_CONN_MGR, GUC_ACTION_SET,
								 true, 0, false);
	}

	/* Detach the shared memory */
	detach_shmem(client_shmem_key, shared_memory_ptr);
#endif
}

void
DeleteSharedMemory(int client_shmem_key)
{
#ifdef YB_GUC_SUPPORT_VIA_SHMEM
	elog(DEBUG5, "Deleting the shared memory with key %d", client_shmem_key);

	/* Shared memory related to the client id will be removed */
	if (shmctl(client_shmem_key, IPC_RMID, NULL) == -1)
	{
		int			save_errno = errno;

		ereport(WARNING,
				(errmsg("error at shmctl while trying to delete the "
						"shared memory segment"),
				 errdetail("%s", strerror(save_errno))));
	}

	yb_logical_client_shmem_key = -1;
#endif
}

void
YbHandleSetSessionParam(int yb_client_id)
{
	/* This feature is only for Ysql Connection Manager */
	Assert(yb_is_client_ysqlconnmgr);

	/*
	 * Create shared memory segment for the client is handled during the
	 * authentication.
	 */
	if (yb_client_id == 0)
		ereport(FATAL, (errmsg("create shared memory for client is handled "
							   "only during the handling of authentication "
							   "passthrough request")));

	/* Reset all the session parameters */
	ResetAllOptions();

	if (yb_client_id > 0)
		SetSessionParameterFromSharedMemory((key_t) yb_client_id);
	else
		DeleteSharedMemory((key_t) abs(yb_client_id));
}

/*
 * This function does checks that are mentioned in InitializeSessionUserId
 * function present in postinit.c and sets the is_superuser and roleid.
 *
 * Function InitializeSessionUserId can't be used here instead,
 * due to the need of a change in the signature of the function and handling of
 * failures.
 *
 * Checks done in this function:
 *  		1. Does the role exist.
 * 			2. Is the role permitted to login.
 * 			3. Check whether connection limit is exceeded for the role
 *
 * The `session_authorization` GUC is set to the provided rolename to allow the
 * authenticating backend to masquerade as the authenticating user for the
 * purposes of fetching user-specific settings like GUC defaults.
 */
static int8_t
SetLogicalClientUserDetailsIfValid(const char *rolename, bool *is_superuser,
								   Oid *roleid)
{
	HeapTuple	roleTup;
	Form_pg_authid rform;
	int			yb_net_client_connections = 0;
	char	   *rname;

	/* TODO(janand) GH #19951 Do we need support for initializing via OID */
	Assert(rolename != NULL);

	roleTup = SearchSysCache1(AUTHNAME, PointerGetDatum(rolename));
	if (!HeapTupleIsValid(roleTup))
	{
		YbSendFatalForLogicalConnectionPacket();
		ereport(WARNING,
				(errcode(ERRCODE_INVALID_AUTHORIZATION_SPECIFICATION),
				 errmsg("role \"%s\" does not exist", rolename)));

		/* No need to call ReleaseSysCache here since the cache is invalid */
		return -1;
	}

	/* TODO(janand) GH #19951 Do we need support for initializing via OID */
	rform = (Form_pg_authid) GETSTRUCT(roleTup);
	*roleid = rform->oid;
	rname = NameStr(rform->rolname);
	*is_superuser = rform->rolsuper;

	/*
	 * Is role allowed to login at all?
	 */
	if (!rform->rolcanlogin)
	{
		YbSendFatalForLogicalConnectionPacket();
		ereport(WARNING,
				(errcode(ERRCODE_INVALID_AUTHORIZATION_SPECIFICATION),
				 errmsg("role \"%s\" is not permitted to log in", rname)));
		ReleaseSysCache(roleTup);
		return -1;
	}

	/*
	 * yb_num_logical_conn: Stores count for all client connections made to conn mgr.
	 * yb_num_physical_conn_from_ysqlconnmgr: Stores physical connection count created from
	 * conn mgr to yb/database.
	 * CountUserBackends: Function returns total number of backend connections made by given
	 * user(roleid). It will be sum of physical connections from connection manager and direct
	 * connections to yb/database.
	 */
	if (rform->rolconnlimit >= 0 && !rform->rolsuper)
	{
		uint32_t	yb_num_logical_conn = 0,
					yb_num_physical_conn_from_ysqlconnmgr = 0;

		yb_net_client_connections = CountUserBackends(*roleid);

		if (IsYugaByteEnabled() &&
			YbGetNumYsqlConnMgrConnections(-1, *roleid, &yb_num_logical_conn,
										   &yb_num_physical_conn_from_ysqlconnmgr))
		{
			yb_net_client_connections +=
				yb_num_logical_conn - yb_num_physical_conn_from_ysqlconnmgr;

			if (YbIsYsqlConnMgrWarmupModeEnabled())
				yb_net_client_connections = yb_num_logical_conn;
		}

		if (yb_net_client_connections + 1 > rform->rolconnlimit)
		{
			YbSendFatalForLogicalConnectionPacket();
			ereport(WARNING,
					(errcode(ERRCODE_INVALID_AUTHORIZATION_SPECIFICATION),
					 errmsg("too many connections for role \"%s\"", rname)));
			ReleaseSysCache(roleTup);
			return -1;
		}
	}

	SetConfigOption("session_authorization", rolename, PGC_BACKEND,
					PGC_S_OVERRIDE);

	ReleaseSysCache(roleTup);
	return 0;
}

static inline void
send_oid_info(const char oid_type, const int oid)
{
	/* Note:: oid can be 0 here: it is handled by odyssey */
	Assert(YbIsClientYsqlConnMgr());

	StringInfoData buf;

	CHECK_FOR_INTERRUPTS();

	pq_beginmessage(&buf, 'O');
	pq_sendint8(&buf, oid_type);
	pq_sendint32(&buf, oid);
	pq_endmessage(&buf);

	pq_flush();
	CHECK_FOR_INTERRUPTS();
}

static int
YbSendDbRoleOidsAndSetupSharedMemory(Oid database_oid, Oid user,
									 bool is_superuser)
{
	/* Send back database and role oids */
	send_oid_info('d', database_oid);
	send_oid_info('u', user);
	if (database_oid == InvalidOid)
	{
		YbSendFatalForLogicalConnectionPacket();
		ereport(WARNING,
				(errmsg("database \"%s\" does not exist",
						MyProcPort->database_name)));
		return -1;
	}

	if (user == InvalidOid)
	{
		YbSendFatalForLogicalConnectionPacket();
		ereport(WARNING,
				(errmsg("role \"%s\" does not exist", MyProcPort->user_name)));
		return -1;
	}

	/*
	 * Create a shared memory block for a client connection if YB_GUC_SUPPORT_VIA_SHMEM
	 * is enabled. Otherwise don't send any packet and disable the code to delete the
	 * shared memory block in DeleteSharedMemory() based on YB_GUC_SUPPORT_VIA_SHMEM.
	 */
#ifdef YB_GUC_SUPPORT_VIA_SHMEM
	int			new_client_id = yb_shmem_get(user, MyProcPort->user_name, is_superuser, database);

	if (new_client_id > 0)
		ereport(NOTICE, (errhint("shmkey=%d", new_client_id)));
	else
		ereport(FATAL, (errmsg("unable to create the shared memory block")));
#endif
	return 0;
}

int
YbCreateClientId(Oid *database_oid)
{
	bool		is_superuser;
	Oid			user;
	Oid			database;

	/* This feature is only for Ysql Connection Manager */
	Assert(yb_is_client_ysqlconnmgr);

	if (SetLogicalClientUserDetailsIfValid(MyProcPort->user_name, &is_superuser,
										   &user) < 0)
		return -1;

	database = get_database_oid(MyProcPort->database_name, true);
	*database_oid = database;

	YbCheckMyDatabase(MyProcPort->database_name, is_superuser, false, database);

	if (MyProcPort->yb_has_auth_passthrough_finished)
		return -1;

	return YbSendDbRoleOidsAndSetupSharedMemory(database, user, is_superuser);
}

void
YbCreateClientIdWithDatabaseOid(Oid database_oid)
{
	bool		is_superuser;
	Oid			user;

	Assert(database_oid != InvalidOid);

	/* This feature is only for Ysql Connection Manager */
	Assert(yb_is_client_ysqlconnmgr);

	if (SetLogicalClientUserDetailsIfValid(MyProcPort->user_name, &is_superuser,
										   &user) < 0)
		return;

	YbSendDbRoleOidsAndSetupSharedMemory(database_oid, user, is_superuser);
}

/*
 * Set up the logical client after an auth passthrough request authenticated
 * it: create its client id, then apply the GUCs from its startup packet.
 *
 * An ERROR here (for example an invalid value in the startup "options") must
 * fail only this logical connection. Raising it would skip the restore of the
 * control backend's MyProcPort fields, and a FATAL would close the control
 * backend that other clients share. So send it as a
 * FatalForLogicalConnection followed by a WARNING, the same way a failed
 * login is reported. The caller aborts the transaction, which rolls back the
 * GUCs that were already set.
 */
void
YbAuthPassthroughSetupLogicalClient(void)
{
	MemoryContext oldcontext = CurrentMemoryContext;

	Assert(YbIsAuthPassthroughInProgress(MyProcPort));

	PG_TRY();
	{
		Oid			database_oid;

		if (YbCreateClientId(&database_oid) == 0)
			YbAuthPassthroughSetupGUCAndReport(database_oid);
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();

		/*
		 * A reserved name in "options" may have failed this logical
		 * connection already. Report only the first failure, as
		 * process_postgres_switches() does.
		 */
		if (!MyProcPort->yb_has_auth_passthrough_finished)
		{
			MyProcPort->yb_has_auth_passthrough_finished = true;
			YbSendFatalForLogicalConnectionPacket();
			ereport(YbAuthFailedErrorLevel(true /* auth_passthrough */ ),
					(errcode(edata->sqlerrcode),
					 errmsg_internal("%s", edata->message),
					 edata->detail ? errdetail_internal("%s", edata->detail) : 0,
					 edata->hint ? errhint("%s", edata->hint) : 0));
		}
		FreeErrorData(edata);
	}
	PG_END_TRY();
}

/*
 * `FATALFORLOGICALCONNECTION` packet informs the odyssey that the upcoming
 * WARNING packet should be treated as a FATAL packet.
 */
void
YbSendFatalForLogicalConnectionPacket()
{
	Assert(YbIsClientYsqlConnMgr());
	StringInfoData buf;

	CHECK_FOR_INTERRUPTS();

	/*
	 * Conn mgr takes the message after this packet as the client's FATAL, so
	 * the WARNING sent next must not be filtered out. The client's startup
	 * options may have raised client_min_messages above WARNING; conn mgr
	 * would then take the ReadyForQuery for it and wait for another one
	 * forever. Lower it until the auth passthrough transaction ends. Unlike
	 * PGC_S_SESSION, PGC_S_OVERRIDE is not reported to conn mgr when the
	 * transaction rolls it back.
	 */
	if (YbIsAuthPassthroughInProgress(MyProcPort) && IsTransactionState() &&
		client_min_messages > WARNING)
		(void) set_config_option("client_min_messages", "warning",
								 PGC_SUSET, PGC_S_OVERRIDE, GUC_ACTION_LOCAL,
								 true /* changeVal */ , 0 /* elevel */ ,
								 false /* is_reload */ );

	pq_beginmessage(&buf, 'F');
	pq_endmessage(&buf);

	pq_flush();
	CHECK_FOR_INTERRUPTS();
}

void
YbSendConnMgrObjectDropped(char kind, Oid oid)
{
	static bool sent = false;
	StringInfoData buf;

	/*
	 * This is sent at-most-once by a normal backend as well
	 * as parallel workers to their leader.
	 */
	if (sent || !YbIsClientYsqlConnMgr() || whereToSendOutput != DestRemote)
		return;
	sent = true;

	pq_beginmessage(&buf, '7');
	pq_sendbyte(&buf, kind);
	pq_sendint32(&buf, oid);
	pq_endmessage(&buf);
}

bool
yb_is_client_ysqlconnmgr_check_hook(bool *newval, void **extra,
									GucSource source)
{
	/* Allow setting yb_is_client_ysqlconnmgr as false */
	/*
	 * Parallel workers are created and maintained by postmaster. So physical
	 * connections can never be of parallel worker type, therefore it makes no
	 * sense to restore or even do check/assign hooks for ysql connection
	 * manager specific guc variables on parallel worker process.
	 *
	 * Connection manager will also be the client in case the backend is an
	 * auth-backend. These checks are redundant because the auth method won't be
	 * tserver-key and the even though the connection is via the unix socket, we
	 * override the value of SOCKET in case of auth-backend. So we don't need
	 * either of the checks.
	 */
	if (!(*newval) || yb_is_parallel_worker || yb_is_auth_backend)
		return true;

	/* Client needs to be connected on unix domain socket */
	if (MyProcPort->raddr.addr.ss_family != AF_UNIX && !yb_is_auth_backend)
		ereport(FATAL, (errcode(ERRCODE_PROTOCOL_VIOLATION),
						errmsg("%s can only be set if the connection is made "
							   "over unix domain socket or if the backend is "
							   "an authentication backend",
							   YB_YCM_IS_CLIENT_YSQLCONNMGR)));

	/* Authentication method needs to be yb-tserver-key */
	if (!MyProcPort->yb_is_tserver_auth_method)
		ereport(FATAL,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("%s can only be set if the authentication method was "
						"yb-tserver-key",
						YB_YCM_IS_CLIENT_YSQLCONNMGR)));

	return true;
}

void
yb_is_client_ysqlconnmgr_assign_hook(bool newval, void *extras)
{
	yb_is_client_ysqlconnmgr = newval;

	if (MyBackendType != YB_YSQL_CONN_MGR &&
		MyBackendType != YB_YSQL_CONN_MGR_CTRL
		&& YbIsClientYsqlConnMgr())
	{
		if (MyBackendType == B_WAL_SENDER)
			MyBackendType = YB_YSQL_CONN_MGR_WAL_SENDER;
		else
			MyBackendType = YB_YSQL_CONN_MGR;
		/* YB: YB_YSQL_CONN_MGR_CTRL is being set while processing startup packet */
	}

	/*
	 * Parallel workers are created and maintained by postmaster. So physical
	 * connections can never be of parallel worker type, therefore it makes no
	 * sense to perform any ysql connection manager specific operations on it.
	 *
	 * For the auth-backend, we already send the database_oid information to the
	 * client when initializing the shared memory. So we can skip it here.
	 */
	if (yb_is_client_ysqlconnmgr && !yb_is_parallel_worker &&
		!yb_is_auth_backend)
	{
		send_oid_info('d', get_database_oid(MyProcPort->database_name, false));
		send_oid_info('u', get_role_oid(MyProcPort->user_name, false));
		YbSendLogicalClientCacheVersionToFrontend();
	}
}

/*
 * The stats shared-memory segment is created once by tserver at startup and
 * lives for the entire lifetime of this backend, and the environment
 * variables describing it never change. YbGetNumYsqlConnMgrConnections is on
 * the per-connection auth path, so attaching (shmget + shmat) and detaching
 * (shmdt) on every call adds several syscalls plus page-table/TLB work per
 * connection. Attach lazily once and cache the mapping (and the derived
 * pool count) in process-local statics for all subsequent calls. This
 * mirrors how Odyssey caches the same mapping in instance->yb_stats.
 */
static struct ConnectionStats *yb_conn_mgr_stats = NULL;
static int	yb_conn_mgr_max_pools = 0;

static bool
YbAttachYsqlConnMgrStats(void)
{
	if (yb_conn_mgr_stats == NULL)
	{
		const char *stats_shm_key = getenv(YSQL_CONN_MGR_SHMEM_KEY_ENV_NAME);

		/*
		 * If YSQL_CONN_MGR_SHMEM_KEY_ENV_NAME is not set,
		 * Ysql Connection Manager is not enabled on the node.
		 */
		if (stats_shm_key == NULL)
			return false;

		const int32_t shmid = shmget((key_t) atoi(stats_shm_key), 0, 0666);

		if (shmid == -1)
		{
			int			save_errno = errno;

			elog(WARNING,
				 "Unable to attach to the shared memory segment, errno: %d",
				 save_errno);
			return false;
		}

		/* shmat() returns (void *) -1 on failure, not NULL. */
		void	   *addr = shmat(shmid, NULL, 0);

		if (addr == (void *) -1)
		{
			int			save_errno = errno;

			elog(WARNING,
				 "Unable to read the shared memory segment %d, errno: %d",
				 shmid, save_errno);
			return false;
		}

		char *max_pools_char = getenv("FLAGS_ysql_conn_mgr_max_pools");
		if (max_pools_char == NULL)
		{
			ereport(WARNING,
				(errmsg("unable to fetch ysql_conn_mgr_max_pools when "
					"counting active connections")));
			return false;
		}

		yb_conn_mgr_max_pools = atoi(max_pools_char);

		yb_conn_mgr_stats = (struct ConnectionStats *) addr;
	}

	return true;
}

/*
 * If one out of db_oid or user_oid is invalid (invalid entries are marked with -1),
 * calculate number of logical and physical connections across all pools corresponding to the
 * provided valid db_oid or user_oid.
 * If both db_oid and usr_oid are valid, then connections will be calculated for that specific
 * pool.
 *
 * These values are read from the shared memory segment for Ysql Connection
 * Manager stats.
 */
bool
YbGetNumYsqlConnMgrConnections(const Oid db_oid, const Oid user_oid,
							   uint32_t *num_logical_conn,
							   uint32_t *num_physical_conn)
{
	struct ConnectionStats *shmp;

	if (!YbAttachYsqlConnMgrStats())
		return false;
	shmp = yb_conn_mgr_stats;

	/*
	 * Count the number of logical and physical connections associated with
	 * a database/user
	 */
	*num_logical_conn = 0;
	*num_physical_conn = 0;
	for (int32_t itr = 0; itr < yb_conn_mgr_max_pools; ++itr)
	{
		if (shmp[itr].user_oid == -1 ||
			shmp[itr].database_oid == -1)
			continue;

		if (db_oid != -1 && shmp[itr].database_oid != db_oid)
			continue;

		if (user_oid != -1 && shmp[itr].user_oid != user_oid)
			continue;

		/*
		 * TODO (janand) GH #20745 The values of Ysql Connection Manager stats
		 * can get changed while reading the shared memory segment.
		 */
		*num_logical_conn += (shmp[itr].active_clients +
							  shmp[itr].waiting_clients +
							  shmp[itr].queued_clients);
		*num_physical_conn += shmp[itr].active_servers + shmp[itr].idle_servers;
	}

	return true;
}

/*
 * When Connection Manager last started writing its stats, in milliseconds
 * since the epoch. Odyssey stamps this before it writes the pool counts of
 * that sample.
 */
bool
YbGetYsqlConnMgrStatsTimestamp(uint64_t *timestamp_ms)
{
	if (!YbAttachYsqlConnMgrStats())
		return false;
	*timestamp_ms = yb_conn_mgr_stats[0].last_updated_timestamp;
	return true;
}

/*
 * Create a provision to send a ParameterStatus packet back to Connection Manager to
 * change the cached value of a certain GUC variable, outside of the usual
 * ReportGucOption function. This can be useful for some implicit changes to
 * GUC variable values that do not normally send a ParameterStatus packet
 * back to Connection Manager.
 */
void
YbSendParameterStatusForConnectionManager(const char *name, const char *value)
{
	Assert(YbIsClientYsqlConnMgr());

	CHECK_FOR_INTERRUPTS();
	YbSendConnMgrParamStatus(name, value,
							 YB_PARAM_STATUS_USERSET_OR_SUSET_SOURCE_SESSION);

	pq_flush();
	CHECK_FOR_INTERRUPTS();
}

bool
check_yb_conn_mgr_client_addr(char **newval, void **extra, GucSource source)
{
	char	   *clean;
	char	   *ret;

	/* Always allow reset to empty string */
	if ((*newval)[0] == '\0')
		return true;

	/*
	 * Parallel workers are background processes and don't have any client_addr.
	 * Postgres keeps it NULL so does connection manager too.
	 * yb_is_client_ysqlconnmgr may get set before/after yb_ycm_internal_client_addr,
	 * therefore explicitly check for parallel workers.
	 */
	if (!YbIsClientYsqlConnMgr() && !yb_is_parallel_worker)
	{
		GUC_check_errmsg("yb_ycm_internal_client_addr can only be set by "
						 "YSQL Connection Manager");
		return false;
	}

	/* Basic sanity: clean the string of non-ASCII bytes */
	clean = pg_clean_ascii(*newval, MCXT_ALLOC_NO_OOM);
	if (!clean)
		return false;

	ret = guc_strdup(LOG, clean);
	if (!ret)
	{
		pfree(clean);
		return false;
	}

	guc_free(*newval);

	pfree(clean);
	*newval = ret;
	return true;
}

void
assign_yb_conn_mgr_client_addr(const char *newval, void *extra)
{
	/* See comment in check_yb_conn_mgr_client_addr() about parallel workers. */
	if (!YbIsClientYsqlConnMgr() || yb_is_parallel_worker)
		return;

	/*
	 * Readers use the logical client info, not this GUC's storage, so every
	 * value that arrives through the GUC goes there too.
	 */
	strlcpy(yb_ycm_logical_client_info.client_addr, newval,
			sizeof(yb_ycm_logical_client_info.client_addr));

	if (YbIsAuthBackend() || YbIsAuthPassthroughInProgress(MyProcPort))
	{
		/*
		 * Resolve the logical-client hostname once during authentication.
		 */
		if (newval[0] != '\0' && log_hostname)
		{
			struct addrinfo hints;
			struct addrinfo *gai_result;

			MemSet(&hints, 0, sizeof(hints));
			hints.ai_flags = AI_NUMERICHOST;
			hints.ai_socktype = SOCK_STREAM;

			if (getaddrinfo(newval, NULL, &hints, &gai_result) == 0)
			{
				char		remote_hostname[NI_MAXHOST];
				int			ret;

				ret = pg_getnameinfo_all((const struct sockaddr_storage *) gai_result->ai_addr,
										 gai_result->ai_addrlen,
										 remote_hostname, sizeof(remote_hostname),
										 NULL, 0,
										 NI_NAMEREQD);
				freeaddrinfo(gai_result);

				if (ret != 0)
					ereport(WARNING,
							(errmsg_internal("pg_getnameinfo_all() failed: %s",
											 gai_strerror(ret))));
				else
					SetConfigOption("yb_conn_mgr_client_hostname",
									remote_hostname,
									PGC_USERSET, PGC_S_CLIENT);
			}
		}
	}

	yb_pgstat_set_ycm_client_info(newval,
								  NULL,
								  newval[0] == '\0' ? "" : NULL);
}

bool
check_yb_conn_mgr_client_hostname(char **newval, void **extra, GucSource source)
{
	char	   *clean;
	char	   *ret;

	/* Always allow reset to empty string */
	if ((*newval)[0] == '\0')
		return true;

	/*
	 * Parallel workers are background processes and don't have any client_port.
	 * Postgres keeps it NULL so does connection manager too.
	 * yb_is_client_ysqlconnmgr may get set before/after yb_ycm_internal_client_port,
	 * therefore explicitly check for parallel workers.
	 */
	if (!YbIsClientYsqlConnMgr() && !yb_is_parallel_worker)
	{
		GUC_check_errmsg("yb_conn_mgr_client_hostname can only be set by "
						 "YSQL Connection Manager");
		return false;
	}

	/* Only allow clean ASCII chars in the hostname */
	clean = pg_clean_ascii(*newval, MCXT_ALLOC_NO_OOM);
	if (!clean)
		return false;

	ret = guc_strdup(LOG, clean);
	if (!ret)
	{
		pfree(clean);
		return false;
	}

	guc_free(*newval);

	pfree(clean);
	*newval = ret;
	return true;
}

void
assign_yb_conn_mgr_client_hostname(const char *newval, void *extra)
{
	/* See comment in check_yb_conn_mgr_client_hostname() about parallel workers. */
	if (!YbIsClientYsqlConnMgr() || yb_is_parallel_worker)
		return;

	/* See assign_yb_conn_mgr_client_addr(). */
	strlcpy(yb_ycm_logical_client_info.client_hostname, newval,
			sizeof(yb_ycm_logical_client_info.client_hostname));

	yb_pgstat_set_ycm_client_info(NULL, NULL, newval);
}

bool
check_yb_conn_mgr_client_port(int *newval, void **extra, GucSource source)
{
	/* Always allow reset to -1 */
	if (*newval == -1)
		return true;

	/*
	 * Parallel workers are background processes and don't have any client_hostname.
	 * Postgres keeps it NULL so does connection manager too.
	 * yb_is_client_ysqlconnmgr may get set before/after yb_conn_mgr_client_hostname,
	 * therefore explicitly check for parallel workers.
	 */
	if (!YbIsClientYsqlConnMgr() && !yb_is_parallel_worker)
	{
		GUC_check_errmsg("yb_ycm_internal_client_port can only be set by "
						 "YSQL Connection Manager");
		return false;
	}

	return true;
}

void
assign_yb_conn_mgr_client_port(int newval, void *extra)
{
	/* See comment in check_yb_conn_mgr_client_port() about parallel workers. */
	if (!YbIsClientYsqlConnMgr() || yb_is_parallel_worker)
		return;

	yb_pgstat_set_ycm_client_info(NULL, &newval, NULL);
}

/*
 * SHOW reports the logical client info, which is the live value: on attach
 * Ysql Connection Manager overwrites it without going through these GUCs.
 */
const char *
show_yb_conn_mgr_client_addr(void)
{
	return yb_ycm_logical_client_info.client_addr;
}

const char *
show_yb_conn_mgr_client_hostname(void)
{
	return yb_ycm_logical_client_info.client_hostname;
}

/*
 * Only the connection manager may set the server addr and port. See
 * check_yb_conn_mgr_client_addr() about parallel workers. Unlike the client
 * addr, the server addr is not cleaned with pg_clean_ascii(): it is not
 * published to pg_stat_activity, and its only reader, inet_server_addr(),
 * parses it with network_in().
 */
bool
check_yb_conn_mgr_server_addr(char **newval, void **extra, GucSource source)
{
	if ((*newval)[0] == '\0')
		return true;

	if (!YbIsClientYsqlConnMgr() && !yb_is_parallel_worker)
	{
		GUC_check_errmsg("yb_ycm_internal_server_addr can only be set by "
						 "YSQL Connection Manager");
		return false;
	}

	return true;
}

void
assign_yb_conn_mgr_server_addr(const char *newval, void *extra)
{
	if (!YbIsClientYsqlConnMgr() || yb_is_parallel_worker)
		return;

	/* See assign_yb_conn_mgr_client_addr(). */
	strlcpy(yb_ycm_logical_client_info.server_addr, newval,
			sizeof(yb_ycm_logical_client_info.server_addr));
}

const char *
show_yb_conn_mgr_server_addr(void)
{
	return yb_ycm_logical_client_info.server_addr;
}

bool
check_yb_conn_mgr_server_port(int *newval, void **extra, GucSource source)
{
	if (*newval == -1)
		return true;

	if (!YbIsClientYsqlConnMgr() && !yb_is_parallel_worker)
	{
		GUC_check_errmsg("yb_ycm_internal_server_port can only be set by "
						 "YSQL Connection Manager");
		return false;
	}

	return true;
}

/*
 * Sends a YbParameterStatus ('r') packet with the name and value as they are,
 * in the server encoding, which is how Connection Manager stores them.
 */
void
YbSendConnMgrParamStatus(const char *name, const char *val, uint8 flags)
{
	StringInfoData msgbuf;

	pq_beginmessage(&msgbuf, 'r');
	pq_sendbytes(&msgbuf, name, strlen(name) + 1);
	pq_sendbytes(&msgbuf, val, strlen(val) + 1);
	pq_sendbyte(&msgbuf, flags);
	pq_endmessage(&msgbuf);
}

/*
 * Startup parameter names reserved for the connection manager, besides
 * everything with the yb_ycm_internal_ prefix.
 */
static const char *const YbConnMgrReservedStartupParameters[] = {
	/* pg_stat_activity reports it as the logical client's hostname. */
	"yb_conn_mgr_client_hostname",

	/*
	 * Only internal connections, which don't go through the connection
	 * manager, may set it.  ProcessStartupPacket() raises a FATAL for an
	 * invalid value, which would close the shared auth passthrough control
	 * backend.
	 */
	"yb_internal_conn_kind",

	/* Legacy names that guc.c still maps onto reserved parameters. */
	"yb_is_client_ysqlconnmgr",
	"yb_use_tserver_key_auth",
};

/*
 * Whether a startup parameter name is reserved for the connection manager,
 * so a logical client must not send it.
 */
bool
YbIsConnMgrReservedStartupParameter(const char *name)
{
	if (pg_strncasecmp(name, YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX,
					   strlen(YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX)) == 0)
		return true;

	for (int i = 0; i < lengthof(YbConnMgrReservedStartupParameters); i++)
	{
		if (pg_strcasecmp(name, YbConnMgrReservedStartupParameters[i]) == 0)
			return true;
	}

	return false;
}

const char *
YbGetStartupOption(struct Port *port, const char *name)
{
	ListCell   *gucopts;

	gucopts = list_head(port->guc_options);
	while (gucopts)
	{
		char	   *optname;
		char	   *value;

		optname = lfirst(gucopts);
		gucopts = lnext(port->guc_options, gucopts);

		value = lfirst(gucopts);
		gucopts = lnext(port->guc_options, gucopts);

		if (pg_strcasecmp(optname, name) == 0)
			return value;
	}

	return NULL;
}

/*
 * Whether this backend is starting as a Connection Manager pooled server.
 * InitPostgres calls this before it publishes databaseId, while the
 * yb_is_client_ysqlconnmgr GUC is not applied yet, so read the startup
 * parameter the way yb_set_hba_tserver_key does.
 *
 * Auth backends and control backends are not pooled servers: an auth backend
 * connects to the database its client is logging in to, before that client
 * joins any pool, and so stands for a session; control backends sit on the
 * internal connection database, which must not be dropped under them.
 */
bool
YbIsConnMgrPooledServerStartup(struct Port *port)
{
	const char *value;
	bool		result;

	if (!IsYugaByteEnabled() || port == NULL)
		return false;

	if (yb_is_auth_backend || yb_conn_mgr_is_auth_passthrough_backend)
		return false;

	/* Same requirements as yb_is_client_ysqlconnmgr_check_hook. */
	if (port->raddr.addr.ss_family != AF_UNIX ||
		!port->yb_is_tserver_auth_method)
		return false;

	value = YbGetStartupOption(port, YB_YCM_IS_CLIENT_YSQLCONNMGR);
	return value && parse_bool(value, &result) && result;
}

YbYcmLogicalClientInfo yb_ycm_logical_client_info = {
	.client_port = -1,
	.server_port = -1,
};

/*
 * Ysql Connection Manager compares whole structs with memcmp, so there must be
 * no padding. Checking that the size is the sum of the fields' sizes is
 * sufficient.
 */
StaticAssertDecl(sizeof(YbYcmLogicalClientInfo) ==
				 sizeof(yb_ycm_logical_client_info.client_port) +
				 sizeof(yb_ycm_logical_client_info.server_port) +
				 sizeof(yb_ycm_logical_client_info.client_addr) +
				 sizeof(yb_ycm_logical_client_info.client_hostname) +
				 sizeof(yb_ycm_logical_client_info.server_addr),
				 "YbYcmLogicalClientInfo should have no padding");

/*
 * Apply the logical client info that Ysql Connection Manager sends when it
 * attaches a logical client to this backend.
 *
 * The connection manager sends one only when it differs from the last one it
 * sent here, so it is copied as it is, with no comparison. Nothing here
 * touches the catalogs or can fail part-way, so the caller needs no
 * transaction, and the connection manager expects no reply. Info of the
 * wrong length means the two sides disagree on the layout, which no retry
 * fixes, hence FATAL.
 */
void
YbApplyYcmLogicalClientInfo(const char *data, int len)
{
	if (!YbIsClientYsqlConnMgr())
		ereport(FATAL,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("logical client info can only be set by YSQL Connection Manager")));

	if (len != sizeof(yb_ycm_logical_client_info))
		ereport(FATAL,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("invalid ConnMgr logical client info length %d, expected %zu",
						len, sizeof(yb_ycm_logical_client_info))));

	memcpy(&yb_ycm_logical_client_info, data,
		   sizeof(yb_ycm_logical_client_info));

	yb_pgstat_set_ycm_client_info(yb_ycm_logical_client_info.client_addr,
								  &yb_ycm_logical_client_info.client_port,
								  yb_ycm_logical_client_info.client_hostname);
}

/*
 * Put the logical client info back to its initial value. This clears every
 * byte because Ysql Connection Manager compares whole structs, and the assign
 * hooks leave the bytes after a string's terminator as they were.
 */
void
YbResetYcmLogicalClientInfo(void)
{
	memset(&yb_ycm_logical_client_info, 0,
		   sizeof(yb_ycm_logical_client_info));
	yb_ycm_logical_client_info.client_port = -1;
	yb_ycm_logical_client_info.server_port = -1;
}

/*
 * Send the logical client info to Ysql Connection Manager, in a message of its
 * own type, '9'. The connection manager keeps the bytes for the logical client
 * and sends them back in the 'C' subtype of the 'G' packet when that client
 * attaches to a backend.
 */
void
YbSendYcmLogicalClientInfo(void)
{
	StringInfoData buf;

	Assert(YbIsClientYsqlConnMgr());

	pq_beginmessage(&buf, '9');
	pq_sendbytes(&buf, (const char *) &yb_ycm_logical_client_info,
				 sizeof(yb_ycm_logical_client_info));
	pq_endmessage(&buf);
}
