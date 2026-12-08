/*-------------------------------------------------------------------------
 *
 *  tablegroup.c
 * 	  Commands to manipulate table groups.
 * 	  Tablegroups are used to create colocation groups for tables.
 *
 *  Copyright (c) YugabyteDB, Inc.
 *
 *  Licensed under the Apache License, Version 2.0 (the "License"); you may not
 *  use this file except in compliance with the License.  You may obtain a copy
 *  of the License at
 *
 *  http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 *  WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 *  License for the specific language governing permissions and limitations
 *  under the License.
 *
 * IDENTIFICATION
 *        src/backend/commands/tablegroup.c
 *
 *------------------------------------------------------------------------------
 */

#include "postgres.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/reloptions.h"
#include "access/sysattr.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xloginsert.h"
#include "catalog/catalog.h"
#include "catalog/dependency.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_database.h"
#include "catalog/pg_depend.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_tablespace.h"
#include "catalog/pg_yb_tablegroup.h"
#include "commands/comment.h"
#include "commands/dbcommands.h"
#include "commands/defrem.h"
#include "commands/seclabel.h"
#include "commands/tablecmds.h"
#include "commands/tablespace.h"
#include "commands/yb_cmds.h"
#include "commands/yb_tablegroup.h"
#include "common/file_perm.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "postmaster/bgwriter.h"
#include "storage/fd.h"
#include "storage/lmgr.h"
#include "storage/standby.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/varlena.h"
#include "yb/yql/pggate/ybc_pggate.h"

Oid			binary_upgrade_next_tablegroup_oid = InvalidOid;
bool		binary_upgrade_next_tablegroup_default = false;

/*
 * Create a table group.
 */
