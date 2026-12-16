/*-------------------------------------------------------------------------
 *
 * sinval.h
 *	  POSTGRES shared cache invalidation communication definitions.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/storage/sinval.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef SINVAL_H
#define SINVAL_H

#include <signal.h>

/* YB includes */
#include <sys/types.h>

#include "storage/relfilelocator.h"

/*
 * We support several types of shared-invalidation messages:
 *	* invalidate a specific tuple in a specific catcache
 *	* invalidate all catcache entries from a given system catalog
 *	* invalidate a relcache entry for a specific logical relation
 *	* invalidate all relcache entries
 *	* invalidate an smgr cache entry for a specific physical relation
 *	* invalidate the mapped-relation mapping for a given database
 *	* invalidate any saved snapshot that might be used to scan a given relation
 *	* invalidate a RelationSyncCache entry for a specific relation
 * More types could be added if needed.  The message type is identified by
 * the first "int8" field of the message struct.  Zero or positive means a
 * specific-catcache inval message (and also serves as the catcache ID field).
 * Negative values identify the other message types, as per codes below.
 *
 * Catcache inval events are initially driven by detecting tuple inserts,
 * updates and deletions in system catalogs (see CacheInvalidateHeapTuple).
 * An update can generate two inval events, one for the old tuple and one for
 * the new, but this is reduced to one event if the tuple's hash key doesn't
 * change.  Note that the inval events themselves don't actually say whether
 * the tuple is being inserted or deleted.  Also, since we transmit only a
 * hash key, there is a small risk of unnecessary invalidations due to chance
 * matches of hash keys.
 *
 * Note that some system catalogs have multiple caches on them (with different
 * indexes).  On detecting a tuple invalidation in such a catalog, separate
 * catcache inval messages must be generated for each of its caches, since
 * the hash keys will generally be different.
 *
 * Catcache, relcache, relsynccache, and snapshot invalidations are
 * transactional, and so are sent to other backends upon commit.  Internally
 * to the generating backend, they are also processed at
 * CommandCounterIncrement so that later commands in the same transaction see
 * the new state.  The generating backend also has to process them at abort,
 * to flush out any cache state it's loaded from no-longer-valid entries.
 *
 * smgr and relation mapping invalidations are non-transactional: they are
 * sent immediately when the underlying file change is made.
 *
 * YB Note: For each type of message (identified by id), we store a version
 * number to support interop between different releases during YSQL upgrade.
 * If two releases have different version numbers for a given message type,
 * then it means the given message has changed. A list of messages received
 * from yb-master (via local tserver) cannot be applied if it has a message's
 * id is recognized by this PG backend but its version does not match with
 * this PG backend's own version for the given id. Note that if a new release
 * uses a new hash function such that the value of hash("foo") has changed,
 * a new version is needed because the new hashvalue cannot be applied in a
 * old release PG backend that would have a different hash("foo") value.
 * If the incoming message's id is not recognized by this PG backend but
 * the message's version matches, it should be fine because the id does not
 * exist in this PG backend, which means this PG backend does not have the
 * corresponding catalog cache so the application of the invalidation message
 * is a nop.
 */

typedef struct
{
	int8		id;				/* cache ID --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	Oid			dbId;			/* database ID, or 0 if a shared relation */
	uint32		hashValue;		/* hash value of key for this catcache */
} SharedInvalCatcacheMsg;
#define YbSharedInvalCatcacheMsgVersion 0

#define SHAREDINVALCATALOG_ID	(-1)

typedef struct
{
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	Oid			dbId;			/* database ID, or 0 if a shared catalog */
	Oid			catId;			/* ID of catalog whose contents are invalid */
} SharedInvalCatalogMsg;
#define YbSharedInvalCatalogMsgVersion 0

#define SHAREDINVALRELCACHE_ID	(-2)

typedef struct
{
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	Oid			dbId;			/* database ID, or 0 if a shared relation */
	Oid			relId;			/* relation ID, or 0 if whole relcache */
} SharedInvalRelcacheMsg;
#define YbSharedInvalRelcacheMsgVersion 0

#define SHAREDINVALSMGR_ID		(-3)

typedef struct
{
	/* note: field layout chosen to pack into 16 bytes */
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	int8		backend_hi;		/* high bits of backend procno, if temprel */
	uint16		backend_lo;		/* low bits of backend procno, if temprel */
	RelFileLocator rlocator;	/* spcOid, dbOid, relNumber */
} SharedInvalSmgrMsg;
#define YbSharedInvalSmgrMsgVersion 0

