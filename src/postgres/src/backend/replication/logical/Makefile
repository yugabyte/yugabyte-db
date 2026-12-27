#-------------------------------------------------------------------------
#
# Makefile--
#    Makefile for src/backend/replication/logical
#
# IDENTIFICATION
#    src/backend/replication/logical/Makefile
#
#-------------------------------------------------------------------------

subdir = src/backend/replication/logical
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global

override CPPFLAGS := -I$(srcdir) $(CPPFLAGS)

OBJS = \
	yb_apply_ddl.o \
	yb_apply_prefetch.o \
	yb_origin_progress.o \
	yb_decode.o \
	yb_virtual_wal_client.o \
	\
	applyparallelworker.o \
	conflict.o \
	decode.o \
	launcher.o \
	logical.o \
	logicalctl.o \
	logicalfuncs.o \
	message.o \
	origin.o \
	proto.o \
	relation.o \
	reorderbuffer.o \
	sequencesync.o \
	slotsync.o \
	snapbuild.o \
	syncutils.o \
	tablesync.o \
	worker.o

include $(top_srcdir)/src/backend/common.mk