Oid
CreateTableGroup(YbCreateTableGroupStmt *stmt)
{
	Relation	rel;
	Datum		values[Natts_pg_yb_tablegroup];
	bool		nulls[Natts_pg_yb_tablegroup];
	HeapTuple	tuple;
	Oid			tablegroupoid;
	Oid			owneroid;
	Oid			tablespaceoid;
	Acl		   *grpacl = NULL;

	if (!YbTablegroupCatalogExists)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("tablegroup system catalog does not exist")));
	}

	/*
	 * If not superuser check privileges.
	 * Skip the check for implicitly created tablegroup in a colocated database.
	 */
	if (!stmt->implicit && !superuser())
	{
		AclResult	aclresult;

		/*
		 * Check that user has create privs on the database to allow creation
		 * of a new tablegroup.
		 */
		aclresult = object_aclcheck(DatabaseRelationId, MyDatabaseId, GetUserId(), ACL_CREATE);
		if (aclresult != ACLCHECK_OK)
			aclcheck_error(aclresult, OBJECT_DATABASE,
						   get_database_name(MyDatabaseId));
	}

	/*
	 * Disallow users from creating tablegroups in a colocated database.
	 */
	if (MyDatabaseColocated && !stmt->implicit)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot use tablegroups in a colocated database")));

	/*
	 * Check that there is no other tablegroup by this name.
	 */
	if (OidIsValid(get_tablegroup_oid(stmt->tablegroupname, true)))
		ereport(ERROR,
				(errcode(ERRCODE_DUPLICATE_OBJECT),
				 errmsg("tablegroup \"%s\" already exists",
						stmt->tablegroupname)));

	if (stmt->owner)
		owneroid = get_rolespec_oid(stmt->owner, false);
	else
		owneroid = GetUserId();

	if (stmt->tablespacename)
		tablespaceoid = get_tablespace_oid(stmt->tablespacename, false);
	else if (stmt->implicit)
		/* The relation it is created for is in no tablespace. */
		tablespaceoid = InvalidOid;
	else
		tablespaceoid = GetDefaultTablespace(RELPERSISTENCE_PERMANENT, false);

	if (tablespaceoid == GLOBALTABLESPACE_OID)
		/* In all cases disallow placing user relations in pg_global */
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("tablegroups cannot be placed in pg_global tablespace")));

	/*
	 * Insert tuple into pg_tablegroup.
	 */
	rel = table_open(YbTablegroupRelationId, RowExclusiveLock);
	MemSet(nulls, false, sizeof(nulls));

	tablegroupoid = GetNewOidWithIndex(rel, YbTablegroupOidIndexId,
									   Anum_pg_yb_tablegroup_oid);

	values[Anum_pg_yb_tablegroup_grpname - 1] =
		DirectFunctionCall1(namein, CStringGetDatum(stmt->tablegroupname));
	values[Anum_pg_yb_tablegroup_grpowner - 1] = ObjectIdGetDatum(owneroid);

	/* Get default permissions and set up grpacl */
	grpacl = get_user_default_acl(OBJECT_YBTABLEGROUP, owneroid, InvalidOid);
	if (grpacl != NULL)
		values[Anum_pg_yb_tablegroup_grpacl - 1] = PointerGetDatum(grpacl);
	else
		nulls[Anum_pg_yb_tablegroup_grpacl - 1] = true;

	/* Set tablegroup tablespace oid */
	values[Anum_pg_yb_tablegroup_grptablespace - 1] = tablespaceoid;

	/* Generate new proposed grpoptions (text array) */
	/* For now no grpoptions. Will be part of Interleaved */
	nulls[Anum_pg_yb_tablegroup_grpoptions - 1] = true;

	/*
	 * When inserting the tuple into the pg_yb_tablegroup catalog, if YB binary
	 * restore mode or binary upgrade mode is set, use the specified tablegroup
	 * oid stored in binary_upgrade_next_tablegroup_oid instead of generating a
	 * new oid.
	 */
	if (yb_binary_restore || IsBinaryUpgrade)
	{
		/*
		 * The reason to comment out the check below is mainly for supporting
		 * restoring backup of a legacy colocated database to a colocation
		 * database.
		 * We set the YB binary restore mode in ysql_dump for all YB backups.
		 * Since no legacy colocated database contains tablegroup objects,
		 * the backup dumpfile of a legacy colocated database doesn't contain
		 * SQL function calls (binary_upgrade_set_next_tablegroup_oid) to
		 * preserver tablegroup oids.
		 * However, when restoring the dumpfile of a legacy colocated database
		 * to a colocation database, the first CREATE TABLE statement creates
		 * an implicit tablegroup (Colocation GA behaviors).
		 * Since the YB binary restore mode is set, a preserved next tablegroup
		 * oid is expected when creating the tablegroup. Then, the check below
		 * would fail.
		 * As long as we remember to preserve all tablegroup oids,
		 * it is ok to comment out the check as it is purely used as a sanity
		 * check to make sure we preserve tablegroup oids in backup dumpfiles
		 * when we have tablegroup objects.
		 *
		 * TODO: uncomment the check when all customers use colocation, and no
		 * backup from any legacy colocated database is needed to be restored
		 * to a colocation database.
		 */

		/*
		 *	if (!OidIsValid(binary_upgrade_next_tablegroup_oid))
		 *		ereport(ERROR,
		 *				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
		 *				errmsg("pg_yb_tablegroup OID value not set when in binary upgrade mode")));
		 */
		if (OidIsValid(binary_upgrade_next_tablegroup_oid))
		{
			tablegroupoid = binary_upgrade_next_tablegroup_oid;
			binary_upgrade_next_tablegroup_oid = InvalidOid;
		}
	}

	values[Anum_pg_yb_tablegroup_oid - 1] = ObjectIdGetDatum(tablegroupoid);

	tuple = heap_form_tuple(rel->rd_att, values, nulls);

	CatalogTupleInsert(rel, tuple);

	heap_freetuple(tuple);

	if (IsYugaByteEnabled())
	{
		YBCCreateTablegroup(tablegroupoid, tablespaceoid);
	}

	if (tablespaceoid != InvalidOid)
		recordDependencyOnTablespace(YbTablegroupRelationId, tablegroupoid,
									 tablespaceoid);
	recordDependencyOnOwner(YbTablegroupRelationId, tablegroupoid, owneroid);

	/* We keep the lock on pg_yb_tablegroup until commit */
	table_close(rel, NoLock);

	return tablegroupoid;
}

/*
 * get_tablegroup_oid - given a tablegroup name, look up the OID
 *
 * If missing_ok is false, throw an error if tablegroup name not found.
 * If true, just return InvalidOid.
 */
