/* contrib/citext/citext--1.8--1.8-yb-1.0.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION citext UPDATE TO '1.8-yb-1.0'" to load this file. \quit

/*
 * YB: the same operator class as citext--1.6--1.6-yb-1.0.sql, for databases
 * that have upstream citext 1.8.
 */

/* Adopted from contrib/citext/citext--1.4.sql */

CREATE OPERATOR CLASS citext_ops
DEFAULT FOR TYPE citext USING lsm AS
    OPERATOR    1   <  (citext, citext),
    OPERATOR    2   <= (citext, citext),
    OPERATOR    3   =  (citext, citext),
    OPERATOR    4   >= (citext, citext),
    OPERATOR    5   >  (citext, citext),
    FUNCTION    1   citext_cmp(citext, citext);
