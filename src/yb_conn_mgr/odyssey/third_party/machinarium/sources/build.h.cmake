#ifndef MM_BUILD_H_
#define MM_BUILD_H_

/*
 * machinarium.
 *
 * cooperative multitasking engine.
 */

/* AUTO-GENERATED (see build.h.cmake) */

#cmakedefine HAVE_VALGRIND 1
#cmakedefine USE_BORINGSSL 1

/* YB: be_tls_init() of Postgres's be-secure-openssl.c is part of this build */
#cmakedefine YB_HAVE_PG_TLS_BACKEND 1

#endif /* MM_BUILD_H */