Oid
get_tablegroup_oid(const char *tablegroupname, bool missing_ok)
{
	Oid			result;
	Relation	rel;
	TableScanDesc scandesc;
	HeapTuple	tuple;
	ScanKeyData entry[1];

	if (!YbTablegroupCatalogExists)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("tablegroup system catalog does not exist")));
	}

	/*
	 * Search pg_yb_tablegroup.  We use a heapscan here even though there is an
	 * index on name, on the theory that pg_yb_tablegroup will usually have just
	 * a few entries and so an indexed lookup is a waste of effort.
	 */
	rel = table_open(YbTablegroupRelationId, AccessShareLock);

	ScanKeyInit(&entry[0],
				Anum_pg_yb_tablegroup_grpname,
				BTEqualStrategyNumber, F_NAMEEQ,
				CStringGetDatum(tablegroupname));
	scandesc = table_beginscan_catalog(rel, 1, entry);
	tuple = heap_getnext(scandesc, ForwardScanDirection);

	/* We assume that there can be at most one matching tuple */
	if (HeapTupleIsValid(tuple))
		result = ((Form_pg_yb_tablegroup) GETSTRUCT(tuple))->oid;
	else
		result = InvalidOid;

	heap_endscan(scandesc);
	table_close(rel, AccessShareLock);

	if (!OidIsValid(result) && !missing_ok)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("tablegroup \"%s\" does not exist",
						tablegroupname)));

	return result;
}

/*
 * get_tablegroup_name - given a tablegroup OID, look up the name
 *
 * Returns a palloc'd string, or NULL if no such tablegroup.
 */
char *
get_tablegroup_name(Oid grp_oid)
{
	char	   *result;
	HeapTuple	tuple;

	if (!YbTablegroupCatalogExists)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("tablegroup system catalog does not exist")));
	}

	/*
	 * Search pg_yb_tablegroup using a cache lookup.
	 */
	tuple = SearchSysCache1(YBTABLEGROUPOID, ObjectIdGetDatum(grp_oid));

	/* We assume that there can be at most one matching tuple */
	if (HeapTupleIsValid(tuple))
	{
		result = pstrdup(NameStr(((Form_pg_yb_tablegroup) GETSTRUCT(tuple))->grpname));
		ReleaseSysCache(tuple);
	}
	else
		result = NULL;

	return result;
}

/*
 * Whether this is the default tablegroup. It is kept when empty, so that the
 * database keeps its colocation tablet. It can be in a tablespace, if it was
 * created while colocated tables with tablespaces were off.
 */
static bool
is_kept_default_tablegroup(Oid grp_oid)
{
	char	   *grp_name = get_tablegroup_name(grp_oid);

	return grp_name != NULL &&
		strcmp(grp_name, DEFAULT_TABLEGROUP_NAME) == 0;
}

/*
 * Find the implicit tablegroup for the given tablespace (InvalidOid means the
 * default tablegroup) and lock it, so that dropping its last relation cannot
 * drop it under us. If there is none, return InvalidOid with a lock held that
 * lets only one session create it.
 */
Oid
YbLockImplicitTablegroup(Oid tablespaceoid)
{
	bool		creation_locked = false;

	for (;;)
	{
		Oid			grp_oid;

		if (OidIsValid(tablespaceoid))
			shdepFindImplicitTablegroup(tablespaceoid, &grp_oid);
		else
			grp_oid = get_tablegroup_oid(DEFAULT_TABLEGROUP_NAME, true);

		/* Without object locks there is nothing to wait for. */
		if (!YBCUsingObjectLocksGloballyForCurrentTxn())
			return grp_oid;

		if (OidIsValid(grp_oid))
		{
			LOCKTAG		tag;

			/*
			 * Found while we hold its lock, possibly since an earlier step of
			 * this transaction, so it cannot be dropped under us.
			 */
			SET_LOCKTAG_OBJECT(tag, MyDatabaseId, YbTablegroupRelationId,
							   grp_oid, 0);
			if (LockHeldByMe(&tag, AccessShareLock, false))
				return grp_oid;
			LockDatabaseObject(YbTablegroupRelationId, grp_oid, 0,
							   AccessShareLock);
		}
		else
		{
			if (creation_locked)
				return InvalidOid;

			/*
			 * There is no tablegroup to lock yet, so lock the tablespace as
			 * seen from this database.
			 */
			LockDatabaseObject(TableSpaceRelationId,
							   OidIsValid(tablespaceoid) ?
							   tablespaceoid : MyDatabaseTableSpace,
							   0, AccessExclusiveLock);
			creation_locked = true;
		}

		/*
		 * Look again with a new snapshot, in case whoever we waited for
		 * dropped or created the tablegroup.
		 */
		YbInvalidateCatalogSnapshot();
	}
}

/*
 * Return whether an implicit tablegroup should be dropped along with a
 * relation that is being dropped from it.
 */
