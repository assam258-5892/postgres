/* contrib/hstore/hstore--1.8--1.9.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION hstore UPDATE TO '1.9'" to load this file. \quit

-- These functions report errors caused by their input, if any, softly
ALTER FUNCTION hstore_in(cstring) ERROR SAFE;
ALTER FUNCTION hstore(text[]) ERROR SAFE;
ALTER FUNCTION hstore_to_json(hstore) ERROR SAFE;
ALTER FUNCTION hstore_to_jsonb(hstore) ERROR SAFE;
