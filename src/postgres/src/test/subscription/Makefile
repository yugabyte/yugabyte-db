#-------------------------------------------------------------------------
#
# Makefile for src/test/subscription
#
# Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
# Portions Copyright (c) 1994, Regents of the University of California
#
# src/test/subscription/Makefile
#
#-------------------------------------------------------------------------

subdir = src/test/subscription
top_builddir = ../../..
include $(top_builddir)/src/Makefile.global

EXTRA_INSTALL = contrib/hstore \
	src/test/modules/injection_points

export with_icu
export enable_injection_points

check:
	$(prove_check)

installcheck:
	$(prove_installcheck)

clean distclean:
	rm -rf tmp_check

# YB: yb.port.*.pl and yb.orig.*.pl run against YugabyteDB clusters through
# src/test/yb_subscription, not against the cluster prove_check starts.
PROVE_TESTS ?= $(patsubst $(srcdir)/%,%,$(filter-out $(srcdir)/t/yb.%,$(wildcard $(srcdir)/t/*.pl)))