bool
YbLockImplicitTablegroupForDrop(Oid grp_oid)
{
	ObjectAddress address;

	if (is_kept_default_tablegroup(grp_oid))
		return false;

	if (!YBCUsingObjectLocksGloballyForCurrentTxn())
		return !tablegroupHasDependents(grp_oid);

	/* Wait for concurrent drops in this tablegroup. */
	LockDatabaseObject(YbTablegroupRelationId, grp_oid, 0,
					   ShareUpdateExclusiveLock);
	YbInvalidateCatalogSnapshot();
	if (tablegroupHasDependents(grp_oid))
		return false;

	/* It looks empty, so wait for concurrent creates too. */
	ObjectAddressSet(address, YbTablegroupRelationId, grp_oid);
	AcquireDeletionLock(&address, 0);
	YbInvalidateCatalogSnapshot();
	return !tablegroupHasDependents(grp_oid);
}

/*
 * Whether the current user owns a relation that is stored in the tablegroup.
 */
static bool
owns_relation_in_tablegroup(Oid grp_oid)
{
	Relation	depRel;
	ScanKeyData key[2];
	SysScanDesc scan;
	HeapTuple	tup;
	bool		result = false;

	depRel = table_open(DependRelationId, AccessShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_depend_refclassid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(YbTablegroupRelationId));
	ScanKeyInit(&key[1],
				Anum_pg_depend_refobjid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(grp_oid));
	scan = systable_beginscan(depRel, DependReferenceIndexId, true,
							  NULL, 2, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_depend depform = (Form_pg_depend) GETSTRUCT(tup);

		if (depform->classid == RelationRelationId &&
			SearchSysCacheExists1(RELOID, ObjectIdGetDatum(depform->objid)) &&
			object_ownercheck(RelationRelationId, depform->objid, GetUserId()))
		{
			result = true;
			break;
		}
	}
	systable_endscan(scan);
	table_close(depRel, AccessShareLock);

	return result;
}

/*
 * Lock an implicit tablegroup that is being moved to another tablespace
 * against creates and drops in it, and lock that tablespace against the
 * creation of a tablegroup for it. Return whether a lock was taken, in which
 * case what the caller looked up before may be stale.
 */
bool
YbLockImplicitTablegroupForMove(Oid grp_oid, Oid new_tablespaceoid)
{
	LOCKTAG		grp_tag;
	LOCKTAG		tablespace_tag;

	Assert(OidIsValid(grp_oid) && OidIsValid(new_tablespaceoid));

	if (!YBCUsingObjectLocksGloballyForCurrentTxn())
		return false;

	SET_LOCKTAG_OBJECT(grp_tag, MyDatabaseId, YbTablegroupRelationId,
					   grp_oid, 0);
	SET_LOCKTAG_OBJECT(tablespace_tag, MyDatabaseId, TableSpaceRelationId,
					   new_tablespaceoid, 0);
	if (LockHeldByMe(&grp_tag, AccessExclusiveLock, false) &&
		LockHeldByMe(&tablespace_tag, AccessExclusiveLock, false))
		return false;

	/* Otherwise any user could block creates and drops in the tablegroup. */
	if (!owns_relation_in_tablegroup(grp_oid))
		return false;

	LockDatabaseObject(YbTablegroupRelationId, grp_oid, 0,
					   AccessExclusiveLock);
	LockDatabaseObject(TableSpaceRelationId, new_tablespaceoid, 0,
					   AccessExclusiveLock);
	YbInvalidateCatalogSnapshot();
	return true;
}

/*
 * RemoveTablegroupById - remove a tablegroup by its OID.
 * If a tablegroup does not exist with the provided oid, then an error is raised.
 *
 * grp_oid - the oid of the tablegroup.
 */
