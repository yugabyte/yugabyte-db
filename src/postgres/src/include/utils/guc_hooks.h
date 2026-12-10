/*-------------------------------------------------------------------------
 *
 * guc_hooks.h
 *		Declarations of per-variable callback functions used by GUC.
 *
 * These functions are scattered throughout the system, but we
 * declare them all here to avoid having to propagate guc.h into
 * a lot of unrelated header files.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 *	  src/include/utils/guc_hooks.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef GUC_HOOKS_H
#define GUC_HOOKS_H 1

#include "utils/guc.h"

/*
 * See guc.h for the typedefs that these hook functions should match
 * (GucBoolCheckHook and so on).
 *
 * Please keep the declarations in order by GUC variable name.
 */

extern bool check_application_name(char **newval, void **extra,
								   GucSource source);
extern void assign_application_name(const char *newval, void *extra);
extern const char *show_archive_command(void);
extern bool check_autovacuum_work_mem(int *newval, void **extra,
									  GucSource source);
extern bool check_vacuum_buffer_usage_limit(int *newval, void **extra,
											GucSource source);
extern bool check_backtrace_functions(char **newval, void **extra,
									  GucSource source);
extern void assign_backtrace_functions(const char *newval, void *extra);
extern bool check_bonjour(bool *newval, void **extra, GucSource source);
extern bool check_canonical_path(char **newval, void **extra, GucSource source);
extern void assign_checkpoint_completion_target(double newval, void *extra);
extern bool check_client_connection_check_interval(int *newval, void **extra,
												   GucSource source);
extern bool check_client_encoding(char **newval, void **extra, GucSource source);
extern void assign_client_encoding(const char *newval, void *extra);
extern bool check_cluster_name(char **newval, void **extra, GucSource source);
extern bool check_commit_ts_buffers(int *newval, void **extra,
									GucSource source);
extern const char *show_data_directory_mode(void);
extern bool check_datestyle(char **newval, void **extra, GucSource source);
extern void assign_datestyle(const char *newval, void *extra);
extern bool check_debug_io_direct(char **newval, void **extra, GucSource source);
extern void assign_debug_io_direct(const char *newval, void *extra);
extern bool check_log_connections(char **newval, void **extra, GucSource source);
extern void assign_log_connections(const char *newval, void *extra);
extern bool check_default_table_access_method(char **newval, void **extra,
											  GucSource source);
extern bool check_default_tablespace(char **newval, void **extra,
									 GucSource source);
extern bool check_default_text_search_config(char **newval, void **extra, GucSource source);
extern void assign_default_text_search_config(const char *newval, void *extra);
extern bool check_default_with_oids(bool *newval, void **extra,
									GucSource source);
extern const char *show_effective_wal_level(void);
extern bool check_huge_page_size(int *newval, void **extra, GucSource source);
extern void assign_io_method(int newval, void *extra);
extern bool check_io_max_concurrency(int *newval, void **extra, GucSource source);
extern const char *show_in_hot_standby(void);
extern bool check_locale_messages(char **newval, void **extra, GucSource source);
extern void assign_locale_messages(const char *newval, void *extra);
extern bool check_locale_monetary(char **newval, void **extra, GucSource source);
extern void assign_locale_monetary(const char *newval, void *extra);
extern bool check_locale_numeric(char **newval, void **extra, GucSource source);
extern void assign_locale_numeric(const char *newval, void *extra);
extern bool check_locale_time(char **newval, void **extra, GucSource source);
extern void assign_locale_time(const char *newval, void *extra);
extern bool check_log_destination(char **newval, void **extra,
								  GucSource source);
extern void assign_log_destination(const char *newval, void *extra);
extern const char *show_log_file_mode(void);
extern bool check_log_stats(bool *newval, void **extra, GucSource source);
extern bool check_log_timezone(char **newval, void **extra, GucSource source);
extern void assign_log_timezone(const char *newval, void *extra);
extern const char *show_log_timezone(void);
extern void assign_maintenance_io_concurrency(int newval, void *extra);
extern void assign_io_max_combine_limit(int newval, void *extra);
extern void assign_io_combine_limit(int newval, void *extra);
extern void assign_max_wal_size(int newval, void *extra);
extern bool check_max_stack_depth(int *newval, void **extra, GucSource source);
extern void assign_max_stack_depth(int newval, void *extra);
extern bool check_multixact_member_buffers(int *newval, void **extra,
										   GucSource source);
