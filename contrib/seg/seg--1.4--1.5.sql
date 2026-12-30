/* contrib/seg/seg--1.4--1.5.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION seg UPDATE TO '1.5'" to load this file. \quit

-- This function reports invalid input as soft errors
ALTER FUNCTION seg_in(cstring) ERROR SAFE;
