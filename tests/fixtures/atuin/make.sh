#!/bin/sh
# Regenerates the atuin fixtures `UiHistoryImport*` and `UiHistorySqlite*` read
# (#251). Needs the sqlite3 CLI; the outputs are committed, so the tests do not.
#
#   main.db                 checkpointed: the whole database is the main file
#   wal.db + wal.db-wal     the same, plus one insert and one delete that live
#                           only in the write-ahead log
#
# atuin's own schema (atuin-client migrations), 512-byte pages so 301 rows make
# a b-tree with interior pages, and one 3000-byte command that spills onto
# overflow pages.
set -eu
cd "$(dirname "$0")"
rm -f main.db wal.db wal.db-wal work.db work.db-wal work.db-shm
sqlite3 work.db <<'SQL'
PRAGMA page_size = 512;
PRAGMA journal_mode = WAL;
PRAGMA wal_autocheckpoint = 0;
CREATE TABLE history (
	id text primary key,
	timestamp integer not null,
	duration integer not null,
	exit integer not null,
	command text not null,
	cwd text not null,
	session text not null,
	hostname text not null,
	deleted_at integer,
	unique(timestamp, cwd, command)
);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300)
INSERT INTO history
SELECT printf('id%04d', i), 1700000000000000000 + i * 1000000000, 5000, i % 3,
       'echo row ' || (i % 120), '/dir/' || (i % 4),
       printf('0190aaaabbbbccccddddeeee0000%04x', i % 2), 'host', NULL
FROM n;
INSERT INTO history VALUES ('long', 1700000999000000000, 1, 0,
	'printf ' || replace(hex(zeroblob(1500)), '00', 'ab'), '/long',
	'01900000000000000000000000000abc', 'host', NULL);
PRAGMA wal_checkpoint(TRUNCATE);
.shell cp work.db main.db
INSERT INTO history VALUES ('walrow', 1700002000000000000, 7, 42, 'make wal-only', '/w',
	'0190000000000000000000000000beef', 'host', NULL);
UPDATE history SET deleted_at = 1700003000000000000 WHERE id = 'id0300';
.shell cp work.db wal.db
.shell cp work.db-wal wal.db-wal
SQL
rm -f work.db work.db-wal work.db-shm
