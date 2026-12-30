/* contrib/cube/cube--1.5--1.6.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION cube UPDATE TO '1.6'" to load this file. \quit

-- This function reports invalid input as soft errors
ALTER FUNCTION cube_in(cstring) ERROR SAFE;
