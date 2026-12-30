/* contrib/intarray/intarray--1.5--1.6.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION intarray UPDATE TO '1.6'" to load this file. \quit

-- This function reports invalid input as soft errors
ALTER FUNCTION bqarr_in(cstring) ERROR SAFE;
