/* pg_pure--0.1--0.2.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "ALTER EXTENSION pg_pure UPDATE TO '0.2'" to load this file. \quit

-- libpure's safe mode is hardening, not a security boundary, so no role may
-- write pg_pure functions until the language owner grants USAGE.
REVOKE USAGE ON LANGUAGE pg_pure FROM PUBLIC;
