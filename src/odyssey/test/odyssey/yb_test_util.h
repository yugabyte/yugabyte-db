/*-------------------------------------------------------------------------
 *
 * yb_test_util.h
 * Helpers for the unit tests of the connection manager's own code.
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
 *	  test/odyssey/yb_test_util.h
 *
 *-------------------------------------------------------------------------
 */

#ifndef YB_TEST_UTIL_H
#define YB_TEST_UTIL_H

#include "odyssey.h"

/* Last version passed to the router stub */
extern int64_t yb_test_expired_lcv;

/*
 * Connect io to a socket and return the other end of it, a blocking fd:
 *
 *     code under test                              test
 *   +------------------+                    +----------------+
 *   | od_read(io)      | <----------------- | write(fd, ...) |
 *   | od_write(io)     | -----------------> | recv(fd, ...)  |
 *   +------------------+    Unix socket     +----------------+
 *
 * The listener that joins the two ends is closed before this returns.
 */
extern int yb_test_connect(od_io_t *io);

/* Messages and sockets can only be used from inside a machine */
extern void yb_test_run_in_machine(machine_coroutine_t coroutine);

#endif /* YB_TEST_UTIL_H */
