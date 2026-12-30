/* contrib/ltree/ltree--1.3--1.4.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION ltree UPDATE TO '1.4'" to load this file. \quit

-- These functions report invalid input as soft errors
ALTER FUNCTION ltree_in(cstring) ERROR SAFE;
ALTER FUNCTION lquery_in(cstring) ERROR SAFE;
ALTER FUNCTION ltxtq_in(cstring) ERROR SAFE;