extern bool check_multixact_offset_buffers(int *newval, void **extra,
										   GucSource source);
extern bool check_notify_buffers(int *newval, void **extra, GucSource source);
extern bool check_output_plugin_libraries(char **newval, void **extra,
										  GucSource source);
extern bool check_primary_slot_name(char **newval, void **extra,
									GucSource source);
extern bool check_random_seed(double *newval, void **extra, GucSource source);
extern void assign_random_seed(double newval, void *extra);
extern const char *show_random_seed(void);
extern bool check_recovery_prefetch(int *new_value, void **extra,
									GucSource source);
extern void assign_recovery_prefetch(int new_value, void *extra);
extern bool check_recovery_target(char **newval, void **extra,
								  GucSource source);
extern void assign_recovery_target(const char *newval, void *extra);
extern bool check_recovery_target_lsn(char **newval, void **extra,
									  GucSource source);
extern void assign_recovery_target_lsn(const char *newval, void *extra);
extern bool check_recovery_target_name(char **newval, void **extra,
									   GucSource source);
extern void assign_recovery_target_name(const char *newval, void *extra);
extern bool check_recovery_target_time(char **newval, void **extra,
									   GucSource source);
extern void assign_recovery_target_time(const char *newval, void *extra);
extern bool check_recovery_target_timeline(char **newval, void **extra,
										   GucSource source);
extern void assign_recovery_target_timeline(const char *newval, void *extra);
extern bool check_recovery_target_xid(char **newval, void **extra,
									  GucSource source);
extern void assign_recovery_target_xid(const char *newval, void *extra);
extern bool check_role(char **newval, void **extra, GucSource source);
extern void assign_role(const char *newval, void *extra);
extern const char *show_role(void);
extern bool check_restrict_nonsystem_relation_kind(char **newval, void **extra,
												   GucSource source);
extern void assign_restrict_nonsystem_relation_kind(const char *newval, void *extra);
extern bool check_search_path(char **newval, void **extra, GucSource source);
extern void assign_search_path(const char *newval, void *extra);
extern bool check_serial_buffers(int *newval, void **extra, GucSource source);
extern bool check_session_authorization(char **newval, void **extra, GucSource source);
extern void assign_session_authorization(const char *newval, void *extra);
extern void assign_session_replication_role(int newval, void *extra);
extern void assign_stats_fetch_consistency(int newval, void *extra);
extern bool check_ssl(bool *newval, void **extra, GucSource source);
extern bool check_ssl_sni(bool *newval, void **extra, GucSource source);
extern bool check_stage_log_stats(bool *newval, void **extra, GucSource source);
extern bool check_standard_conforming_strings(bool *newval, void **extra,
											  GucSource source);
extern bool check_subtrans_buffers(int *newval, void **extra,
								   GucSource source);
extern bool check_synchronous_standby_names(char **newval, void **extra,
											GucSource source);
extern void assign_synchronous_standby_names(const char *newval, void *extra);
extern void assign_synchronous_commit(int newval, void *extra);
extern void assign_syslog_facility(int newval, void *extra);
extern void assign_syslog_ident(const char *newval, void *extra);
extern void assign_tcp_keepalives_count(int newval, void *extra);
extern const char *show_tcp_keepalives_count(void);
extern void assign_tcp_keepalives_idle(int newval, void *extra);
extern const char *show_tcp_keepalives_idle(void);
extern void assign_tcp_keepalives_interval(int newval, void *extra);
extern const char *show_tcp_keepalives_interval(void);
extern void assign_tcp_user_timeout(int newval, void *extra);
extern const char *show_tcp_user_timeout(void);
extern bool check_temp_buffers(int *newval, void **extra, GucSource source);
extern bool check_temp_tablespaces(char **newval, void **extra,
								   GucSource source);
