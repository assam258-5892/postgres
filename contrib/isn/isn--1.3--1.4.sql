/* contrib/isn/isn--1.3--1.4.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION isn UPDATE TO '1.4'" to load this file. \quit

-- These functions report invalid input as soft errors
ALTER FUNCTION ean13_in(cstring) ERROR SAFE;
ALTER FUNCTION isbn13_in(cstring) ERROR SAFE;
ALTER FUNCTION ismn13_in(cstring) ERROR SAFE;
ALTER FUNCTION issn13_in(cstring) ERROR SAFE;
ALTER FUNCTION isbn_in(cstring) ERROR SAFE;
ALTER FUNCTION ismn_in(cstring) ERROR SAFE;
ALTER FUNCTION issn_in(cstring) ERROR SAFE;
ALTER FUNCTION upc_in(cstring) ERROR SAFE;
ALTER FUNCTION isbn13(ean13) ERROR SAFE;
ALTER FUNCTION ismn13(ean13) ERROR SAFE;
ALTER FUNCTION issn13(ean13) ERROR SAFE;
ALTER FUNCTION isbn(ean13) ERROR SAFE;
ALTER FUNCTION ismn(ean13) ERROR SAFE;
ALTER FUNCTION issn(ean13) ERROR SAFE;
ALTER FUNCTION upc(ean13) ERROR SAFE;
