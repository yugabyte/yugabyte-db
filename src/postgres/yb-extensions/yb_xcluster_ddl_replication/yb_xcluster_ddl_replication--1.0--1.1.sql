/* yb_xcluster_ddl_replication--1.0--1.1.sql */

-- Complain if script is sourced in psql, rather than via ALTER EXTENSION.
\echo Use "ALTER EXTENSION yb_xcluster_ddl_replication UPDATE" to load this file. \quit

/*
 * Fire the event triggers even when session_replication_role is replica.
 * Otherwise a session with that setting (a superuser or yb_db_admin) runs
 * DDLs that are not captured on the source and not blocked on the target.
 */
ALTER EVENT TRIGGER yb_xcluster_ddl_replication_handle_ddl_start_trigger ENABLE ALWAYS;
ALTER EVENT TRIGGER yb_xcluster_ddl_replication_handle_truncate_start_trigger ENABLE ALWAYS;
ALTER EVENT TRIGGER yb_xcluster_ddl_replication_handle_ddl_end_trigger ENABLE ALWAYS;
ALTER EVENT TRIGGER yb_xcluster_ddl_replication_handle_truncate_end_trigger ENABLE ALWAYS;
ALTER EVENT TRIGGER yb_xcluster_ddl_replication_handle_sql_drop_trigger ENABLE ALWAYS;
ALTER EVENT TRIGGER yb_xcluster_ddl_replication_handle_table_rewrite_trigger ENABLE ALWAYS;