void
RemoveTablegroupById(Oid grp_oid, bool remove_implicit)
{
	Relation	pg_tblgrp_rel;
	TableScanDesc scandesc;
	ScanKeyData skey[1];
	HeapTuple	tuple;

	if (!YbTablegroupCatalogExists)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("tablegroup system catalog does not exist")));
	}

	/*
	 * Checking if it is an implicit tablegroup before checking if the
	 * tablegroup exists to give proper error message if DROP TABLEGROUP ...
	 * CASCADE is executed. This is because during DROP CASCADE, the implicit
	 * tablegroup may be implicitly deleted when dependent tables are dropped
	 * (if yb_enable_colocated_tables_with_tablespaces is enabled) and we
	 * would get a "tablegroup with oid does not exist" error message.
	 */
	if (MyDatabaseColocated && !remove_implicit)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot drop an implicit tablegroup "
						"in a colocated database.")));
	}

	pg_tblgrp_rel = table_open(YbTablegroupRelationId, RowExclusiveLock);

	/*
	 * Find the tablegroup to delete.
	 */
	ScanKeyInit(&skey[0],
				Anum_pg_yb_tablegroup_oid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(grp_oid));
	scandesc = table_beginscan_catalog(pg_tblgrp_rel, 1, skey);
	tuple = heap_getnext(scandesc, ForwardScanDirection);

	/* If the tablegroup exists, then remove it, otherwise raise an error. */
	if (!HeapTupleIsValid(tuple))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("tablegroup with oid %u does not exist",
						grp_oid)));

	/* DROP hook for the tablegroup being removed */
	InvokeObjectDropHook(YbTablegroupRelationId, grp_oid, 0);

	/*
	 * Remove the pg_yb_tablegroup tuple
	 */
	CatalogTupleDelete(pg_tblgrp_rel, tuple);

	heap_endscan(scandesc);

	if (IsYugaByteEnabled())
	{
		YBCDropTablegroup(grp_oid);
	}

	/* We keep the lock on pg_yb_tablegroup until commit */
	table_close(pg_tblgrp_rel, NoLock);
}

char *
get_implicit_tablegroup_name(Oid oidSuffix)
{
	char	   *tablegroup_name_from_tablespace;

	tablegroup_name_from_tablespace =
		(char *) palloc((10 /* strlen("colocation") */ +
						 10 /* Max digits in OID */ +
						 1 /* Under Scores */ +
						 1 /* Null Terminator */ ) * sizeof(char));

	sprintf(tablegroup_name_from_tablespace, "colocation_%u", oidSuffix);
	return tablegroup_name_from_tablespace;
}

char *
get_restore_tablegroup_name(Oid oidSuffix)
{
	char	   *restore_tablegroup_name;

	restore_tablegroup_name =
		(char *) palloc((19 /* strlen("colocation_restore_") */ +
						 10 /* Max digits in OID */ +
						 1 /* Null Terminator */ ) * sizeof(char));

	sprintf(restore_tablegroup_name, "colocation_restore_%u", oidSuffix);
	return restore_tablegroup_name;
}

/*
 * Map binary_upgrade_next_tablegroup_oid to a name/OID for CREATE TABLE
 * or CREATE INDEX.  Runs for upgrade (IsBinaryUpgrade) and backup restore
 * (yb_binary_restore).
 *
 * Consumes binary_upgrade_next_tablegroup_default.  Clears
 * binary_upgrade_next_tablegroup_oid only when the group is found by OID;
 * name-lookup hits leave it set for the callers to reset.
 * Returns the existing OID, or InvalidOid if the caller must create
 * it under *tablegroup_name.
 */
Oid
YbResolveNextTablegroup(char **tablegroup_name)
{
	Oid			preserved_tablegroup_oid = binary_upgrade_next_tablegroup_oid;
	bool		is_default = binary_upgrade_next_tablegroup_default;
	char	   *preserved_tablegroup_name = NULL;

	Assert(OidIsValid(preserved_tablegroup_oid));
	Assert(tablegroup_name != NULL);
	binary_upgrade_next_tablegroup_default = false;

	/*
	 * The group may already exist from an earlier restore step under
	 * colocation_<tablespace_oid>.  Look up by OID before the restore name.
	 */
	preserved_tablegroup_name = get_tablegroup_name(preserved_tablegroup_oid);
	if (preserved_tablegroup_name != NULL)
	{
		*tablegroup_name = preserved_tablegroup_name;
		binary_upgrade_next_tablegroup_oid = InvalidOid;
		return preserved_tablegroup_oid;
	}

	*tablegroup_name = (is_default ?
						DEFAULT_TABLEGROUP_NAME :
						get_restore_tablegroup_name(preserved_tablegroup_oid));
	return get_tablegroup_oid(*tablegroup_name, true /* missing_ok */ );
}

/*
 * Rename tablegroup
 */
