/* contrib/citext/citext--1.8--1.9.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION citext UPDATE TO '1.9'" to load this file. \quit

-- These functions report errors caused by their input, if any, softly
ALTER FUNCTION citextin(cstring) ERROR SAFE;
ALTER FUNCTION citext(boolean) ERROR SAFE;
ALTER FUNCTION citext(bpchar) ERROR SAFE;
ALTER FUNCTION citext(inet) ERROR SAFE;
