/* SQLite (in-memory) workload: bulk insert, index build, aggregate queries.
 * `sqlite_bench --exit` returns immediately (time-to-first-instruction runs). */
#include <stdio.h>
#include <string.h>
#include "sqlite3.h"

static void check(int rc, sqlite3 *db, const char *what) {
  if (rc != SQLITE_OK && rc != SQLITE_DONE && rc != SQLITE_ROW) { printf("%s: %s\n", what, sqlite3_errmsg(db)); }
}
static int print_row(void *u, int n, char **v, char **c) {
  (void)u; (void)c;
  for (int i = 0; i < n; i++) printf("%s%s", v[i] ? v[i] : "NULL", i + 1 < n ? "|" : "\n");
  return 0;
}
int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--exit")) return 0;
  sqlite3 *db;
  check(sqlite3_open(":memory:", &db), db, "open");
  check(sqlite3_exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b REAL, c TEXT);", 0, 0, 0), db, "create");
  sqlite3_stmt *st;
  check(sqlite3_exec(db, "BEGIN", 0, 0, 0), db, "begin");
  check(sqlite3_prepare_v2(db, "INSERT INTO t(a, b, c) VALUES(?, ?, ?)", -1, &st, 0), db, "prepare");
  unsigned x = 1;
  char buf[32];
  for (int i = 0; i < 500000; i++) {
    x = x * 1103515245u + 12345u;
    sqlite3_bind_int(st, 1, (int)(x >> 8) % 10000);
    sqlite3_bind_double(st, 2, (double)(x % 100000) / 7.0);
    snprintf(buf, sizeof buf, "name%u", x % 5000);
    sqlite3_bind_text(st, 3, buf, -1, SQLITE_TRANSIENT);
    check(sqlite3_step(st), db, "step");
    sqlite3_reset(st);
  }
  sqlite3_finalize(st);
  check(sqlite3_exec(db, "COMMIT", 0, 0, 0), db, "commit");
  check(sqlite3_exec(db, "CREATE INDEX ia ON t(a); CREATE INDEX ic ON t(c);", 0, 0, 0), db, "index");
  check(sqlite3_exec(db, "SELECT count(*), sum(a), printf('%.3f', avg(b)) FROM t;", print_row, 0, 0), db, "q1");
  check(sqlite3_exec(db, "SELECT c, count(*) AS n FROM t GROUP BY c ORDER BY n DESC, c LIMIT 3;", print_row, 0, 0), db, "q2");
  check(sqlite3_exec(db, "SELECT a % 7, count(*), max(b) FROM t WHERE a BETWEEN 100 AND 5000 GROUP BY 1 ORDER BY 1;", print_row, 0, 0), db, "q3");
  check(sqlite3_exec(db, "SELECT count(*) FROM t t1 JOIN t t2 ON t1.a = t2.a WHERE t1.id < 20000;", print_row, 0, 0), db, "q4");
  sqlite3_close(db);
  return 0;
}