ObjectAddress
RenameTablegroup(const char *oldname, const char *newname)
{
	Oid			tablegroupoid;
	HeapTuple	newtup;
	Relation	rel;
	ObjectAddress address;
	HeapTuple	tuple;
	TableScanDesc scandesc;
	ScanKeyData entry[1];

	if (!YbTablegroupCatalogExists)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("tablegroup system catalog does not exist")));
	}

	/* An implicit tablegroup is found by its name. */
	if (MyDatabaseColocated)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot rename an implicit tablegroup "
						"in a colocated database")));

	/*
	 * Look up the target tablegroup's OID, and get exclusive lock on it. We
	 * need this for the same reasons as DROP TABLEGROUP.
	 */
	rel = table_open(YbTablegroupRelationId, RowExclusiveLock);
	ScanKeyInit(&entry[0],
				Anum_pg_yb_tablegroup_grpname,
				BTEqualStrategyNumber, F_NAMEEQ,
				CStringGetDatum(oldname));
	scandesc = table_beginscan_catalog(rel, 1, entry);
	tuple = heap_getnext(scandesc, ForwardScanDirection);
	heap_endscan(scandesc);

	if (!HeapTupleIsValid(tuple))
	{
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("tablegroup \"%s\" does not exist",
						oldname)));
	}

	tablegroupoid = ((Form_pg_yb_tablegroup) GETSTRUCT(tuple))->oid;

	/* must be owner or superuser */
	if (!superuser() && !pg_tablegroup_ownercheck(tablegroupoid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_YBTABLEGROUP, oldname);

	/*
	 * Make sure the new name doesn't exist.
	 */
	if (OidIsValid(get_tablegroup_oid(newname, true)))
		ereport(ERROR,
				(errcode(ERRCODE_DUPLICATE_OBJECT),
				 errmsg("tablegroup \"%s\" already exists", newname)));

	/* rename */
	newtup = SearchSysCacheCopy1(YBTABLEGROUPOID, ObjectIdGetDatum(tablegroupoid));
	if (!HeapTupleIsValid(newtup))
		elog(ERROR, "cache lookup failed for tablegroup %u", tablegroupoid);

	namestrcpy(&(((Form_pg_yb_tablegroup) GETSTRUCT(newtup))->grpname), newname);
	CatalogTupleUpdate(rel, &newtup->t_self, newtup);

	InvokeObjectPostAlterHook(YbTablegroupRelationId, tablegroupoid, 0);

	ObjectAddressSet(address, YbTablegroupRelationId, tablegroupoid);

	heap_freetuple(newtup);

	/*
	 * Close pg_yb_tablegroup, but keep lock till commit.
	 */
	table_close(rel, NoLock);

	return address;
}

/*
 * ALTER TABLEGROUP name OWNER TO newowner
 */