#define SHAREDINVALRELMAP_ID	(-4)

typedef struct
{
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	Oid			dbId;			/* database ID, or 0 for shared catalogs */
} SharedInvalRelmapMsg;
#define YbSharedInvalRelmapMsgVersion 0

#define SHAREDINVALSNAPSHOT_ID	(-5)

typedef struct
{
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	Oid			dbId;			/* database ID, or 0 if a shared relation */
	Oid			relId;			/* relation ID */
} SharedInvalSnapshotMsg;
#define YbSharedInvalSnapshotMsgVersion 0

typedef struct
{
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
} YBSharedInvalMessageHeader;

#define SHAREDINVALRELSYNC_ID	(-6)

typedef struct
{
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	Oid			dbId;			/* database ID */
	Oid			relid;			/* relation ID, or 0 if whole
								 * RelationSyncCache */
} SharedInvalRelSyncMsg;
#define YbSharedInvalRelSyncMsgVersion 0

/*
 * YB: Not an invalidation. A DDL transaction that held global object locks
 * puts one first in the message list of its catalog version. Such a DDL waited
 * for every conflicting lock, so a transaction may apply the list in the
 * middle of its life. A list without one comes from a DDL that took no object
 * locks (an autonomous DDL): see YbWithholdCatalogInvalidation and
 * YbCheckUnlockedDdlsAgainstHeldLocks.
 *
 * The id is far from upstream's so that a new upstream message type does not
 * collide with it. The tserver tells a marked list by this first byte
 * (kYBCLockedDdlInvalMessageId).
 */
#define YB_SHAREDINVALLOCKEDDDL_ID	(-100)

typedef struct
{
	int8		id;				/* type field --- must be first */
	int8		yb_version;		/* version of this type (id) of message ---
								 * must be second */
	pid_t		yb_sender_pid;	/* ID of a process which sent the message ---
								 * must be third */
	bool		full_invalidation;	/* the DDL had too many messages to
									 * list, invalidate everything */
} YbSharedInvalLockedDdlMsg;
#define YbSharedInvalLockedDdlMsgVersion 0

typedef union
{
	int8		id;				/* type field --- must be first */
	YBSharedInvalMessageHeader yb_header;
	SharedInvalCatcacheMsg cc;
	SharedInvalCatalogMsg cat;
	SharedInvalRelcacheMsg rc;
	SharedInvalSmgrMsg sm;
	SharedInvalRelmapMsg rm;
	SharedInvalSnapshotMsg sn;
	SharedInvalRelSyncMsg rs;

	/* YB fields */
	YbSharedInvalLockedDdlMsg yb_ld;
} SharedInvalidationMessage;


/* Counter of messages processed; don't worry about overflow. */
extern PGDLLIMPORT uint64 SharedInvalidMessageCounter;

extern PGDLLIMPORT volatile sig_atomic_t catchupInterruptPending;

extern void SendSharedInvalidMessages(const SharedInvalidationMessage *msgs,
									  int n);
extern void ReceiveSharedInvalidMessages(void (*invalFunction) (SharedInvalidationMessage *msg),
										 void (*resetFunction) (void));

/* signal handler for catchup events (PROCSIG_CATCHUP_INTERRUPT) */
extern void HandleCatchupInterrupt(void);

/*
 * enable/disable processing of catchup events directly from signal handler.
 * The enable routine first performs processing of any catchup events that
 * have occurred since the last disable.
 */
extern void ProcessCatchupInterrupt(void);

extern int	xactGetCommittedInvalidationMessages(SharedInvalidationMessage **msgs,
												 bool *RelcacheInitFileInval);
extern int	inplaceGetInvalidationMessages(SharedInvalidationMessage **msgs,
										   bool *RelcacheInitFileInval);
extern void ProcessCommittedInvalidationMessages(SharedInvalidationMessage *msgs,
												 int nmsgs, bool RelcacheInitFileInval,
												 Oid dbid, Oid tsid);

extern void LocalExecuteInvalidationMessage(SharedInvalidationMessage *msg);

extern bool YbCanApplyMessage(const SharedInvalidationMessage *msg);

/* debugging helper */
extern void YbLogInvalidationMessages(const SharedInvalidationMessage *msgs, int nmsgs);

extern int	YbGetSubGroupInvalMessages(SharedInvalidationMessage **msgs, int subgroup);

#endif							/* SINVAL_H */
