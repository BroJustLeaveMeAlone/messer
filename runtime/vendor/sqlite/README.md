SQLite 3.54.1, the official amalgamation (sqlite3.c, sqlite3.h) from
https://sqlite.org/2026/sqlite-amalgamation-3540100.zip
(SHA3-256 92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30,
as listed on https://sqlite.org/download.html), unchanged.

SQLite is in the public domain: https://sqlite.org/copyright.html

Messer builds it once (build/sqlite3.o, see the Makefile's SQL_CFLAGS) and
links it, with runtime/messer_sqlite.c, only into programs that use the
sqlite module.