ObjectAddress
AlterTablegroupOwner(const char *grpname, Oid newOwnerId)
{
	Oid			tablegroupoid;
	HeapTuple	tuple;
	Relation	rel;
	ScanKeyData entry[1];
	TableScanDesc scandesc;
	Form_pg_yb_tablegroup datForm;
	ObjectAddress address;

	if (!YbTablegroupCatalogExists)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("tablegroup system catalog does not exist")));
	}

	rel = table_open(YbTablegroupRelationId, RowExclusiveLock);
	ScanKeyInit(&entry[0],
				Anum_pg_yb_tablegroup_grpname,
				BTEqualStrategyNumber, F_NAMEEQ,
				CStringGetDatum(grpname));
	scandesc = table_beginscan_catalog(rel, 1, entry);
	tuple = heap_getnext(scandesc, ForwardScanDirection);
	if (!HeapTupleIsValid(tuple))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("tablegroup \"%s\" does not exist", grpname)));

	tablegroupoid = ((Form_pg_yb_tablegroup) GETSTRUCT(tuple))->oid;
	datForm = (Form_pg_yb_tablegroup) GETSTRUCT(tuple);

	/*
	 * If the new owner is the same as the existing owner, consider the
	 * command to have succeeded.  This is to be consistent with other
	 * objects.
	 */
	if (datForm->grpowner != newOwnerId)
	{
		Datum		repl_val[Natts_pg_yb_tablegroup];
		bool		repl_null[Natts_pg_yb_tablegroup];
		bool		repl_repl[Natts_pg_yb_tablegroup];
		Acl		   *newAcl;
		Datum		aclDatum;
		bool		isNull;
		HeapTuple	newtuple;

		/* Otherwise, must be owner of the existing object or a superuser */
		if (!superuser() && !pg_tablegroup_ownercheck(tablegroupoid, GetUserId()))
			aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_YBTABLEGROUP, grpname);

		/* Must be able to become new owner */
		check_can_set_role(GetUserId(), newOwnerId);

		memset(repl_null, false, sizeof(repl_null));
		memset(repl_repl, false, sizeof(repl_repl));

		repl_repl[Anum_pg_yb_tablegroup_grpowner - 1] = true;
		repl_val[Anum_pg_yb_tablegroup_grpowner - 1] = ObjectIdGetDatum(newOwnerId);

		/*
		 * Determine the modified ACL for the new owner.  This is only
		 * necessary when the ACL is non-null.
		 */
		aclDatum = heap_getattr(tuple,
								Anum_pg_yb_tablegroup_grpacl,
								RelationGetDescr(rel),
								&isNull);
		if (!isNull)
		{
			newAcl = aclnewowner(DatumGetAclP(aclDatum),
								 datForm->grpowner, newOwnerId);
			repl_repl[Anum_pg_yb_tablegroup_grpacl - 1] = true;
			repl_val[Anum_pg_yb_tablegroup_grpacl - 1] = PointerGetDatum(newAcl);
		}

		newtuple = heap_modify_tuple(tuple, RelationGetDescr(rel), repl_val, repl_null, repl_repl);
		CatalogTupleUpdate(rel, &newtuple->t_self, newtuple);

		changeDependencyOnOwner(YbTablegroupRelationId, tablegroupoid, newOwnerId);

		heap_freetuple(newtuple);

	}

	InvokeObjectPostAlterHook(YbTablegroupRelationId, tablegroupoid, 0);

	ObjectAddressSet(address, YbTablegroupRelationId, tablegroupoid);

	heap_endscan(scandesc);

	/* Close pg_yb_tablegroup, but keep lock till commit */
	table_close(rel, NoLock);

	return address;
}

/*
 * ybAlterTablespaceForTablegroup - Update tablespace entry
 *									for the given tablegroup.
 *
 * If a tablegroup does not exist with the provided oid, then an error is
 * raised.
 */
void
ybAlterTablespaceForTablegroup(const char *grpname, Oid newTablespace, const char *newname)
{
	Oid			tablegroupoid;
	HeapTuple	tuple;
	Relation	rel;
	ScanKeyData entry[1];
	TableScanDesc scandesc;
	Form_pg_yb_tablegroup datForm;

	if (!YbTablegroupCatalogExists)
	{
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("tablegroup system catalog does not exist")));
	}

	rel = table_open(YbTablegroupRelationId, RowExclusiveLock);
	ScanKeyInit(&entry[0],
				Anum_pg_yb_tablegroup_grpname,
				BTEqualStrategyNumber, F_NAMEEQ,
				CStringGetDatum(grpname));
	scandesc = table_beginscan_catalog(rel, 1, entry);
	tuple = heap_getnext(scandesc, ForwardScanDirection);
	if (!HeapTupleIsValid(tuple))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("tablegroup \"%s\" does not exist", grpname)));

	datForm = (Form_pg_yb_tablegroup) GETSTRUCT(tuple);
	tablegroupoid = datForm->oid;

	if (datForm->grptablespace != newTablespace)
	{
		Datum		repl_val[Natts_pg_yb_tablegroup];
		bool		repl_null[Natts_pg_yb_tablegroup];
		bool		repl_repl[Natts_pg_yb_tablegroup];
		HeapTuple	newtuple;

		memset(repl_null, false, sizeof(repl_null));
		memset(repl_repl, false, sizeof(repl_repl));

		repl_repl[Anum_pg_yb_tablegroup_grptablespace - 1] = true;
		repl_val[Anum_pg_yb_tablegroup_grptablespace - 1] = newTablespace;

		repl_repl[Anum_pg_yb_tablegroup_grpname - 1] = true;
		repl_val[Anum_pg_yb_tablegroup_grpname - 1] =
			DirectFunctionCall1(namein, CStringGetDatum(newname));

		newtuple = heap_modify_tuple(tuple, RelationGetDescr(rel), repl_val, repl_null, repl_repl);
		CatalogTupleUpdate(rel, &newtuple->t_self, newtuple);

		heap_freetuple(newtuple);
	}

	InvokeObjectPostAlterHook(YbTablegroupRelationId, tablegroupoid, 0);

	heap_endscan(scandesc);

	table_close(rel, RowExclusiveLock);
}