extern void assign_temp_tablespaces(const char *newval, void *extra);
extern bool check_timezone(char **newval, void **extra, GucSource source);
extern void assign_timezone(const char *newval, void *extra);
extern const char *show_timezone(void);
extern bool check_timezone_abbreviations(char **newval, void **extra,
										 GucSource source);
extern void assign_timezone_abbreviations(const char *newval, void *extra);
extern void assign_timing_clock_source(int newval, void *extra);
extern bool check_timing_clock_source(int *newval, void **extra, GucSource source);
extern const char *show_timing_clock_source(void);
extern bool check_transaction_buffers(int *newval, void **extra, GucSource source);
extern bool check_transaction_deferrable(bool *newval, void **extra, GucSource source);
extern bool check_transaction_isolation(int *newval, void **extra, GucSource source);
extern bool check_transaction_read_only(bool *newval, void **extra, GucSource source);
extern void assign_transaction_timeout(int newval, void *extra);
extern const char *show_unix_socket_permissions(void);
extern bool check_wal_buffers(int *newval, void **extra, GucSource source);
extern bool check_wal_consistency_checking(char **newval, void **extra,
										   GucSource source);
extern void assign_wal_consistency_checking(const char *newval, void *extra);
extern bool check_wal_segment_size(int *newval, void **extra, GucSource source);
extern void assign_wal_sync_method(int new_wal_sync_method, void *extra);
extern bool check_synchronized_standby_slots(char **newval, void **extra,
											 GucSource source);
extern void assign_synchronized_standby_slots(const char *newval, void *extra);
extern bool check_log_min_messages(char **newval, void **extra, GucSource source);
extern void assign_log_min_messages(const char *newval, void *extra);

/* YB */
extern const char *yb_show_maxconnections(void);

extern void assign_tcmalloc_sample_period(int newval, void *extra);
extern void assign_yb_dist_tracecontext(const char *newval, void *extra);
extern void assign_yb_otel_log_throttle_interval_secs(int newval, void *extra);
extern bool check_yb_conn_mgr_client_addr(char **newval, void **extra,
										  GucSource source);
extern void assign_yb_conn_mgr_client_addr(const char *newval, void *extra);
extern bool check_yb_conn_mgr_client_hostname(char **newval, void **extra,
											  GucSource source);
extern void assign_yb_conn_mgr_client_hostname(const char *newval, void *extra);
extern bool check_yb_conn_mgr_client_port(int *newval, void **extra,
										  GucSource source);
extern void assign_yb_conn_mgr_client_port(int newval, void *extra);
extern bool check_yb_conn_mgr_client_ssl_bits(int *newval, void **extra,
											  GucSource source);
extern void assign_yb_conn_mgr_client_ssl_bits(int newval, void *extra);
extern bool check_yb_conn_mgr_client_ssl_string(char **newval, void **extra,
												GucSource source);
extern void assign_yb_conn_mgr_client_ssl_version(const char *newval,
												  void *extra);
extern void assign_yb_conn_mgr_client_ssl_cipher(const char *newval,
												 void *extra);
extern void assign_yb_conn_mgr_client_ssl_client_serial(const char *newval,
														void *extra);
extern bool check_yb_conn_mgr_client_ssl_dn(char **newval, void **extra,
											GucSource source);
extern void assign_yb_conn_mgr_client_ssl_client_dn(const char *newval,
													void *extra);
extern void assign_yb_conn_mgr_client_ssl_issuer_dn(const char *newval,
													void *extra);

extern void assign_yb_enable_pg_stat_statements_rpc_stats(bool newval,
														  void *extra);
extern void assign_yb_pg_batch_detection_mechanism(int new_value, void *extra);
extern bool check_yb_silence_advisory_locks_not_supported_error(bool *newval,
																void **extra,
																GucSource source);
extern bool check_default_replica_identity(char **newval, void **extra,
										   GucSource source);
extern bool check_transaction_priority_lower_bound(double *newval,
												   void **extra, GucSource source);
extern bool check_transaction_priority_upper_bound(double *newval,
												   void **extra, GucSource source);
extern bool check_yb_disable_pg_snapshot_mgmt_in_repeatable_read(bool *newval,
																 void **extra, GucSource source);
extern bool check_yb_dist_tracecontext(char **newval, void **extra,
									   GucSource source);
extern bool check_yb_enable_advisory_locks(bool *newval, void **extra,
										   GucSource source);
extern bool check_yb_explicit_row_locking_batch_size(int *newval,
													 void **extra, GucSource source);
extern const char *show_tcmalloc_sample_period(void);
extern bool check_yb_enable_new_relation_fastpath_write(bool *newval,
														 void **extra,
														 GucSource source);
extern bool check_yb_enable_new_relation_fastpath_write_in_txn_blocks(bool *newval,
																	   void **extra,
																	   GucSource source);
extern bool yb_check_extra_commands_to_retry(char **newval, void **extra,
											 GucSource source);
extern void yb_assign_extra_commands_to_retry(const char *newval, void *extra);
extern bool check_yb_io_method(int *newval, void **extra, GucSource source);
extern bool yb_check_extra_commands_to_retry_in_proc(char **newval,
													 void **extra,
													 GucSource source);
extern void yb_assign_extra_commands_to_retry_in_proc(const char *newval,
													   void *extra);
extern void yb_assign_conn_mgr_replication_origin_permanent_sticky(bool newval,
																   void *extra);
extern void yb_assign_conn_mgr_prepare_permanent_sticky(bool newval,
														void *extra);
extern void yb_assign_conn_mgr_listen_permanent_sticky(bool newval,
													   void *extra);
extern void yb_assign_conn_mgr_cursor_permanent_sticky(bool newval,
													   void *extra);
extern void yb_assign_conn_mgr_advisory_lock_permanent_sticky(bool newval,
															  void *extra);
extern bool yb_check_neg_catcache_ids(char **newval, void **extra,
									  GucSource source);
extern bool yb_check_no_txn(int *newval, void **extra, GucSource source);
extern bool yb_check_toast_catcache_threshold(int *newval, void **extra,
											  GucSource source);
extern bool yb_check_password_validity_source(int *newval, void **extra,
											  GucSource source);
extern bool check_yb_password_reuse(int *newval, void **extra,
									GucSource source);
extern bool check_yb_allow_prehashed_passwords(bool *newval, void **extra,
											   GucSource source);
extern bool yb_disable_auto_analyze_check_hook(bool *newval, void **extra,
											   GucSource source);
extern void yb_set_neg_catcache_ids(const char *newval, void *extra);
extern void assign_yb_enable_cbo(int new_value, void *extra);
extern void yb_set_cbo_dependent_defaults(int new_value);
extern PGDLLIMPORT bool yb_initializing_guc_options;
extern void assign_yb_enable_optimizer_statistics(bool new_value, void *extra);
extern void assign_yb_enable_base_scans_cost_model(bool new_value, void *extra);
extern void assign_ysql_upgrade_mode(bool newval, void *extra);
extern bool check_backoff_multiplier(double *multiplier, void **extra,
									 GucSource source);
extern bool check_max_backoff(int *max_backoff_msecs, void **extra,
							  GucSource source);
extern bool check_min_backoff(int *min_backoff_msecs, void **extra,
							  GucSource source);
extern void yb_assign_XactIsoLevel(int newval, void *extra);
extern bool check_yb_default_xact_isolation(int *newval, void **extra, GucSource source);
extern void assign_transaction_read_only(bool newval, void *extra);
extern void assign_transaction_deferrable(bool newval, void *extra);
extern bool check_follower_reads(bool *newval, void **extra, GucSource source);
extern void assign_follower_reads(bool newval, void *extra);
extern bool check_follower_read_staleness_ms(int32_t *newval, void **extra, GucSource source);
extern void assign_follower_read_staleness_ms(int32_t newval, void *extra);
extern const char *yb_fetch_effective_transaction_isolation_level(void);

/*
 * YB_TODO(#32343): defined in pggate (pg_txn_manager.cc) behind extern "C";
 * should be PG-side assign_* wrappers reaching pggate via the normal interface.
 */
extern void YBCAssignTransactionPriorityLowerBound(double newval, void *extra);
extern void YBCAssignTransactionPriorityUpperBound(double newval, void *extra);

#endif							/* GUC_HOOKS_H */
